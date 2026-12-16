#!/usr/bin/env python3
"""Host regression tests for logalarm.py (no game files or device needed)."""
import os
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
SCRIPT = os.path.join(HERE, "logalarm.py")


def run_logalarm(path, *extra):
    return subprocess.run(
        [sys.executable, SCRIPT, path, *extra],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        check=False,
    )


class LogAlarmTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix="logalarm_test_")
        self.addCleanup(self.tmp.cleanup)

    def write(self, name, text):
        path = os.path.join(self.tmp.name, name)
        with open(path, "w", encoding="utf-8", newline="\n") as f:
            f.write(text)
        return path

    def test_missing_file_is_nolog(self):
        r = run_logalarm(os.path.join(self.tmp.name, "absent.txt"))
        self.assertEqual(r.returncode, 3, r.stdout + r.stderr)
        self.assertIn("result: NOLOG", r.stdout)
        self.assertNotIn("Traceback", r.stderr)

    def test_empty_file_is_nolog(self):
        r = run_logalarm(self.write("empty.txt", ""))
        self.assertEqual(r.returncode, 3, r.stdout + r.stderr)
        self.assertIn("result: NOLOG", r.stdout)
        self.assertNotIn("Traceback", r.stderr)

    def test_unformatted_file_is_nolog_without_traceback(self):
        state = os.path.join(self.tmp.name, "state.json")
        r = run_logalarm(self.write("garbage.txt", "not a warband log\n"), "--state", state)
        self.assertEqual(r.returncode, 3, r.stdout + r.stderr)
        self.assertIn("result: NOLOG", r.stdout)
        self.assertNotIn("Traceback", r.stderr)
        self.assertFalse(os.path.exists(state))

    def test_minimal_valid_log_is_ok(self):
        path = self.write("minimal.txt", "0000001 [build] test build\n")
        r = run_logalarm(path)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("result: OK", r.stdout)
        self.assertNotIn("Traceback", r.stderr)


if __name__ == "__main__":
    unittest.main()
