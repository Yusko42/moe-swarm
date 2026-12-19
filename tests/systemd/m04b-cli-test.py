import ctypes
import os
import select
import signal
import socket
import sys
import tempfile
from pathlib import Path

from m04b import (LIMIT, check_headroom, check_limits, events, post, prerequisites, read_message,
                  require, scope_directory, send, start_time, systemctl, test_scope)


CLI_MINIMUM = 2 * 1024**3


def check_oom(node, engine, unit, group, pidfd, port):
    started = start_time(node.pid)
    join = post(port, "join", {"agent_instance_id": "m04b-cli", "name": "observer"})
    require(int((group / "memory.current").read_text()) < LIMIT // 2, "Fixture is too large to lower its limit")
    check_headroom(group)
    poller = select.poll()
    poller.register(pidfd, select.POLLIN)
    try:
        systemctl("set-property", "--runtime", unit, f"MemoryMax={LIMIT}").check_returncode()
        check_limits(group)
        before = events(group)
        send(node, "start")
        require(poller.poll(8000), "Engine did not exit under memory pressure")
        after = events(group)
        require(int(after["oom"]) > int(before["oom"]), "Missing local OOM event")
        require(int(after["oom_kill"]) == int(before["oom_kill"]) + 1, "Expected exactly one local OOM kill")
        require(after["oom_group_kill"] == before["oom_group_kill"], "The kernel killed the group")
        require((group / "cgroup.procs").read_text().split() == [str(node.pid)], "Unexpected surviving processes")
        require(node.poll() is None and start_time(node.pid) == started, "The original swarm process exited")
        heartbeat = post(port, "heartbeat", {"node_id": join["node_id"]})
        require(heartbeat["node_state"] == "connected", f"Unexpected heartbeat: {heartbeat}")
        peak = int((group / "memory.peak").read_text())
        swap = int((group / "memory.swap.peak").read_text())
        require(peak > 0 and swap == 0, f"Unexpected memory peaks: {peak}, swap={swap}")
        print(f"{unit}: swarm={node.pid} starttime={started} engine={engine} "
              f"oom={before['oom']}->{after['oom']} oom_kill={before['oom_kill']}->{after['oom_kill']} "
              f"peak={peak} swap_peak={swap} heartbeat={heartbeat['node_state']}", flush=True)
    finally:
        # Keep the cap in force until the gated workload has exited, including on timeout.
        if not poller.poll(0):
            try:
                signal.pidfd_send_signal(pidfd, signal.SIGKILL)
            except ProcessLookupError:
                pass
            require(poller.poll(3000), "Engine survived cleanup")
        systemctl("revert", unit).check_returncode()


def main(fixture_path, engine_path, swarm_path):
    if not prerequisites():
        print("SKIP: M-04b requires a user systemd manager")
        return 77
    available = next(line.split()[1] for line in Path("/proc/meminfo").read_text().splitlines()
                     if line.startswith("MemAvailable:"))
    if int(available) * 1024 < CLI_MINIMUM:
        print("SKIP: swarm create requires at least 2 GiB available")
        return 77
    # Adopt the fixture child when the CLI exits so the test can collect its wait status.
    require(ctypes.CDLL(None).prctl(36, 1, 0, 0, 0) == 0, "PR_SET_CHILD_SUBREAPER failed")
    with socket.socket() as reserve:
        reserve.bind(("127.0.0.1", 0))
        port = reserve.getsockname()[1]
    with tempfile.TemporaryDirectory() as work:
        model = Path(work) / "model.gguf"
        model.touch()
        command = [fixture_path, engine_path, swarm_path, "create", "--model", str(model), "--port", str(port),
                   "--memory", "2"]
        engine = None
        try:
            with test_scope(command, memory=CLI_MINIMUM) as (node, unit):
                engine = int(read_message(node, "child")[0])
                fields = read_message(node, "Рой")
                require(fields[-1].endswith(f":{port}"), f"Unexpected server address: {fields}")
                require(Path(f"/proc/{node.pid}/exe").samefile(swarm_path), "Scope is not running the swarm CLI")
                require(Path(f"/proc/{engine}/exe").samefile(engine_path), "Incorrect engine executable")
                group = scope_directory(unit)
                members = {int(pid) for pid in (group / "cgroup.procs").read_text().split()}
                require(members == {node.pid, engine}, f"Unexpected scope members: {members}")
                require(int((group / "memory.max").read_text()) == CLI_MINIMUM, "Incorrect initial CLI limit")
                state = Path(f"/proc/{engine}/stat").read_text().rsplit(")", 1)[1].split()
                require(int(state[1]) == node.pid, "Engine is not a direct child of swarm")
                require(int(Path(f"/proc/{engine}/oom_score_adj").read_text()) == 500, "Incorrect engine OOM score")
                fd = os.pidfd_open(engine)
                try:
                    check_oom(node, engine, unit, group, fd, port)
                finally:
                    os.close(fd)
        finally:
            if engine is not None:
                try:
                    pid, status = os.waitpid(engine, os.WNOHANG)
                except ChildProcessError:
                    pass  # The CLI already collected its child.
                else:
                    require(pid == engine and os.waitstatus_to_exitcode(status) == -signal.SIGKILL,
                            f"Unexpected engine wait status: {pid}, {status}")
    return 0


if __name__ == "__main__":
    sys.exit(main(*sys.argv[1:]))
