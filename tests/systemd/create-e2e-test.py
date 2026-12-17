#!/usr/bin/env python3
import json
import re
import select
import shutil
import socket
import subprocess
import sys
import tempfile
import unittest
import urllib.error
import urllib.request
import uuid
from pathlib import Path


SWARM = sys.argv[1]
GIB = 1024**3
MEMORY = 2 * GIB
RUN = [
    "systemd-run",
    "--user",
    "--scope",
    "--quiet",
    "--collect",
    "--no-ask-password",
    "--expand-environment=no",
    "--property=MemoryMax={}".format(MEMORY),
    "--property=MemorySwapMax=0",
    "--property=MemoryAccounting=yes",
    "--property=OOMPolicy=continue",
    "--",
]


def require_available_memory(gib):
    for line in Path("/proc/meminfo").read_text().splitlines():
        if line.startswith("MemAvailable:"):
            if int(line.split()[1]) * 1024 < gib * GIB:
                print(f"swarm requires {gib} GiB available", file=sys.stderr)
                sys.exit(77)
            return


def free_port():
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as listener:
        listener.bind(("0.0.0.0", 0))
        return listener.getsockname()[1]


def read_line(stream, timeout):
    ready, _, _ = select.select([stream], [], [], timeout)
    if not ready:
        return None
    return stream.readline()


class CreateEndToEndTest(unittest.TestCase):
    def request(self, base, method, path, payload=None, headers=None):
        data = None if payload is None else json.dumps(payload).encode("utf-8")
        request = urllib.request.Request(base + path, data=data, method=method, headers=headers or {})
        try:
            with urllib.request.urlopen(request, timeout=5) as response:
                return response.status, json.loads(response.read().decode("utf-8"))
        except urllib.error.HTTPError as error:
            return error.code, json.loads(error.read().decode("utf-8"))

    def test_create_serves_http_and_stops_on_eof(self):
        with tempfile.TemporaryDirectory() as directory:
            model = Path(directory) / "model.gguf"
            model.touch()
            port = free_port()
            command = [*RUN, SWARM, "create", "--model", str(model), "--memory", "2", "--port", str(port)]
            process = subprocess.Popen(
                command,
                stdin=subprocess.PIPE,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
                encoding="utf-8",
                errors="replace",
            )
            try:
                line = read_line(process.stdout, 10)
                self.assertIsNotNone(line, "swarm create did not print the swarm address")
                match = re.search(r"Рой создан\. Адрес: (\S+)", line)
                self.assertIsNotNone(match, line)
                base = f"http://{match.group(1)}"

                status, state = self.request(base, "GET", "/api/v1/state")
                self.assertEqual(status, 200)
                self.assertEqual(state["state"], "idle")
                self.assertEqual(state["model_state"], "not_started")

                join_payload = {
                    "protocol_version": 1,
                    "node_hw_id": "a" * 64,
                    "hostname": "neighbor-1",
                    "engine": {"commit": "abc", "binary_sha256": "def", "ggml_rpc_version": 3},
                    "caps": {
                        "ram_bytes": MEMORY,
                        "mem_available_bytes": 2 * MEMORY,
                        "cores": 2,
                        "flags": ["avx2"],
                        "mem_bw_Bps": 10_000_000_000,
                    },
                    "listen": {"iface": "127.0.0.1", "rpc_port": 50052},
                }
                status, registration = self.request(
                    base,
                    "POST",
                    "/agent/v1/join",
                    join_payload,
                    {"Content-Type": "application/json", "X-Protocol-Version": "1"},
                )
                self.assertEqual(status, 200, registration)
                self.assertIn("node_id", registration)

                status, state = self.request(base, "GET", "/api/v1/state")
                self.assertEqual(status, 200)
                self.assertIn("neighbor-1", [node["name"] for node in state["nodes"]])

                chat_payload = {
                    "request_id": str(uuid.uuid4()),
                    "messages": [{"role": "user", "content": "Привет"}],
                    "params": {},
                }
                status, error = self.request(
                    base, "POST", "/api/v1/chat", chat_payload, {"Content-Type": "application/json"}
                )
                self.assertEqual(status, 409, error)
                self.assertEqual(error["error"]["code"], "model_not_started")

                status, estimate = self.request(
                    base,
                    "POST",
                    "/api/v1/context/estimate",
                    {"messages": [{"role": "user", "content": "Привет"}]},
                    {"Content-Type": "application/json"},
                )
                self.assertEqual(status, 200, estimate)
                self.assertIs(estimate["available"], False)

                process.stdin.close()
                self.assertEqual(process.wait(timeout=5), 0, process.stderr.read())
            finally:
                if process.poll() is None:
                    process.terminate()
                    try:
                        process.wait(timeout=3)
                    except subprocess.TimeoutExpired:
                        process.kill()
                        process.wait(timeout=3)


if __name__ == "__main__":
    if shutil.which("systemd-run") is None:
        print("systemd-run unavailable")
        sys.exit(77)
    check = subprocess.run([*RUN, "/bin/true"], capture_output=True, text=True, timeout=10)
    if check.returncode != 0:
        print(f"User scopes unavailable: {check.stderr.strip()}")
        sys.exit(77)
    require_available_memory(2)
    unittest.main(argv=[sys.argv[0]], verbosity=2)
