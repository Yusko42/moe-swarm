import concurrent.futures
import contextlib
import http.client
import json
import os
import pathlib
import re
import signal
import socket
import subprocess
import sys
import time

artifacts = pathlib.Path(sys.argv[1])
results = pathlib.Path(sys.argv[2])
results.mkdir(parents=True, exist_ok=True)
binary = artifacts / "build/bin"
model = artifacts / "Qwen3-0.6B-Q3_K_M.gguf"
common = ["--host", "127.0.0.1", "--load-mode", "none", "-c", "512", "-np", "1",
          "-b", "128", "-ub", "64", "--threads", "4", "-fa", "on",
          "-ctk", "q8_0", "-ctv", "q8_0", "--no-slots", "--fit", "off",
          "--split-mode", "layer", "-lv", "5"]
cases = [
    ("cpu", 0, "", "", 0), ("one", 8, "A", "1", 0),
    ("equal", 8, "AB", "1,1", 0), ("skew", 9, "AB", "1,2", 0),
    ("reverse", 9, "BA", "1,2", 1), ("near-full", 28, "AB", "1,1", 0),
    ("full", 29, "AB", "1,1", 0),
]

def port():
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]

@contextlib.contextmanager
def process(name, args):
    with (results / (name + ".log")).open("w") as stream:
        with subprocess.Popen(args, stdout=stream, stderr=subprocess.STDOUT) as proc:
            try:
                yield proc
            finally:
                if proc.poll() is None:
                    proc.terminate()
                    try:
                        proc.wait(timeout=5)
                    except subprocess.TimeoutExpired:
                        proc.kill()

def request(number, path, timeout=3, data=None):
    conn = http.client.HTTPConnection("127.0.0.1", number, timeout=timeout)
    with contextlib.closing(conn):
        conn.request("GET" if data is None else "POST", path,
                     None if data is None else json.dumps(data),
                     {"Content-Type": "application/json"})
        with conn.getresponse() as reply:
            return reply.status, json.load(reply)

def ready(proc, number, http=False):
    deadline = time.monotonic() + 45
    while proc.poll() is None and time.monotonic() < deadline:
        try:
            if http:
                if request(number, "/health")[0] == 200:
                    return
            else:
                with socket.create_connection(("127.0.0.1", number), 0.3):
                    return
        except OSError:
            pass
        time.sleep(0.1)
    raise RuntimeError(f"readiness failed: port {number}")

def probe(number, timeout):
    start = time.monotonic()
    try:
        status, body = request(number, "/completion", timeout, {
            "prompt": "The next number after 1, 2, 3 is", "n_predict": 4,
            "ignore_eos": True, "temperature": 0, "cache_prompt": False,
        })
        return dict(status=status, tokens=body.get("tokens_predicted"),
                    elapsed=round(time.monotonic() - start, 3))
    except TimeoutError:
        return dict(timeout=True, elapsed=round(time.monotonic() - start, 3))

def sockets(peer_ports):
    rows = subprocess.check_output(["ss", "-tnp", "state", "established"], text=True)
    return [line.strip() for line in rows.splitlines()
            if any(re.search(rf":{number}\b", line) for number in peer_ports.values())]

def fault(number, proc, peer_ports):
    with concurrent.futures.ThreadPoolExecutor(max_workers=1) as executor:
        before = sockets(peer_ports)
        os.kill(proc.pid, signal.SIGSTOP)
        try:
            pending = executor.submit(probe, number, 4)
            time.sleep(1.5)
            stalled = sockets(peer_ports)
            outcome = pending.result(timeout=7)
        finally:
            os.kill(proc.pid, signal.SIGCONT)
    return dict(probe=outcome, sockets_before=before, sockets_during=stalled,
                recovery=probe(number, 20))

def run_case(name, ngl, order, split, main):
    peer_ports = {peer: port() for peer in order}
    number = port()
    flags = common + ["--port", str(number), "-ngl", str(ngl), "--main-gpu", str(main)]
    if order:
        flags += ["--rpc", ",".join(f"127.0.0.1:{peer_ports[peer]}" for peer in order),
                  "--tensor-split", split]
    with contextlib.ExitStack() as processes:
        peers = {}
        for peer, peer_port in peer_ports.items():
            peers[peer] = processes.enter_context(process(
                f"{name}-{peer}", [binary / "ggml-rpc-server", "-H", "127.0.0.1",
                                   "-p", str(peer_port), "-t", "2"]))
            ready(peers[peer], peer_port)
        engine = processes.enter_context(process(name, [binary / "llama-server", "-m", model, *flags]))
        ready(engine, number, True)
        row = dict(case=name, ngl=ngl, order=order, peer_ports=peer_ports, flags=flags,
                   probe=probe(number, 25))
        if name == "equal":
            row["faults"] = {peer: fault(number, peers[peer], peer_ports) for peer in order}
    log = (results / (name + ".log")).read_text()
    row["placement"] = {int(layer): device for layer, device in
                        re.findall(r"layer\s+(\d+) assigned to device (\S+)", log)}
    row["evidence"] = [line for line in log.splitlines() if re.search(
        r"assigned to device|model buffer size|KV buffer size|compute buffer size|output buffer size|offloaded|load_mode =|using device RPC|repeating layers|offloading output|n_layer\s+=|n_vocab\s+=|output.weight|token_embd.weight", line)]
    return row

def terminate(_signum, _frame):
    raise SystemExit(124)

signal.signal(signal.SIGTERM, terminate)
observed = []
for case in cases:
    observed.append(run_case(*case))
    (results / "results.json").write_text(json.dumps(observed, indent=2) + "\n")
    print(case[0], observed[-1]["probe"], flush=True)
