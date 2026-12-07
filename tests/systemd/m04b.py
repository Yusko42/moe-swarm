import http.client
import json
import shutil
import signal
import subprocess
import sys
import time
import uuid
from contextlib import contextmanager
from pathlib import Path


LIMIT = 64 * 1024**2


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def systemctl(*args):
    return subprocess.run(["systemctl", "--user", *args], capture_output=True, text=True, timeout=5)


def read_message(node, name):
    for line in node.stdout:
        fields = line.split()
        if fields and fields[0] == name:
            return fields[1:]
    raise RuntimeError(f"Node exited before reporting {name}")


def send(node, command):
    node.stdin.write(command + "\n")
    node.stdin.flush()


def post(port, endpoint, data):
    connection = http.client.HTTPConnection("127.0.0.1", port, timeout=3)
    try:
        connection.request("POST", "/agent/v1/" + endpoint, json.dumps(data), {"Content-Type": "application/json"})
        response = connection.getresponse()
        payload = response.read()
        require(response.status == 200, f"{endpoint}: HTTP {response.status}, {payload!r}")
        return json.loads(payload)
    finally:
        connection.close()


def start_time(pid):
    # Field 22, after the parenthesized process name.
    return Path(f"/proc/{pid}/stat").read_text().rsplit(")", 1)[1].split()[19]


def events(group):
    return dict(line.split() for line in (group / "memory.events.local").read_text().splitlines())


def check_headroom(group):
    meminfo = Path("/proc/meminfo").read_text().splitlines()
    available = int(next(line.split()[1] for line in meminfo if line.startswith("MemAvailable:"))) * 1024
    require(available >= 4 * LIMIT, "Insufficient host memory for an isolated OOM test")
    for ancestor in group.parents:
        if not (ancestor / "cgroup.controllers").exists():
            break
        maximum = ancestor / "memory.max"
        if maximum.exists():
            limit = maximum.read_text().strip()
            used = int((ancestor / "memory.current").read_text())
            require(limit == "max" or int(limit) - used >= 2 * LIMIT,
                    f"Insufficient memory headroom in {ancestor}")


def scope_directory(unit):
    properties = systemctl("show", unit, "-p", "ControlGroup", "-p", "OOMPolicy", "-p", "MemoryAccounting")
    properties.check_returncode()
    settings = dict(line.split("=", 1) for line in properties.stdout.splitlines())
    group = Path("/sys/fs/cgroup") / settings["ControlGroup"].lstrip("/")
    require(group.name == unit and settings["OOMPolicy"] == "continue" and settings["MemoryAccounting"] == "yes",
            f"Unexpected systemd configuration: {settings}")
    return group


def check_limits(group):
    limits = [(group / name).read_text().strip() for name in ("memory.max", "memory.swap.max", "memory.oom.group")]
    require(limits == [str(LIMIT), "0", "0"], f"Unexpected cgroup limits: {limits}")


def run_experiment(node, unit):
    pid_text, address = read_message(node, "ready")
    pid = int(pid_text)
    started = start_time(pid)
    port = int(address.rsplit(":", 1)[1])
    group = scope_directory(unit)
    check_limits(group)
    require((group / "cgroup.procs").read_text().split() == [pid_text], "Scope is not exclusive to the test node")
    check_headroom(group)

    join = post(port, "join", {"agent_instance_id": "m04b", "name": "observer"})
    before = events(group)
    send(node, "start")
    engine, sig, oom0, oom1, kills0, kills1, peak = map(int, read_message(node, "engine_oom"))
    after = events(group)
    require(engine != pid and sig == signal.SIGKILL, "Unexpected engine exit")
    require((oom0, oom1) == (int(before["oom"]), int(after["oom"])) and oom1 > oom0, "Missing local OOM event")
    require((kills0, kills1) == (int(before["oom_kill"]), int(after["oom_kill"])) and kills1 == kills0 + 1,
            "Expected exactly one local OOM victim")
    require((group / "cgroup.procs").read_text().split() == [pid_text] and start_time(pid) == started,
            "Original node did not survive alone in its scope")
    heartbeat = post(port, "heartbeat", {"node_id": join["node_id"]})
    require(heartbeat["node_state"] == "connected", f"Unexpected heartbeat: {heartbeat}")
    swap = int((group / "memory.swap.current").read_text())
    require(swap == 0, f"Unexpected swap usage: {swap}")
    print(f"{unit}: node={pid} starttime={started} engine={engine} signal={sig} "
          f"oom={oom0}->{oom1} oom_kill={kills0}->{kills1} peak={peak} swap={swap} "
          f"error=engine_oom heartbeat={heartbeat['node_state']}", flush=True)
    send(node, "finish")
    require(node.wait(timeout=5) == 0, "Node failed during shutdown")


def prerequisites():
    if not all(shutil.which(tool) for tool in ("systemd-run", "systemctl")):
        return False
    return systemctl("show", "-p", "Version").returncode == 0


@contextmanager
def test_scope(command, memory=LIMIT):
    unit = f"m04b-{uuid.uuid4().hex}.scope"
    launch = ["systemd-run", "--user", "--scope", "--quiet", "--collect", "--expand-environment=no", "--unit=" + unit,
              "-p", f"MemoryMax={memory}", "-p", "MemorySwapMax=0", "-p", "MemoryAccounting=yes",
              "-p", "OOMPolicy=continue", "--", *command]
    with subprocess.Popen(launch, stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True) as node:
        previous = signal.signal(signal.SIGALRM, timed_out)
        try:
            signal.alarm(20)
            yield node, unit
        finally:
            signal.alarm(0)
            signal.signal(signal.SIGALRM, previous)
            if node.poll() is None:
                node.terminate()
                try:
                    node.wait(timeout=2)
                except subprocess.TimeoutExpired:
                    node.kill()
                    node.wait(timeout=2)
            systemctl("stop", unit)  # Covers a surviving child if the node failed.
            deadline = time.monotonic() + 3
            while systemctl("show", unit, "-p", "LoadState", "--value").stdout.strip() != "not-found":
                require(time.monotonic() < deadline, f"Scope not collected: {unit}")
                time.sleep(0.05)


def main(node_path, engine_path):
    if not prerequisites():
        print("SKIP: M-04b requires a user systemd manager")
        return 77
    with test_scope([node_path, engine_path]) as (node, unit):
        run_experiment(node, unit)
    return 0


def timed_out(_signal, _frame):
    raise TimeoutError("M-04b timed out")


if __name__ == "__main__":
    sys.exit(main(*sys.argv[1:]))
