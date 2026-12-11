import signal
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

from base_test import VTSH_EXECUTABLE


class TestVariant(unittest.TestCase):
    def run_shell(self, commands, *options):
        return subprocess.run(
            [VTSH_EXECUTABLE, *options], input=commands + "\n",
            text=True, capture_output=True, timeout=5,
        )

    def test_pipeline_and_short_circuit(self):
        result = self.run_shell("printf hello | cat | wc -c && echo OK")
        self.assertEqual(result.returncode, 0)
        self.assertEqual(result.stdout.split(), ["5", "OK"])

        result = self.run_shell("true | false && echo unexpected && echo unexpected")
        self.assertEqual(result.returncode, 1)
        self.assertEqual(result.stdout, "")

        result = self.run_shell("false | true && echo last-stage-wins")
        self.assertEqual(result.returncode, 0)
        self.assertEqual(result.stdout.strip(), "last-stage-wins")

    def test_pipeline_moves_data_larger_than_pipe_buffer(self):
        result = self.run_shell("head -c 262144 /dev/zero | cat | wc -c")
        self.assertEqual(result.returncode, 0)
        self.assertEqual(int(result.stdout), 262144)

    def test_syntax_error_rejects_entire_line_and_shell_recovers(self):
        result = self.run_shell("echo unexpected && echo also-unexpected |\necho recovered")
        self.assertEqual(result.returncode, 0)
        self.assertEqual(result.stdout.strip(), "recovered")
        self.assertIn("missing command", result.stderr)

    def test_file_size_limit_prevents_writing_and_skips_and_rhs(self):
        with tempfile.TemporaryDirectory() as directory:
            output = Path(directory) / "output.bin"
            command = (
                f"dd if=/dev/zero of={output} bs=1024 count=4 && echo OK"
            )
            result = self.run_shell(command, "--fsize", "8192")
            self.assertEqual(result.returncode, 0)
            self.assertEqual(result.stdout.strip(), "OK")
            self.assertEqual(output.stat().st_size, 4096)

            result = self.run_shell(command, "--fsize", "1024")
            self.assertNotEqual(result.returncode, 0)
            self.assertEqual(result.stdout, "")
            self.assertEqual(output.stat().st_size, 1024)

    def test_file_size_limit_is_inherited_by_grandchild(self):
        with tempfile.TemporaryDirectory() as directory:
            helper = Path(directory) / "check.py"
            helper.write_text(
                "import os, resource, sys\n"
                "pid = os.fork()\n"
                "if pid == 0:\n"
                "    os._exit(resource.getrlimit(resource.RLIMIT_FSIZE) != (1024, 1024))\n"
                "sys.exit(os.waitstatus_to_exitcode(os.waitpid(pid, 0)[1]))\n"
            )
            result = self.run_shell(f"{sys.executable} {helper}", "--fsize", "1024")
            self.assertEqual(result.returncode, 0, result.stderr)

    def test_signal_status(self):
        with tempfile.TemporaryDirectory() as directory:
            helper = Path(directory) / "send_term.py"
            helper.write_text("import os, signal\nos.kill(os.getpid(), signal.SIGTERM)\n")
            result = self.run_shell(f"{sys.executable} {helper} && echo unexpected")
            self.assertEqual(result.returncode, 128 + signal.SIGTERM)
            self.assertEqual(result.stdout, "")

    def test_invalid_limit_is_rejected(self):
        for limit in ("-1", "12KiB", "9999999999999999999999999999"):
            with self.subTest(limit=limit):
                result = self.run_shell("echo unexpected", "--fsize", limit)
                self.assertEqual(result.returncode, 2)
                self.assertEqual(result.stdout, "")
