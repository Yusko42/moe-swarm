import json
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import unittest
from contextlib import contextmanager
from http.server import BaseHTTPRequestHandler, HTTPServer
from pathlib import Path
from threading import Thread


PROBE, SWARM = sys.argv[1:]
RUN = ["systemd-run", "--user", "--scope", "--quiet", "--collect", "--expand-environment=no"]
MEMORY = 128 * 1024 * 1024
GIB = 1024**3
LITERAL = "model with spaces-${HOME}.gguf"
NO_BUS = ["env", "DBUS_SESSION_BUS_ADDRESS=unix:path=/dev/null", "XDG_RUNTIME_DIR=/dev/null"]


def scope(command, *, memory="infinity", swap=0, oom="continue", unit=None, slice_name=None):
    properties = [f"MemoryMax={memory}", f"MemorySwapMax={swap}", "MemoryAccounting=yes", f"OOMPolicy={oom}"]
    options = [f"--property={prop}" for prop in properties]
    if unit:
        options.append(f"--unit={unit}")
    if slice_name:
        options.append(f"--slice={slice_name}")
    return subprocess.run([*RUN, *options, "--", *command], capture_output=True, text=True, timeout=10)


@contextmanager
def limited_slice(memory):
    name = f"swarmtest{os.getpid()}x{memory}.slice"
    manager = ["busctl", "--user", "call", "org.freedesktop.systemd1", "/org/freedesktop/systemd1",
               "org.freedesktop.systemd1.Manager"]
    subprocess.run([*manager, "StartTransientUnit", "ssa(sv)a(sa(sv))", name, "fail", "2",
                    "MemoryMax", "t", str(memory), "CollectMode", "s", "inactive-or-failed", "0"],
                   check=True, stdout=subprocess.DEVNULL, timeout=5)
    try:
        yield name
    finally:
        subprocess.run(["systemctl", "--user", "stop", name], check=True, timeout=5)


class MemoryScopeTests(unittest.TestCase):
    def require_available_memory(self, gib):
        for line in Path("/proc/meminfo").read_text().splitlines():
            if line.startswith("MemAvailable:"):
                if int(line.split()[1]) * 1024 < gib * GIB:
                    self.skipTest(f"swarm requires {gib} GiB available")
                return

    def assert_probe(self, result):
        self.assertEqual(result.returncode, 0, result.stderr)
        directory, *values = result.stdout.splitlines()
        self.assertEqual(values, [str(MEMORY), "0", "0", LITERAL])
        return Path(directory)

    def assert_unavailable(self, result):
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("cgroup_unavailable", result.stderr)

    def test_creates_scope_and_preserves_arguments(self):
        group = self.assert_probe(scope([PROBE, LITERAL]))
        self.assertRegex(group.name, r"^swarm-.+\.scope$")

    def test_leaves_unlimited_scope_with_group_kill(self):
        source = f"swarm-launcher-{os.getpid()}.scope"
        group = self.assert_probe(scope([PROBE, LITERAL], oom="kill", unit=source))
        self.assertNotEqual(group.name, source)
        self.assertRegex(group.name, r"^swarm-\d+\.scope$")

    def test_reuses_dedicated_external_scope(self):
        name = f"swarm-dedicated-{os.getpid()}.scope"
        group = self.assert_probe(scope([PROBE, LITERAL], memory=MEMORY, unit=name))
        self.assertEqual(group.name, name)

    def test_rejects_external_stop_policy(self):
        self.assert_unavailable(scope([PROBE, LITERAL], memory=MEMORY, oom="stop"))

    def test_rejects_external_scope_shared_with_launcher(self):
        # The launcher stays in the scope while its child validates the budget.
        launcher = [sys.executable, "-c", "import subprocess, sys; sys.exit(subprocess.call(sys.argv[1:]))"]
        self.assert_unavailable(scope([*launcher, PROBE, LITERAL], memory=MEMORY))

    def test_rejects_external_scope_when_oom_policy_cannot_be_verified(self):
        result = scope([*NO_BUS, PROBE, LITERAL], memory=MEMORY)
        self.assert_unavailable(result)

    def test_scopes_within_broader_external_slice(self):
        with limited_slice(MEMORY * 2) as name:
            group = self.assert_probe(scope([PROBE, LITERAL], slice_name=name))
            self.assertRegex(group.name, r"^swarm-.+\.scope$")
            self.assertIn(name, group.parts)

    def test_rejects_tighter_ancestor_even_if_leaf_matches(self):
        with limited_slice(MEMORY // 2) as name:
            self.assert_unavailable(scope([PROBE, LITERAL], memory=MEMORY, slice_name=name))

    def test_rejects_conflicting_external_limits(self):
        for memory, swap, oom in [(MEMORY * 2, 0, "continue"), (MEMORY, "infinity", "continue"), (MEMORY, 0, "kill")]:
            with self.subTest(memory=memory, swap=swap, oom=oom):
                self.assert_unavailable(scope([PROBE, LITERAL], memory=memory, swap=swap, oom=oom))

    def test_reports_user_manager_failure(self):
        result = scope([*NO_BUS, PROBE, LITERAL])
        self.assert_unavailable(result)
        self.assertIn("systemctl --user", result.stderr)

    def test_join_uses_its_requested_limit(self):
        self.require_available_memory(1)
        registrations = []

        class Initiator(BaseHTTPRequestHandler):
            def do_POST(self):
                body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
                registrations.append((self.path, body["caps"]["ram_bytes"]))
                # End the session after registration, before starting an RPC process.
                self.send_response(409)
                self.send_header("Content-Type", "application/json")
                self.end_headers()
                self.wfile.write(b'{"error":{"code":"node_incompatible"}}')

        with tempfile.TemporaryDirectory() as directory, HTTPServer(("127.0.0.1", 0), Initiator) as server:
            (Path(directory) / "ggml-rpc-server").symlink_to(PROBE)
            (Path(directory) / "libggml-cpu-test.so").write_bytes(b"test CPU backend")
            join = ["env", f"SWARM_RPC_DIR={directory}", SWARM, "join",
                    f"127.0.0.1:{server.server_port}", "--memory", "1"]
            thread = Thread(target=server.serve_forever)
            thread.start()
            try:
                self.assert_unavailable(scope(join, memory=MEMORY))
                self.assertEqual(registrations, [])
                result = scope(join, memory=GIB)
            finally:
                server.shutdown()
                thread.join()
            self.assertEqual(registrations, [("/agent/v1/join", GIB)])
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("node_incompatible", result.stderr)
            self.assertNotIn("Проверьте адрес и сеть", result.stdout + result.stderr)

    def test_create_checks_limit_before_binding(self):
        self.require_available_memory(2)
        with tempfile.TemporaryDirectory() as directory, socket.socket() as listener:
            model = Path(directory) / LITERAL
            model.touch()
            # create selects a LAN address when available. Reserve the port on every IPv4 interface.
            listener.bind(("0.0.0.0", 0))
            port = str(listener.getsockname()[1])
            create = [SWARM, "create", "--model", str(model), "--port", port, "--memory", "2"]
            self.assert_unavailable(scope(create, memory=MEMORY))
            result = scope(create)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn(f"Порт {port} занят. Укажите другой параметром --port", result.stderr)
            self.assertNotIn("cgroup_unavailable", result.stderr)


if __name__ == "__main__":
    if shutil.which("systemd-run") is None:
        print("systemd-run unavailable")
        sys.exit(77)
    try:
        check = scope(["/bin/true"], memory=MEMORY)
    except subprocess.TimeoutExpired:
        print("User scope setup timed out")
        sys.exit(77)
    if check.returncode:
        print(f"User scopes unavailable: {check.stderr.strip()}")
        sys.exit(77)
    unittest.main(argv=[sys.argv[0]], verbosity=2)
