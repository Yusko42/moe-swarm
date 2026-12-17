#!/usr/bin/env python3
import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path


SWARM = sys.argv[1] if len(sys.argv) > 1 else ""

MODEL_MISSING = "Параметр --model: не указан путь к файлу модели"
CREATE_MEMORY_ERROR = "Параметр --memory: требуется целое число от 2 до 999"
JOIN_MEMORY_ERROR = "Параметр --memory: требуется целое число от 1 до 999"
PORT_ERROR = "Параметр --port: требуется целое число от 1024 до 65535"
JOIN_ADDRESS_ERROR = "Параметр адрес роя: ожидается IPv4:порт длиной не более 21 символа"
JOIN_ADDRESS_VALUE_ERROR = "Параметр адрес роя: ожидается корректный IPv4 и порт от 1 до 65535"


class SwarmCliTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if not SWARM:
            raise RuntimeError("path to swarm executable is required")

    def run_swarm(self, *args):
        return subprocess.run(
            [SWARM, *args],
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=10,
        )

    def assert_error(self, args, message):
        result = self.run_swarm(*args)
        self.assertEqual(result.returncode, 1, (args, result.stdout, result.stderr))
        self.assertEqual(result.stderr.strip(), message, args)
        self.assertEqual(result.stdout, "", args)

    def test_version_flags(self):
        long_result = self.run_swarm("--version")
        short_result = self.run_swarm("-v")
        self.assertEqual(long_result.returncode, 0, long_result.stderr)
        self.assertEqual(short_result.returncode, 0, short_result.stderr)
        self.assertEqual(short_result.stdout, long_result.stdout)
        self.assertRegex(long_result.stdout.strip(), r"^v?\d+\.\d+\.\d+$")

    def test_help_flags(self):
        for args in (("--help",), ("-h",)):
            result = self.run_swarm(*args)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn("create", result.stdout)
            self.assertIn("join", result.stdout)
            self.assertIn("model-profile", result.stdout)

        create_help = self.run_swarm("create", "--help")
        self.assertEqual(create_help.returncode, 0, create_help.stderr)
        for option in ("--model", "--memory", "--port"):
            self.assertIn(option, create_help.stdout)

        join_help = self.run_swarm("join", "--help")
        self.assertEqual(join_help.returncode, 0, join_help.stderr)
        self.assertIn("--memory", join_help.stdout)
        self.assertIn("IPv4:port", join_help.stdout)

    def test_no_arguments_fails(self):
        result = self.run_swarm()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("subcommand", result.stderr.lower())

    def test_unknown_command_fails(self):
        result = self.run_swarm("unknown-command")
        self.assertEqual(result.returncode, 1)
        self.assertEqual(result.stderr.strip(), "Неизвестная команда: unknown-command")

    def test_create_errors_without_side_effects(self):
        with tempfile.TemporaryDirectory() as directory:
            model = Path(directory) / "model.gguf"
            model.touch()
            missing = Path(directory) / "missing.gguf"

            self.assert_error(("create",), MODEL_MISSING)
            self.assert_error(("create", "--model"), MODEL_MISSING)
            self.assert_error(("create", "--model", str(missing), "--memory", "2"),
                              "Параметр --model: файл не найден или недоступен для чтения")
            self.assert_error(("create", "--model", str(model), "--memory", "1"), CREATE_MEMORY_ERROR)
            self.assert_error(("create", "--model", str(model), "--memory", "1000"), CREATE_MEMORY_ERROR)
            self.assert_error(("create", "--model", str(model), "--memory", "abc"), CREATE_MEMORY_ERROR)
            self.assert_error(("create", "--model", str(model), "--memory"), CREATE_MEMORY_ERROR)
            self.assert_error(("create", "--model", str(model), "--memory", "2", "--port", "1023"), PORT_ERROR)
            self.assert_error(("create", "--model", str(model), "--memory", "2", "--port", "65536"), PORT_ERROR)
            self.assert_error(("create", "--model", str(model), "--memory", "2", "--port"), PORT_ERROR)

    def test_join_errors_without_side_effects(self):
        self.assert_error(("join",), JOIN_ADDRESS_ERROR)
        self.assert_error(("join", "192.168.1.10"), JOIN_ADDRESS_ERROR)
        self.assert_error(("join", "192.168.1.10:0", "--memory", "1"), JOIN_ADDRESS_VALUE_ERROR)
        self.assert_error(("join", "192.168.1.10:70000", "--memory", "1"), JOIN_ADDRESS_VALUE_ERROR)
        self.assert_error(("join", "192.168.1.10:1042"), JOIN_MEMORY_ERROR)
        self.assert_error(("join", "192.168.1.10:1042", "--memory"), JOIN_MEMORY_ERROR)
        self.assert_error(("join", "192.168.1.10:1042", "--memory", "0"), JOIN_MEMORY_ERROR)
        self.assert_error(("join", "192.168.1.10:1042", "--memory", "1000"), JOIN_MEMORY_ERROR)
        self.assert_error(("join", "bad", "--memory", "1"), JOIN_ADDRESS_ERROR)


if __name__ == "__main__":
    if len(sys.argv) > 1 and SWARM:
        # Keep only the test runner arguments; the executable path is sys.argv[1].
        unittest.main(argv=[sys.argv[0]], verbosity=2)
    else:
        raise SystemExit("usage: cli-test.py <path-to-swarm>")
