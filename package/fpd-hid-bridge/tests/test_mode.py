"""Host tests of src/fpd-bridge-mode.sh with a fake systemctl on PATH (no bridge binary needed):
    python3 -m unittest discover -s tests -p test_mode.py
"""
import os
import subprocess
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
SCRIPT = os.path.join(os.path.dirname(HERE), "src", "fpd-bridge-mode.sh")

# Logs every call; answers "show -p PROP --value UNIT" for the launcher from FAKE_<PROP>.
# The stop of an active launcher makes it what Qt's SIGTERM path leaves: failed, exit-code, 1.
FAKE_SYSTEMCTL = r"""#!/bin/sh
echo "$*" >>"$FAKE_LOG"
if [ "$1" = show ] && [ "$2" = -p ]; then
	case "$3" in
	ActiveState) cat "$FAKE_DIR/active" ;;
	Result) cat "$FAKE_DIR/result" ;;
	ExecMainStatus) cat "$FAKE_DIR/status" ;;
	esac
	exit 0
fi
if [ "$1" = stop ] && [ "$2" = qt-demo-launcher.service ]; then
	if [ "$(cat "$FAKE_DIR/active")" = active ]; then
		echo failed >"$FAKE_DIR/active"
		echo "$FAKE_STOP_RESULT" >"$FAKE_DIR/result"
		echo "$FAKE_STOP_STATUS" >"$FAKE_DIR/status"
	fi
fi
exit 0
"""


class ModeSwitch(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        d = self.tmp.name
        bindir = os.path.join(d, "bin")
        os.mkdir(bindir)
        with open(os.path.join(bindir, "systemctl"), "w") as f:
            f.write(FAKE_SYSTEMCTL)
        os.chmod(os.path.join(bindir, "systemctl"), 0o755)
        self.log = os.path.join(d, "log")
        self.env = dict(os.environ,
                        PATH=bindir + os.pathsep + os.environ["PATH"],
                        FAKE_LOG=self.log, FAKE_DIR=d,
                        FAKE_STOP_RESULT="exit-code", FAKE_STOP_STATUS="1",
                        FPD_VIDEO_SOURCE_FILE=os.path.join(d, "video-source"),
                        FPD_MODE_LOCK=os.path.join(d, "lock"))

    def tearDown(self):
        self.tmp.cleanup()

    def launcher(self, active, result="success", status="0"):
        for k, v in (("active", active), ("result", result), ("status", status)):
            with open(os.path.join(self.tmp.name, k), "w") as f:
                f.write(v + "\n")

    def run_set(self, mode, **env):
        p = subprocess.run(["sh", SCRIPT, "set", mode], env=dict(self.env, **env),
                           capture_output=True, text=True, timeout=30)
        self.assertEqual(p.returncode, 0, p.stderr)
        self.assertEqual(p.stdout.strip(), mode)
        with open(self.log) as f:
            return f.read().splitlines()

    def test_switch_to_external_clears_the_sigterm_exit_1(self):
        self.launcher("active")
        calls = self.run_set("external")
        self.assertIn("stop qt-demo-launcher.service", calls)
        self.assertIn("reset-failed qt-demo-launcher.service", calls)
        self.assertLess(calls.index("stop qt-demo-launcher.service"),
                        calls.index("reset-failed qt-demo-launcher.service"))

    def test_an_already_failed_launcher_stays_failed(self):
        self.launcher("failed", "exit-code", "1")
        calls = self.run_set("external")
        self.assertIn("stop qt-demo-launcher.service", calls)
        self.assertNotIn("reset-failed qt-demo-launcher.service", calls)

    def test_another_end_of_the_stop_is_not_cleared(self):
        for result, status in (("signal", "11"), ("timeout", "0"), ("exit-code", "2")):
            with self.subTest(result=result, status=status):
                open(self.log, "w").close()
                self.launcher("active")
                calls = self.run_set("external", FAKE_STOP_RESULT=result,
                                     FAKE_STOP_STATUS=status)
                self.assertNotIn("reset-failed qt-demo-launcher.service", calls)

    def test_switch_to_pi_starts_the_launcher_and_resets_nothing(self):
        self.launcher("inactive")
        calls = self.run_set("pi")
        self.assertIn("start qt-demo-launcher.service", calls)
        self.assertFalse(any(c.startswith("reset-failed") for c in calls), calls)


if __name__ == "__main__":
    unittest.main()
