#!/usr/bin/env python3
"""als-dimmer-sweep-child.py --display=hub (display-hub-web docs/calibration-plan.md §2, §5, §6, §8)
against fakes: an als-dimmer socket with the brightness hold, a display-hub socket with the
deserializer pattern, a spotread on PATH whose reading follows the brightness, and a USB sysfs
tree with the colorimeter. No device needed.

    python3 -m unittest discover -s package/disp-tester/tests -v      (from the br-wrapper root)
"""
import importlib.util
import json
import os
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
SCRIPT = os.path.join(HERE, "..", "src", "als-dimmer-sweep-child.py")

spec = importlib.util.spec_from_file_location("sweep", SCRIPT)
sweep = importlib.util.module_from_spec(spec)
spec.loader.exec_module(sweep)

NITS_PER_PCT = 14.1


class LineServer:
    """A unix-socket line server; handle(obj) -> reply obj."""

    def __init__(self, path, handle):
        self.path = path
        self.handle = handle
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.sock.bind(path)
        self.sock.listen(8)
        self.stopped = False
        threading.Thread(target=self._accept, daemon=True).start()

    def _accept(self):
        while not self.stopped:
            try:
                conn, _ = self.sock.accept()
            except OSError:
                return
            threading.Thread(target=self._serve, args=(conn,), daemon=True).start()

    def _serve(self, conn):
        buf = b""
        with conn:
            while True:
                try:
                    chunk = conn.recv(65536)
                except OSError:
                    return
                if not chunk:
                    return
                buf += chunk
                while b"\n" in buf:
                    line, buf = buf.split(b"\n", 1)
                    reply = self.handle(json.loads(line))
                    try:
                        conn.sendall((json.dumps(reply) + "\n").encode())
                    except OSError:
                        return

    def close(self):
        self.stopped = True
        self.sock.close()


class FakeAls:
    def __init__(self, state_file):
        self.state_file = state_file
        self.mode = "auto"
        self.brightness = 40
        self.token = None
        self.until = 0
        self.writes = []            # (command, params)
        self.refused = []
        self.privacy_film = False
        self.thermal_limit = 100
        self.lock = threading.Lock()
        self.publish()

    def publish(self):
        with open(self.state_file + ".b", "w") as f:
            f.write(str(self.brightness))

    def restart(self):              # forgets the hold, as a daemon restart does
        with self.lock:
            self.token = None

    def ok(self, data=None, msg="ok"):
        return {"status": "success", "message": msg, "data": data or {}}

    def err(self, code, msg, **extra):
        return {"status": "error", "message": msg, "data": dict(extra, error_code=code)}

    def handle(self, req):
        with self.lock:
            cmd, p = req.get("command"), req.get("params") or {}
            held = self.token and time.monotonic() < self.until
            if not held:
                self.token = None
            if cmd in sweep.ALS_WRITE_COMMANDS:
                tok = p.get("hold_token")
                if held and tok != self.token:
                    self.refused.append(cmd)
                    return self.err("HELD", "held", owner="calibration", left_s=10)
                if not held and tok:
                    self.refused.append(cmd)
                    return self.err("HOLD_LOST", "hold ended")
                self.writes.append((cmd, dict(p)))
            if cmd == "get_status":
                return self.ok({"mode": self.mode, "brightness": self.brightness,
                                "privacy_mode": {"enabled": self.privacy_film}, "privacy": {"level": 0},
                                "thermal_limit_percent": self.thermal_limit, "held": None})
            if cmd == "get_config":
                return self.ok({"output_type": "dimmer2048"})
            if cmd == "get_calibration_info":
                return self.ok({"table_path": "/x/calibrations/dimmer_12_3_nq1v1.csv"})
            if cmd == "get_ld_status":
                return self.ok({"ld": {"available": True, "dynamic_enabled": False}})
            if cmd == "hold":
                if p.get("token"):
                    if not held or p["token"] != self.token:
                        return self.err("HOLD_LOST", "lost")
                    self.until = time.monotonic() + p.get("lease_s", 30)
                    return self.ok({"token": self.token})
                if held:
                    return self.err("HELD", "held", owner="calibration", left_s=10)
                self.token = "t0k3n"
                self.until = time.monotonic() + p.get("lease_s", 30)
                return self.ok({"token": self.token, "owner": p.get("owner"), "lease_s": 30, "left_s": 30})
            if cmd == "release":
                if held and p.get("token") == self.token:
                    self.token = None
                    return self.ok()
                return self.err("HOLD_LOST", "no such hold")
            if cmd == "set_mode":
                self.mode = p["mode"]
                return self.ok({"mode": self.mode})
            if cmd == "set_brightness":
                self.brightness = p["brightness"]
                self.publish()
                return self.ok({"brightness": self.brightness})
            return self.err("UNKNOWN_COMMAND", "unknown")


class FakeHub:
    def __init__(self, state_file):
        self.state_file = state_file
        self.pattern = "off"
        self.owner = None
        self.src_video = True
        self.calls = []
        self.ld = {"ld": True, "pc": True, "pc_strength": 200, "alpha1": 48, "alpha2": 144}
        self.thermal = None         # None: no IOC (device_not_configured)
        self.lock = threading.Lock()
        self.publish()

    def publish(self):
        with open(self.state_file + ".white", "w") as f:
            f.write("1" if self.pattern == "white" and self.src_video else "0")

    def handle(self, req):
        with self.lock:
            cmd, p = req.get("cmd"), req.get("params") or {}
            self.calls.append((cmd, dict(p)))
            ok = lambda d: {"v": 1, "id": req["id"], "ok": True, "data": d}  # noqa: E731
            if cmd == "serdes.get_pattern":
                return ok({"available": True, "generator": "des", "pattern": self.pattern, "on": self.pattern != "off",
                           "owner": self.owner, "left_s": 300, "src_video": self.src_video, "last_end": None})
            if cmd == "serdes.set_pattern":
                if p.get("extend"):
                    return ok({"done": "extended"})
                self.pattern = p["pattern"]
                self.owner = p["owner"] if p["pattern"] != "off" else None
                self.publish()
                return ok({"done": "on" if p["pattern"] != "off" else "off"})
            if cmd == "hub.get_info":
                return ok({"display_type": "12.3-nq1v1.1", "hub_version": "0.2.0"})
            if cmd == "ld_controls.get":
                return ok({"fpga": "legacy", "controls": {k: {"value": v} for k, v in self.ld.items()}})
            if cmd == "thermal.read":
                if self.thermal is None:
                    return {"v": 1, "id": req["id"], "ok": False,
                            "error": {"code": "unsupported", "reason": "device_not_configured"}}
                return ok({"bl_temp_c": self.thermal, "valid": True})
            return {"v": 1, "id": req["id"], "ok": False, "error": {"code": "unknown_command"}}


# .scale: a factor on every reading from now on; .once: a factor on the next reading only.
FAKE_SPOTREAD = """#!/bin/sh
b=$(cat "$FAKE_SPOT_STATE.b"); w=$(cat "$FAKE_SPOT_STATE.white")
[ -f "$FAKE_SPOT_STATE.dark" ] && w=0
f=1; [ -f "$FAKE_SPOT_STATE.scale" ] && f=$(cat "$FAKE_SPOT_STATE.scale")
if [ -f "$FAKE_SPOT_STATE.once" ]; then f=$(cat "$FAKE_SPOT_STATE.once"); rm -f "$FAKE_SPOT_STATE.once"; fi
python3 -c "import sys; b=float(sys.argv[1]); w=int(sys.argv[2]); f=float(sys.argv[3]); y=(b*%s*f if w else 0.30); print('Result is XYZ: 1 2 3, Yxy: %%.4f 0.312 0.333' %% y)" "$b" "$w" "$f"
""" % NITS_PER_PCT


class SweepHubTest(unittest.TestCase):
    def setUp(self):
        self.d = tempfile.mkdtemp(prefix="sweep-hub-")
        j = lambda *p: os.path.join(self.d, *p)  # noqa: E731
        self.state = j("spot")
        self.als = FakeAls(self.state)
        self.hub = FakeHub(self.state)
        self.als_srv = LineServer(j("als.sock"), self.als.handle)
        self.hub_srv = LineServer(j("hub.sock"), self.hub.handle)
        os.makedirs(j("bin"))
        with open(j("bin", "spotread"), "w") as f:
            f.write(FAKE_SPOTREAD)
        os.chmod(j("bin", "spotread"), 0o755)
        dev = j("usb", "1-1")
        os.makedirs(dev)
        for k, v in (("idVendor", "0765"), ("idProduct", "5020"), ("product", "i1Display Pro")):
            with open(os.path.join(dev, k), "w") as f:
                f.write(v + "\n")
        self.status = j("status.json")
        self.record = j("restore.json")
        self.csv = j("out", "sweep.csv")
        self.env = dict(os.environ, PATH=j("bin") + os.pathsep + os.environ["PATH"], FAKE_SPOT_STATE=self.state)

    def tearDown(self):
        self.als_srv.close()
        self.hub_srv.close()
        shutil.rmtree(self.d, ignore_errors=True)

    def args(self, *extra):
        return [sys.executable, SCRIPT, "--display=hub", "--als-socket", os.path.join(self.d, "als.sock"),
                "--hub-socket", os.path.join(self.d, "hub.sock"), "--status-file", self.status,
                "--restore-record", self.record, "--output", self.csv,
                "--usb-sysfs-root", os.path.join(self.d, "usb"), "--settle-seconds", "0",
                "--placement-settle-seconds", "0", "--retry-sleep", "0", "--warmup-seconds", "0",
                "--hub-ctl", "/nonexistent", "--white-point-file", os.path.join(self.d, "none.json"),
                *extra]

    def run_sweep(self, *extra, timeout=60):
        return subprocess.run(self.args(*extra), env=self.env, capture_output=True, text=True, timeout=timeout)

    def st(self):
        with open(self.status) as f:
            return json.load(f)

    def assert_restored(self):
        self.assertEqual(self.als.mode, "auto", "mode put back")
        self.assertEqual(self.hub.pattern, "off", "white off")
        self.assertIsNone(self.als.token, "hold released")
        self.assertFalse(os.path.exists(self.record), "restore record removed after a clean restore")

    # ------------------------------------------------------------------ the good run
    def test_short_sweep_installs_through_the_helper(self):
        helper = os.path.join(self.d, "bin", "install-helper")
        with open(helper, "w") as f:
            f.write('#!/bin/sh\ncp "$1" "%s"\necho /x/calibrations/measured/dimmer_12_3_nq1v1.csv\n'
                    % os.path.join(self.d, "installed.csv"))
        os.chmod(helper, 0o755)
        r = self.run_sweep("--points=short", "--install-calibration", "--install-helper", helper,
                           "--no-calibration-sudo")
        self.assertEqual(r.returncode, 0, r.stderr[-2000:])
        st = self.st()
        self.assertEqual((st["phase"], st["result"]), ("done", "installed"))
        self.assertEqual(st["target"], "/x/calibrations/measured/dimmer_12_3_nq1v1.csv")
        self.assertEqual(len(st["readings"]), 29)
        self.assertEqual([r[0] for r in st["readings"]], sweep.SHORT_STEPS)
        self.assertAlmostEqual(st["readings"][0][1], 100 * NITS_PER_PCT, places=2)
        with open(os.path.join(self.d, "installed.csv")) as f:
            text = f.read()
        for line in ("# provenance=measured", "# method=web-calibration points=short stabilise=off generator=deserializer",
                     "# display_type=12.3-nq1v1.1", "# fpga=legacy",
                     "# ld_state=alpha1=48 alpha2=144 ld=True pc=True pc_strength=200", "# privacy_film=off",
                     "# white_point=none", "# thermal_limit_percent_min=100", "# completed=true"):
            self.assertIn(line + "\n", text)
        self.assertNotIn("# unit=", text)                         # no IOC on the NQ1: no unit line (C11)
        self.assertRegex(text, r"# label=web short \d{4}-\d{2}-\d{2}\n")   # a label for get_calibration_info
        self.assertIn("# ld_dynamic=False\n", text)
        self.assertRegex(text, r"# end_check=pct=100 start=1410.00 end=1410.00 drift_pct=\+0.00\n")
        self.assertIsNone(st["eta_s"])
        self.assertEqual(st["end_check"]["drift_pct"], 0.0)
        # every write carried the hold's token, and nothing was refused
        self.assertTrue(all(p.get("hold_token") == "t0k3n" or c == "release" for c, p in self.als.writes[:-1]))
        self.assertEqual(self.als.refused, [])
        self.assert_restored()
        # the white was asked for as the calibration's, never with the touch flow's tools
        self.assertIn(("serdes.set_pattern", {"generator": "des", "pattern": "white", "owner": "calibration"}),
                      self.hub.calls)
        self.assertNotIn("thermal.read-ok", [c for c, _ in self.hub.calls])

    def test_temperature_through_the_hub_where_there_is_one(self):
        self.hub.thermal = 41.5
        r = self.run_sweep("--points=short")
        self.assertEqual(r.returncode, 0, r.stderr[-2000:])
        self.assertTrue(all(row[2] == 41.5 for row in self.st()["readings"]))
        with open(self.csv) as f:
            text = f.read()
        self.assertIn("# temp_source=display-hub thermal.read\n", text)
        self.assertIn("# temp_start_c=41.5\n", text)

    # ------------------------------------------------------------------ refusals before any change
    def test_refused_with_the_privacy_film_on(self):
        self.als.privacy_film = True
        r = self.run_sweep("--points=short")
        self.assertEqual(r.returncode, 1)
        self.assertIn("privacy film is on", self.st()["reason"])
        self.assertEqual(self.als.writes, [])                     # nothing changed
        self.assertEqual(self.hub.pattern, "off")

    def test_refused_while_another_pattern_is_on_or_without_source(self):
        self.hub.pattern, self.hub.owner = "colorbar", "diagnostics"
        r = self.run_sweep("--points=short")
        self.assertEqual(r.returncode, 1)
        self.assertIn("a test pattern is on (diagnostics)", self.st()["reason"])
        self.assertEqual(self.hub.pattern, "colorbar")            # not touched
        self.hub.pattern, self.hub.owner, self.hub.src_video = "off", None, False
        r = self.run_sweep("--points=short")
        self.assertIn("no video from the source", self.st()["reason"])
        self.assertEqual(self.als.writes, [])

    def test_no_colorimeter(self):
        shutil.rmtree(os.path.join(self.d, "usb", "1-1"))
        r = self.run_sweep("--points=short")
        self.assertEqual(r.returncode, 3)
        self.assertEqual(self.st()["result"], "no_colorimeter")

    # ------------------------------------------------------------------ aborts mid-run (§8)
    def wait_rows(self, n, proc):
        for _ in range(400):
            try:
                if len(self.st()["readings"]) >= n:
                    return
            except (OSError, ValueError):
                pass
            if proc.poll() is not None:
                self.fail("the sweep ended early: " + proc.stderr.read()[-2000:])
            time.sleep(0.05)
        self.fail("rows did not arrive")

    def start(self, *extra):
        return subprocess.Popen(self.args("--points=full", *extra), env=self.env,
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)

    def finish(self, p):
        try:
            _out, err = p.communicate(timeout=60)
        except subprocess.TimeoutExpired:
            p.kill()
            raise
        return p.returncode, err

    def test_source_drop_ends_the_run_and_installs_nothing(self):
        p = self.start("--install-calibration", "--no-calibration-sudo")
        self.wait_rows(5, p)
        with self.hub.lock:
            self.hub.src_video = False
            self.hub.publish()
        rc, err = self.finish(p)
        self.assertEqual(rc, 1, err[-2000:])
        st = self.st()
        self.assertEqual(st["phase"], "failed")
        self.assertIn("the video source stopped sending: the white went dark", st["reason"])
        self.assertIn("the table was not changed", st["reason"])
        self.assertFalse(any("measured" in l for l in err.splitlines() if "installing" in l))
        self.assert_restored()

    def test_a_blip_between_checks_is_caught_by_the_collapse_check(self):
        p = self.start()
        self.wait_rows(8, p)
        open(self.state + ".dark", "w").close()   # dark panel, src_video still true at every check
        rc, err = self.finish(p)
        self.assertEqual(rc, 1, err[-2000:])
        self.assertIn("the reading collapsed", self.st()["reason"])
        self.assert_restored()

    def test_hold_lost_ends_the_run(self):
        p = self.start()
        self.wait_rows(3, p)
        self.als.restart()
        rc, err = self.finish(p)
        self.assertEqual(rc, 1, err[-2000:])
        self.assertIn("brightness hold was lost", self.st()["reason"])
        self.assertEqual(self.hub.pattern, "off")
        self.assertEqual(self.als.mode, "auto")                   # restored without the lost token

    def test_ld_change_and_thermal_limit_end_the_run(self):
        p = self.start()
        self.wait_rows(3, p)
        with self.hub.lock:
            self.hub.ld["pc"] = False
        rc, _err = self.finish(p)
        self.assertEqual(rc, 1)
        self.assertIn("LD / PC changed", self.st()["reason"])
        self.hub.ld["pc"] = True
        self.als.thermal_limit = 100
        p = self.start()
        self.wait_rows(3, p)
        self.als.thermal_limit = 90
        rc, _err = self.finish(p)
        self.assertEqual(rc, 1)
        self.assertIn("thermal limiter cut the backlight to 90 %", self.st()["reason"])
        self.assert_restored()

    def test_cancel_restores(self):
        p = self.start()
        self.wait_rows(4, p)
        p.send_signal(signal.SIGTERM)
        rc, err = self.finish(p)
        self.assertEqual(rc, 143, err[-2000:])
        st = self.st()
        self.assertEqual((st["phase"], st["result"]), ("cancelled", "cancelled"))
        self.assertIn("mode, brightness and the picture were put back", st["reason"])
        self.assert_restored()

    def test_restore_from_record_after_a_kill(self):
        p = self.start()
        self.wait_rows(3, p)
        p.kill()                                                   # no cleanup at all
        p.wait()
        self.assertTrue(os.path.exists(self.record))
        self.assertEqual(self.hub.pattern, "white")
        r = subprocess.run([sys.executable, SCRIPT, "--restore-from-record", self.record,
                            "--als-socket", os.path.join(self.d, "als.sock"),
                            "--hub-socket", os.path.join(self.d, "hub.sock"), "--status-file", self.status],
                           env=self.env, capture_output=True, text=True, timeout=30)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(self.als.mode, "auto")
        self.assertEqual(self.hub.pattern, "off")
        self.assertFalse(os.path.exists(self.record))
        self.assertEqual(self.st()["result"], "interrupted")

    def test_a_blip_inside_one_reading_is_re_measured(self):
        p = self.start()
        self.wait_rows(6, p)
        with open(self.state + ".once", "w") as f:
            f.write("0.67")                                        # .196: 518.8 where 775 was predicted
        rc, err = self.finish(p)
        self.assertEqual(rc, 0, err[-2000:])
        self.assertIn("predicted: re-measuring", err)
        nits = [r[1] for r in self.st()["readings"]]
        self.assertTrue(all(abs(n - pct * NITS_PER_PCT) < 0.01 for (pct, n, _t), n in
                            zip(self.st()["readings"], nits)), "no wrong row kept")

    def test_a_reading_that_stays_off_the_curve_fails(self):
        p = self.start("--install-calibration", "--no-calibration-sudo")
        self.wait_rows(6, p)
        with open(self.state + ".scale", "w") as f:
            f.write("0.8")
        rc, err = self.finish(p)
        self.assertEqual(rc, 1, err[-2000:])
        self.assertIn("stays off the curve", self.st()["reason"])
        self.assert_restored()

    def test_validation_rejects_a_table_that_is_not_monotonic(self):
        class A:
            placement_check = False
            placement_min_nits = 250
        path = os.path.join(self.d, "t.csv")
        rows = [(100, 1410.0), (50, 705.0), (25, 360.0), (10, 141.0), (0, 0.0)]
        def write(rr):
            with open(path, "w") as f:
                f.write(",".join(sweep.CSV_HEADER) + "\n")
                for pct, n in rr:
                    f.write(f"{pct},{n},OK,,0\n")
        write(rows)
        self.assertEqual(sweep.validate_sweep_csv(path, [r[0] for r in rows], A()), (True, "ok"))
        write([(100, 1410.0), (50, 705.0), (25, 760.0), (10, 141.0), (0, 0.0)])
        ok, why = sweep.validate_sweep_csv(path, [r[0] for r in rows], A())
        self.assertFalse(ok)
        self.assertIn("not monotonic", why)
        write([(100, 1410.0), (50, 705.0), (25, 352.0), (10, 141.2), (1, 14.6), (0, 0.0)])   # noise within 2 %
        self.assertTrue(sweep.validate_sweep_csv(path, [100, 50, 25, 10, 1, 0], A())[0])

    # ------------------------------------------------------------------ pure parts
    def test_steps_collapse_and_stability_rules(self):
        self.assertEqual(len(sweep.SHORT_STEPS), 29)
        self.assertEqual(sweep.SHORT_STEPS[:3], [100, 95, 90])
        self.assertEqual(sweep.SHORT_STEPS[-11:], list(range(10, -1, -1)))
        self.assertFalse(sweep.collapsed((15, 228.0), 10, 150.0))
        self.assertTrue(sweep.collapsed((15, 228.0), 10, 30.0))
        self.assertTrue(sweep.collapsed(None, 50, 0.34))           # under 1 cd/m2 above 5 %
        self.assertFalse(sweep.collapsed((1, 15.4), 0, 0.0))
        self.assertEqual(sweep.measured_target("/c/calibrations/t.csv"), "/c/calibrations/measured/t.csv")
        self.assertAlmostEqual(sweep.predicted_nits([(60, 839.1), (65, 909.6)], 55), 768.6, places=1)
        self.assertTrue(sweep.implausible([(65, 909.6), (60, 839.1)], 55, 518.8, 10))
        self.assertFalse(sweep.implausible([(65, 909.6), (60, 839.1)], 55, 770.0, 10))
        self.assertFalse(sweep.implausible([(2, 28.4), (1, 14.6)], 0, 0.0, 10))
        self.assertEqual(sweep.measured_target("/c/calibrations/measured/t.csv"), "/c/calibrations/measured/t.csv")
        flat = [(t * 20.0, 1410.0, 41.5) for t in range(10)]
        self.assertEqual(sweep.stabilise_decision(flat, 180, 0.1, 0.2)[0], True)
        warming = [(t * 20.0, 1400.0 + t * 2.0, 40.0 + t * 0.1) for t in range(10)]   # 0.43 %/min
        self.assertEqual(sweep.stabilise_decision(warming, 180, 0.1, 0.2)[0], False)
        self.assertEqual(sweep.stabilise_decision(flat[:5], 180, 0.1, 0.2)[0], None)   # window not full
        temp_creep = [(t * 20.0, 1410.0, 40.0 + t * 0.05) for t in range(10)]         # light flat, temp moving
        self.assertEqual(sweep.stabilise_decision(temp_creep, 180, 0.1, 0.2)[0], False)

    def test_stabilise_waits_then_sweeps(self):
        r = self.run_sweep("--points=short", "--stabilise", "--stabilise-window-s", "0.3",
                           "--stabilise-interval-s", "0.1", "--stabilise-max-s", "5")
        self.assertEqual(r.returncode, 0, r.stderr[-2000:])
        st = self.st()
        self.assertTrue(st["stabilise_info"]["stable"] or st["stabilise_info"]["waited_s"] >= 0)
        with open(self.csv) as f:
            text = f.read()
        self.assertIn("# stabilise=on method=probe window_s=0.3", text)
        self.assertIn("stable=yes", text)


if __name__ == "__main__":
    unittest.main()
