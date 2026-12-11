import os
import subprocess
import tempfile

from base_test import BaseShellTest, VTSH_EXECUTABLE


class TestShellBasics(BaseShellTest):
    def test_empty_command(self):
        self.execute("", "")

    def test_simple_echo(self):
        self.execute("echo hello", "hello")
        self.execute(" echo    hello  world", "hello world")

    def test_multiple_commands(self):
        self.execute("echo hello\necho world", "hello\nworld")

    def test_file_operations(self):
        self.add_test_file("./foo")

        self.execute("touch ./foo", "")
        self.assertTrue(os.path.exists("./foo"))
        self.execute("rm ./foo", "")
        self.assertFalse(os.path.exists("./foo"))

    def test_multiple_file_operations(self):
        self.add_test_file("./bar")

        self.execute("touch ./bar\ncat ./bar\nwc -c bar\nrm ./bar", "0 bar")
        self.assertFalse(os.path.exists("./bar"))

    def test_stdin_interaction(self):
        self.execute("cat\nhello\nworld", "hello\nworld")

    def test_nested_shells(self):
        self.execute(f"{VTSH_EXECUTABLE}\necho hi\necho hello", "hi\nhello")

    def test_cd_changes_shell_directory(self):
        with tempfile.TemporaryDirectory() as directory:
            self.execute(f"cd {directory}\n/bin/pwd -P", os.path.realpath(directory))

    def test_exit_stops_reading(self):
        self.execute("exit\necho unexpected", "")

    def test_environment_is_inherited(self):
        result = subprocess.run(
            [VTSH_EXECUTABLE], input="/usr/bin/printenv VTSH_TEST_VAR\n",
            env={**os.environ, "VTSH_TEST_VAR": "inherited"},
            text=True, capture_output=True, timeout=2, check=True,
        )
        self.assertEqual(result.stdout.strip(), "inherited")

    def test_invalid_paths(self):
        result = subprocess.run(
            [VTSH_EXECUTABLE], input="/nonexistent-vtsh-command\n",
            text=True, capture_output=True, timeout=2,
        )
        self.assertEqual(result.returncode, 127)
        self.assertIn("/nonexistent-vtsh-command", result.stderr)
        self.execute("/nonexistent-vtsh-command\necho recovered", "recovered")
