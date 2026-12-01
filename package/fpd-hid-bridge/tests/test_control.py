"""Host tests of fpd-hid-bridge's control channel (docs/hid-control-protocol.md, part C).

The real bridge binary runs with --no-touch and --hidg-ctrl-fd: its control node is one end of
an AF_UNIX SOCK_SEQPACKET socketpair (64-byte packets keep their boundaries, like hidg). Fake
display-hub and als-dimmer sockets stand in for the backends. An LD_PRELOAD shim (openlog.c)
logs every path the bridge opens and every unix socket it connects to.

    BRIDGE=/path/to/fpd-hid-bridge python3 -m unittest discover -s tests -v
    tests/run.sh        builds the normal and the ThreadSanitizer binaries and runs both
"""

import json
import os
import signal
import socket
import subprocess
import sys
import tempfile
import time
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from fakes import FakeAls, FakeHub  # noqa: E402

BRIDGE = os.environ.get("BRIDGE")
SHIM = os.environ.get("OPENLOG_SHIM")   # tests/run.sh builds it; skipped when unset
REPORT = 64
ID_MAX = 2 ** 53 - 1
OLD_INFO_KEYS = {"bridge", "display_type", "touch", "serializer", "display_mcu", "ser_mcu"}   # 0.1.0


def setUpModule():
    if not BRIDGE or not os.access(BRIDGE, os.X_OK):
        raise unittest.SkipTest("set BRIDGE to the fpd-hid-bridge binary (tests/run.sh does)")


class Bridge:
    """One bridge process and the host end of its control node."""

    def __init__(self, tmp, hub_path, als_path, extra=(), env_extra=None, hidg_like=False):
        self.tmp = tmp
        self.host, dev = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        if hidg_like:
            # f_hid holds one report until the host's next interrupt poll: with the smallest
            # send buffer the bridge's end blocks after about two unread reports.
            dev.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 1)
        self.openlog = os.path.join(tmp, "openlog")
        self.errlog = os.path.join(tmp, "stderr")
        env = dict(os.environ)
        if SHIM:
            env["LD_PRELOAD"] = SHIM
            env["OPENLOG"] = self.openlog
            for k, v in (env_extra or {}).items():
                env[k] = v.replace("{fd}", str(dev.fileno()))
        args = [BRIDGE, "--no-touch", "--profile=service", f"--hidg-ctrl-fd={dev.fileno()}",
                f"--hub-sock={hub_path}", f"--als-sock={als_path}",
                f"--gadget-dir={tmp}/gadget", "--usb-if=lo", f"--leases={tmp}/leases",
                f"--web-port={self.web_port(tmp)}", f"--sysfs-params={tmp}/params",
                f"--udc-dir={tmp}/udc", *extra]
        self.err = open(self.errlog, "wb")
        self.p = subprocess.Popen(args, pass_fds=[dev.fileno()], stderr=self.err, env=env)
        dev.close()
        self.seq = 0
        self.events = []
        self.started = time.monotonic()

    @staticmethod
    def web_port(tmp):
        with open(os.path.join(tmp, "web_port")) as f:
            return int(f.read())

    def send(self, ch, obj, seq=None):
        if seq is None:
            self.seq = self.seq % 255 + 1
            seq = self.seq
        raw = obj if isinstance(obj, bytes) else json.dumps(obj, separators=(",", ":")).encode()
        chunks = [raw[i:i + 60] for i in range(0, len(raw), 60)] or [b""]
        for i, c in enumerate(chunks):
            flags = (1 if i == 0 else 0) | (2 if i == len(chunks) - 1 else 0)
            self.host.send(bytes([ch, seq, flags, len(c)]) + c + bytes(60 - len(c)))
        return seq

    def recv_msg(self, timeout):
        """The next whole message: (ch, seq, text), or None."""
        self.host.settimeout(timeout)
        parts, head = [], None
        try:
            while True:
                r = self.host.recv(REPORT)
                if not r:
                    return None
                ch, seq, flags, n = r[0], r[1], r[2], r[3]
                if flags & 1:
                    parts, head = [], (ch, seq)
                elif head != (ch, seq):
                    raise AssertionError(f"interleaved fragment {ch}/{seq} inside {head}")
                parts.append(r[4:4 + n])
                if flags & 2:
                    return head[0], head[1], b"".join(parts).decode()
        except socket.timeout:
            return None

    def call(self, ch, obj, timeout=5.0):
        """Request, then the reply on its ch/seq; events that arrive meanwhile are kept."""
        seq = self.send(ch, obj)
        end = time.monotonic() + timeout
        while time.monotonic() < end:
            m = self.recv_msg(max(0.01, end - time.monotonic()))
            if m is None:
                break
            if m[0] == 3 and m[1] == 0:
                self.events.append(json.loads(m[2]))
                continue
            if (m[0], m[1]) == (ch, seq):
                return json.loads(m[2])
            raise AssertionError(f"unexpected message {m}")
        raise AssertionError(f"no reply to ch{ch} {obj} within {timeout} s")

    def wait_events(self, seconds, until=None):
        end = time.monotonic() + seconds
        while time.monotonic() < end:
            if until and until(self.events):
                return True
            m = self.recv_msg(max(0.01, min(0.2, end - time.monotonic())))
            if m and m[0] == 3 and m[1] == 0:
                self.events.append(json.loads(m[2]))
        return bool(until and until(self.events))

    def stderr(self):
        if not self.err.closed:
            self.err.flush()
        with open(self.errlog, errors="replace") as f:
            return f.read()

    def opened(self):
        try:
            with open(self.openlog) as f:
                return [line.split(" ", 2) for line in f.read().splitlines()]
        except FileNotFoundError:
            return []

    def fds(self):
        out = []
        for fd in os.listdir(f"/proc/{self.p.pid}/fd"):
            try:
                out.append(os.readlink(f"/proc/{self.p.pid}/fd/{fd}"))
            except OSError:
                pass
        return out

    def stop(self, sig=signal.SIGTERM, timeout=6.0):
        if self.p.poll() is None:
            self.p.send_signal(sig)
        t0 = time.monotonic()
        try:
            rc = self.p.wait(timeout)
        except subprocess.TimeoutExpired:
            self.p.kill()
            rc = self.p.wait()
            raise AssertionError("bridge did not exit within %.1f s of SIGTERM" % timeout)
        finally:
            self.host.close()
            self.err.close()
        return rc, time.monotonic() - t0


class Base(unittest.TestCase):
    hub_up = True
    als_up = True

    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="fpd-bridge-test-")
        self.hub_path = os.path.join(self.tmp, "hub.sock")
        self.als_path = os.path.join(self.tmp, "als.sock")
        os.makedirs(f"{self.tmp}/gadget/strings/0x409")
        with open(f"{self.tmp}/gadget/strings/0x409/serialnumber", "w") as f:
            f.write("1000000005d9f56d-svc\n")
        with open(f"{self.tmp}/gadget/strings/0x409/product", "w") as f:
            f.write("FPD Remote Display (14.6-fhd, service)\n")
        with open(f"{self.tmp}/gadget/UDC", "w") as f:
            f.write("fake.usb\n")
        os.makedirs(f"{self.tmp}/udc/fake.usb")
        self.udc_state("configured")
        os.makedirs(f"{self.tmp}/params")
        for k, v in {"dp_kick_count": 7, "link_lost_count": 8, "link_retrain_count": 9,
                     "bus_wedge_count": 0}.items():
            with open(f"{self.tmp}/params/{k}", "w") as f:
                f.write(f"{v}\n")
        # a free port for the "web" check; nothing listens on it unless a test does
        s = socket.socket()
        s.bind(("127.0.0.1", 0))
        self.web_port = s.getsockname()[1]
        s.close()
        with open(f"{self.tmp}/web_port", "w") as f:
            f.write(str(self.web_port))
        self.hub = FakeHub(self.hub_path) if self.hub_up else None
        self.als = FakeAls(self.als_path) if self.als_up else None
        self.b = None

    def start(self, extra=(), env_extra=None, hidg_like=False):
        self.b = Bridge(self.tmp, self.hub_path, self.als_path, extra, env_extra, hidg_like)
        time.sleep(0.3)
        # the unsolicited start-up message comes first (§8); tests see the stream after it
        m = self.b.recv_msg(2.0)
        self.assertIsNotNone(m, "no start-up message")
        self.b.hello = json.loads(m[2])
        self.assertEqual(m[:2], (3, 0))
        return self.b

    def udc_state(self, state):
        with open(f"{self.tmp}/udc/fake.usb/state", "w") as f:
            f.write(state + "\n")

    def tearDown(self):
        if self.b and self.b.p.poll() is None:
            self.b.stop()
        for s in (self.hub, self.als):
            if s:
                s.close()
        if self.b:
            self.assertNotIn("ThreadSanitizer", self.b.stderr(), "TSan report")
        if self.b and SHIM:
            bad = [p for _, _, p in [x for x in self.b.opened() if len(x) == 3 and x[0] == "open"]
                   if p.startswith("/dev/i2c")]
            self.assertEqual(bad, [], "the bridge opened an I2C device")


# --------------------------------------------------------------------------- channel 0

class Channel0(Base):
    def test_get_info_hub_up_matches_0_1_0_fields(self):
        b = self.start()
        with open(f"{self.tmp}/leases", "w") as f:
            f.write("1795813670 06:a4:bd:c0:f7:b1 10.83.83.2 adav-zbox 01:06:a4\n")
        r = b.call(0, {"command": "get_info"})
        self.assertEqual(r["status"], "success")
        d = r["data"]
        self.assertTrue(OLD_INFO_KEYS <= set(d), d)
        # S9: the hub-mapped values, field by field, in 0.1.0's shape
        self.assertEqual(d["display_mcu"], {"version": "1.12", "build": "2026-11-15 16:01"})
        self.assertEqual(d["ser_mcu"], {"version": "1.17", "build": "2026-10-28 14:48"})
        self.assertEqual(d["serializer"], {"config_mode": 1, "unique_id3": 0, "mask_id_rev": 48})
        self.assertEqual(d["touch"], {"contacts": 0, "max_x": 0, "max_y": 0, "width_mm": 323, "height_mm": 182})
        self.assertEqual(d["bridge"], "0.3.0")
        self.assertEqual(d["profile"], "service")
        self.assertEqual(d["usb"], {"serial": "1000000005d9f56d-svc", "product": "FPD Remote Display (14.6-fhd, service)"})
        self.assertEqual(d["net"], {"lo": "127.0.0.1", "lease": "10.83.83.2"})
        self.assertIsNone(d["web_url"], "nothing listens on the web port")
        self.assertEqual(d["hub"], "up")
        self.assertEqual(d["age_s"], 0)

    def test_get_info_web_url_when_something_listens(self):
        srv = socket.socket()
        srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        srv.bind(("0.0.0.0", self.web_port))
        srv.listen(1)
        try:
            d = self.start().call(0, {"command": "get_info"})["data"]
            self.assertEqual(d["web_url"], f"http://127.0.0.1:{self.web_port}/")
            self.assertIsNone(d["net"]["lease"], "no lease file")
        finally:
            srv.close()

    def test_get_info_floor_and_hub_age(self):
        """§7: one real display.get_info per 10 s; age_s = the bridge's cache age + the hub's age_ms."""
        self.hub.info_age_ms = 4000
        b = self.start()
        ages = [b.call(0, {"command": "get_info"})["data"]["age_s"] for _ in range(8)]
        self.assertEqual(self.hub.count("display.get_info"), 1)
        self.assertGreaterEqual(ages[0], 4.0)
        self.assertLess(ages[0], 4.2)
        self.assertGreaterEqual(ages[-1], ages[0])
        # channel 2 shares the cache
        r = b.call(2, {"v": 1, "id": 5, "cmd": "display.get_info"})
        self.assertTrue(r["ok"])
        self.assertGreaterEqual(r["data"]["age_s"], 4.0)
        self.assertEqual(self.hub.count("display.get_info"), 1)

    def test_get_info_cached_after_the_hub_went_away_says_down(self):
        """Rig R3: inside the 10 s floor the cached parts stay, but hub is "down", not "up"."""
        b = self.start()
        self.assertEqual(b.call(0, {"command": "get_info"})["data"]["hub"], "up")
        self.hub.close()
        self.hub = None
        time.sleep(0.3)
        d = b.call(0, {"command": "get_info"})["data"]
        self.assertEqual((d["hub"], d["display_mcu"]["version"]), ("down", "1.12"))
        self.assertIsNotNone(d["age_s"])

    def test_link_status_from_hub_and_sysfs_fallback(self):
        b = self.start()
        d = b.call(0, {"command": "link_status"})["data"]
        self.assertEqual(d, {"dp_kick_count": 1, "link_lost_count": 2, "link_retrain_count": 5,
                             "bus_wedge_count": 0, "bus_reset_count": -1})
        self.hub.close()
        time.sleep(0.3)
        d = b.call(0, {"command": "link_status"})["data"]
        self.assertEqual(d, {"dp_kick_count": 7, "link_lost_count": 8, "link_retrain_count": 9,
                             "bus_wedge_count": 0, "bus_reset_count": -1})
        self.hub = None

    def test_panel_power_read_set_rate_and_errors(self):
        b = self.start()
        r = b.call(0, {"command": "panel_power"})
        self.assertEqual((r["status"], r["data"]["on"]), ("success", 1))
        r = b.call(0, {"command": "panel_power", "on": 0})
        self.assertEqual(r["status"], "success")
        self.assertIn(r["data"]["on"], (0, 1))   # read straight after the set: may be the old state
        self.assertEqual(self.hub.requests[-1]["params"], {"on": False})
        b.call(0, {"command": "panel_power", "on": True})
        r = b.call(0, {"command": "panel_power", "on": 1})
        self.assertEqual((r["code"], r["reason"]), ("busy", "rate_limited"), "3 sets within 1 s")
        self.assertEqual(self.hub.count("panel.set_power"), 2)
        time.sleep(1.1)
        self.hub.errors["panel.set_power"] = {"code": "io_error", "errno": 121, "device": "ioc", "message": "Remote I/O error"}
        r = b.call(0, {"command": "panel_power", "on": 1})
        self.assertEqual((r["code"], r["message"]), ("io_error", "display MCU write failed"))
        self.hub.errors["panel.get_power"] = {"code": "io_error", "errno": 121, "device": "ioc", "message": "x"}
        r = b.call(0, {"command": "panel_power"})
        self.assertEqual((r["code"], r["message"]), ("io_error", "display MCU read failed"))

    def test_unknown_and_bad_requests(self):
        b = self.start()
        r = b.call(0, {"command": "frobnicate"})
        self.assertEqual((r["status"], r["code"], r["message"]), ("error", "unknown_command", "unknown command frobnicate"))
        r = b.call(0, {"nothing": 1})
        self.assertEqual((r["code"], r["message"]), ("bad_request", "no command"))
        r = b.call(0, b"not json")
        self.assertEqual(r["code"], "bad_request")
        r = b.call(7, {"x": 1})
        self.assertEqual((r["code"], r["message"]), ("unknown_channel", "unknown channel"))
        r = b.call(0, {"command": "get_info", "pad": "x" * 9000})
        self.assertEqual(r["code"], "too_long")
        self.assertEqual(b.call(0, {"command": "link_status"})["status"], "success", "still answering")


class Channel0HubDown(Base):
    hub_up = False

    def test_get_info_always_succeeds_without_the_hub(self):
        """R3: bridge facts present, the hub's parts null, hub "down"; panel_power hub_down."""
        b = self.start()
        r = b.call(0, {"command": "get_info"})
        self.assertEqual(r["status"], "success")
        d = r["data"]
        self.assertEqual((d["display_mcu"], d["ser_mcu"], d["serializer"]), (None, None, None))
        self.assertEqual((d["hub"], d["age_s"]), ("down", None))
        self.assertEqual(d["profile"], "service")
        self.assertEqual(d["usb"]["serial"], "1000000005d9f56d-svc")
        r = b.call(0, {"command": "panel_power"})
        self.assertEqual(r["code"], "hub_down")


class Channel0HubBusy(Base):
    def test_busy_hub_with_and_without_a_cache(self):
        b = self.start()
        self.hub.flash_lock = True
        d = b.call(0, {"command": "get_info"})["data"]
        self.assertEqual((d["hub"], d["display_mcu"], d["age_s"]), ("busy", None, None))
        self.hub.flash_lock = False
        time.sleep(5.1)   # the back-off
        d = b.call(0, {"command": "get_info"})["data"]
        self.assertEqual((d["hub"], d["display_mcu"]["version"]), ("up", "1.12"))
        # later, the display bus reserved again: the cached parts with their age, hub "busy"
        self.hub.flash_lock = True
        self.hub.info_age_ms = 0
        n = self.hub.count("display.get_info")
        time.sleep(10.1)   # past the 10 s floor, so the bridge asks the hub again
        d = b.call(0, {"command": "get_info"})["data"]
        self.assertEqual(self.hub.count("display.get_info"), n + 1)
        self.assertEqual((d["hub"], d["display_mcu"]["version"]), ("busy", "1.12"))
        self.assertGreaterEqual(d["age_s"], 10.0)


# --------------------------------------------------------------------------- channel 2

REFUSED = ["fpga.read", "fpga.write", "ioc.read", "ioc.write", "reg.read", "reg.write",
           "hub.get_trace", "hub.subscribe", "hub.unsubscribe", "backlight.set", "made.up"]


class Channel2(Base):
    def test_refused_namespaces_never_reach_the_hub(self):
        b = self.start()
        for i, cmd in enumerate(REFUSED):
            r = b.call(2, {"v": 1, "id": 100 + i, "cmd": cmd, "params": {"reg": 4098, "len": 2}})
            self.assertEqual(r, {"v": 1, "id": 100 + i, "ok": False,
                                 "error": {"code": "unsupported", "reason": "bridge_refused",
                                           "message": "not allowed over USB"}}, cmd)
        self.assertEqual([c for c in self.hub.calls if c in REFUSED], [])

    def test_allowed_passthrough_and_id_mapping(self):
        b = self.start()
        for hid in (0, 1, 123456789, ID_MAX):
            r = b.call(2, {"v": 1, "id": hid, "cmd": "hub.ping"})
            self.assertEqual(r, {"v": 1, "id": hid, "ok": True, "data": {}})
            self.assertIsInstance(r["id"], int)
        # the hub saw the bridge's own ids and deadline_ms 1500, never the host's
        own = [q["id"] for q in self.hub.requests if q["cmd"] == "hub.ping"]
        self.assertEqual(len(set(own)), 4)
        self.assertTrue(all(q.get("deadline_ms") == 1500 for q in self.hub.requests))
        r = b.call(2, {"v": 1, "cmd": "hub.ping"})
        self.assertEqual((r["id"], r["error"]["code"]), (None, "bad_request"), "missing id")
        for bad in (-1, 1.5, ID_MAX + 2, "7"):
            r = b.call(2, {"v": 1, "id": bad, "cmd": "hub.ping"})
            self.assertEqual((r["id"], r["error"]["code"]), (None, "bad_request"), bad)
        r = b.call(2, b"[1,2]")
        self.assertEqual((r["id"], r["error"]["code"]), (None, "bad_request"))
        r = b.call(2, {"v": 2, "id": 9, "cmd": "hub.ping"})
        self.assertEqual((r["id"], r["error"]["code"], r["error"]["supported"]), (9, "bad_request", [1]))
        r = b.call(2, {"v": 1, "id": 9})
        self.assertEqual((r["id"], r["error"]["code"]), (9, "bad_request"))
        r = b.call(2, {"v": 1, "id": 10, "cmd": "link.get_status"})
        self.assertEqual((r["id"], r["data"]["params"]["link_lost_count"]), (10, 2))

    def test_hub_errors_pass_through_with_the_host_id(self):
        b = self.start()
        self.hub.errors["thermal.read"] = {"code": "device_absent", "device": "fpga_legacy", "message": "absent"}
        r = b.call(2, {"v": 1, "id": 77, "cmd": "thermal.read"})
        self.assertEqual(r, {"v": 1, "id": 77, "ok": False, "error": self.hub.errors["thermal.read"]})

    def test_floors_under_a_hammer(self):
        """§7: semantic reads at most once per 2 s per command, display.get_info once per 10 s."""
        b = self.start()
        t0 = time.monotonic()
        n = 0
        while time.monotonic() - t0 < 3.0:
            for cmd in ("thermal.read", "ld.get", "display.get_info", "panel.get_power"):
                r = b.call(2, {"v": 1, "id": n, "cmd": cmd})
                self.assertTrue(r["ok"], r)
                self.assertIn("age_s", r["data"])
                n += 1
        self.assertGreater(n, 100)
        for cmd in ("thermal.read", "ld.get", "panel.get_power"):
            self.assertLessEqual(self.hub.count(cmd), 2, cmd)
        self.assertEqual(self.hub.count("display.get_info"), 1)

    def test_set_power_rate_limit(self):
        b = self.start()
        rs = [b.call(2, {"v": 1, "id": i, "cmd": "panel.set_power", "params": {"on": bool(i % 2)}}) for i in range(4)]
        self.assertEqual([r["ok"] for r in rs[:2]], [True, True])
        self.assertEqual([r["error"]["reason"] for r in rs[2:]], ["rate_limited", "rate_limited"])
        self.assertEqual(self.hub.count("panel.set_power"), 2)

    def test_flash_lock_back_off_and_cached_reads(self):
        """S9: during the back-off a read with a cache gets it with display_busy; without one, or
        a write, gets busy/backoff. No hub request with I2C goes out meanwhile."""
        b = self.start()
        b.call(2, {"v": 1, "id": 1, "cmd": "thermal.read"})   # cached now
        time.sleep(2.1)
        self.hub.flash_lock = True
        r = b.call(2, {"v": 1, "id": 2, "cmd": "thermal.read"})
        self.assertEqual((r["ok"], r["data"].get("display_busy")), (True, True), "the cache, with display_busy")
        n = self.hub.i2c_calls()
        r = b.call(2, {"v": 1, "id": 3, "cmd": "ld.get"})
        self.assertEqual(r["error"], {"code": "busy", "reason": "backoff", "message": "display busy"})
        r = b.call(2, {"v": 1, "id": 4, "cmd": "panel.set_power", "params": {"on": True}})
        self.assertEqual(r["error"]["reason"], "backoff")
        r = b.call(0, {"command": "panel_power", "on": 1})
        self.assertEqual((r["code"], r["reason"]), ("busy", "backoff"))
        r = b.call(2, {"v": 1, "id": 5, "cmd": "thermal.read"})
        self.assertTrue(r["data"]["display_busy"])
        self.assertEqual(self.hub.i2c_calls(), n, "nothing reached the hub during the back-off")
        self.assertTrue(b.call(2, {"v": 1, "id": 6, "cmd": "hub.ping"})["ok"], "no-I2C commands are not held back")
        self.hub.flash_lock = False
        time.sleep(5.1)
        r = b.call(2, {"v": 1, "id": 7, "cmd": "ld.get"})
        self.assertTrue(r["ok"])

    def test_hub_hang_timeout_then_in_flight(self):
        """§6: the reply within 3 s even when the hub never answers; the timed-out bus request
        counts as in flight, so the next bus request is busy/in_flight (no second one queued)."""
        b = self.start()
        self.hub.hang.add("thermal.read")
        t0 = time.monotonic()
        r = b.call(2, {"v": 1, "id": 1, "cmd": "thermal.read"})
        dt = time.monotonic() - t0
        self.assertEqual(r["error"], {"code": "internal", "reason": "hub_down", "message": "display-hub not reachable"})
        self.assertGreater(dt, 2.4)
        self.assertLess(dt, 3.0)
        r = b.call(2, {"v": 1, "id": 2, "cmd": "ld.get"})
        self.assertEqual(r["error"]["reason"], "in_flight")
        self.assertTrue(b.call(2, {"v": 1, "id": 3, "cmd": "hub.ping"})["ok"])
        self.assertIn("display-hub: no reply within 2500 ms", b.stderr())
        self.assertIn("display-hub: answering again", b.stderr())


# --------------------------------------------------------------------------- channel 1

class Channel1(Base):
    def test_passthrough_and_write_rate(self):
        b = self.start()
        r = b.call(1, {"version": "1.0", "command": "get_status"})
        self.assertEqual((r["status"], r["data"]["brightness"]), ("success", 3))
        rs = [b.call(1, {"version": "1.0", "command": "set_brightness", "params": {"brightness": 10 + i}}) for i in range(11)]
        self.assertTrue(all(r["status"] == "success" for r in rs[:10]))
        self.assertEqual((rs[10]["code"], rs[10]["reason"]), ("busy", "rate_limited"))
        self.assertEqual(self.als.count("set_brightness"), 10)

    def test_get_ld_status_cached(self):
        b = self.start()
        r1 = b.call(1, {"version": "1.0", "command": "get_ld_status"})
        self.assertNotIn("age_s", r1["data"])
        r2 = b.call(1, {"version": "1.0", "command": "get_ld_status"})
        self.assertIn("age_s", r2["data"])
        self.assertEqual(self.als.count("get_ld_status"), 1)
        time.sleep(2.1)
        b.call(1, {"version": "1.0", "command": "get_ld_status"})
        self.assertEqual(self.als.count("get_ld_status"), 2)

    def test_als_down_and_no_reply(self):
        b = self.start()
        self.als.hang.add("get_config")
        t0 = time.monotonic()
        r = b.call(1, {"version": "1.0", "command": "get_config"})
        self.assertEqual((r["code"], r["message"]), ("als_down", "no reply from als-dimmer"))
        self.assertLess(time.monotonic() - t0, 2.5)
        self.als.close()
        self.als = None
        time.sleep(0.2)
        r = b.call(1, {"version": "1.0", "command": "get_status"})
        self.assertEqual((r["code"], r["message"]), ("als_down", "als-dimmer not reachable"))


class LdControls(Base):
    """ld_controls.* over channel 2 (§6, §7) and the ld_controls / lux events (§8), bridge 0.3.0."""

    def test_get_set_restore_pass_through_with_client_usb(self):
        b = self.start()
        r = b.call(2, {"v": 1, "id": 5, "cmd": "ld_controls.get"})
        self.assertEqual((r["id"], r["ok"], r["data"]["fpga"]), (5, True, "legacy"))
        r = b.call(2, {"v": 1, "id": 6, "cmd": "ld_controls.set", "params": {"alpha1": 48, "client": "web"}})
        self.assertEqual((r["id"], r["data"]["written"]), (6, {"alpha1": 48}))
        q = [x for x in self.hub.requests if x["cmd"] == "ld_controls.set"][-1]
        self.assertEqual(q["params"], {"alpha1": 48, "client": "usb"}, "the host cannot pose as another writer")
        r = b.call(2, {"v": 1, "id": 7, "cmd": "ld_controls.set"})            # no params: the hub's bad_params
        self.assertEqual([x for x in self.hub.requests if x["cmd"] == "ld_controls.set"][-1]["params"], {"client": "usb"})
        r = b.call(2, {"v": 1, "id": 8, "cmd": "ld_controls.restore", "params": {"force": True}})
        self.assertTrue(r["ok"])
        q = [x for x in self.hub.requests if x["cmd"] == "ld_controls.restore"][-1]
        self.assertEqual(q["params"], {"force": True, "client": "usb"})
        self.assertEqual(b.call(0, {"command": "get_info"})["data"]["features"], ["ld_controls", "lux_event"])

    def test_limits(self):
        b = self.start()
        time.sleep(1.1)
        ok = [b.call(2, {"v": 1, "id": i, "cmd": "ld_controls.set", "params": {"ld": True}}) for i in range(3)]
        self.assertEqual([r["ok"] for r in ok[:2]], [True, True])
        self.assertEqual(ok[2]["error"], {"code": "busy", "reason": "rate_limited", "message": "display busy"})
        self.assertEqual(self.hub.count("ld_controls.set"), 2)
        r1 = b.call(2, {"v": 1, "id": 10, "cmd": "ld_controls.restore"})
        r2 = b.call(2, {"v": 1, "id": 11, "cmd": "ld_controls.restore"})
        self.assertTrue(r1["ok"])
        self.assertEqual(r2["error"]["reason"], "rate_limited", "one restore per 10 s")
        # a get at 1 Hz (and faster) always reaches the hub: it answers from its record
        for i in range(5):
            self.assertTrue(b.call(2, {"v": 1, "id": 20 + i, "cmd": "ld_controls.get"})["ok"])
        self.assertEqual(self.hub.count("ld_controls.get"), 5)

    def test_flash_lock_back_off(self):
        b = self.start()
        self.hub.flash_lock = True
        r = b.call(2, {"v": 1, "id": 1, "cmd": "ld_controls.set", "params": {"ld": False}})
        self.assertEqual(r["error"]["reason"], "flash_lock")
        r = b.call(2, {"v": 1, "id": 2, "cmd": "ld_controls.set", "params": {"ld": False}})
        self.assertEqual(r["error"]["reason"], "backoff")
        self.assertEqual(self.hub.count("ld_controls.set"), 1)
        # the get still goes to the hub during the back-off (the record needs no bus)
        self.assertTrue(b.call(2, {"v": 1, "id": 3, "cmd": "ld_controls.get"})["ok"])

    def test_restore_after_a_usb_panel_power_on(self):
        b = self.start()
        b.call(0, {"command": "panel_power", "on": 1})
        end = time.time() + 3
        while time.time() < end and not self.hub.count("ld_controls.restore"):
            time.sleep(0.05)
        q = [x for x in self.hub.requests if x["cmd"] == "ld_controls.restore"]
        self.assertEqual(len(q), 1)
        self.assertEqual(q[0]["params"], {"client": "usb"})
        time.sleep(1.2)
        b.call(0, {"command": "panel_power", "on": 0})
        time.sleep(1.5)
        self.assertEqual(self.hub.count("ld_controls.restore"), 1, "not after a power-off")

    def test_ld_controls_event_snapshot_and_changes(self):
        b = self.start()
        r = b.call(3, {"subscribe": ["ld_controls"]})
        self.assertEqual(r["data"]["subscribed"], ["ld_controls"])
        self.assertTrue(b.wait_events(2, lambda ev: any(e["event"] == "ld_controls" for e in ev)))
        snap = [e for e in b.events if e["event"] == "ld_controls"][0]["data"]
        self.assertEqual((snap["by"], snap["revision"], snap["controls"]["pc_strength"]["value"]), ("snapshot", 3, 160))
        subs = [x["params"]["events"] for x in self.hub.requests if x["cmd"] == "hub.subscribe"]
        self.assertIn(["ld_controls.changed"], subs)
        b.events.clear()
        ch = dict(LD_SNAPSHOT_CHANGED)
        self.hub.push_events([{"event": "ld_controls.changed", "data": ch}])
        b.call(2, {"v": 1, "id": 1, "cmd": "hub.ping"})        # the hub sends events with its next reply
        self.assertTrue(b.wait_events(2, lambda ev: any(e["event"] == "ld_controls" for e in ev)))
        ev = [e for e in b.events if e["event"] == "ld_controls"][0]["data"]
        self.assertEqual((ev["by"], ev["revision"]), ("web", 4))
        # unsubscribed: the hub subscription goes too
        b.call(3, {"subscribe": []})
        time.sleep(0.3)                                       # the reply first, then the hub
        self.assertEqual(self.hub.requests[-1]["cmd"], "hub.unsubscribe")

    def test_lux_event(self):
        b = self.start()
        b.call(3, {"subscribe": ["lux"]})
        self.assertTrue(b.wait_events(2, lambda ev: any(e["event"] == "lux" for e in ev)))
        self.assertEqual([e["data"] for e in b.events if e["event"] == "lux"], [{"lux": 1.0, "valid": True}])
        b.events.clear()
        self.als.replies["get_status"]["lux"] = 1.8          # within 1 lux: no event
        b.wait_events(1.5)
        self.assertEqual([e for e in b.events if e["event"] == "lux"], [])
        self.als.replies["get_status"]["lux"] = 250.0
        self.assertTrue(b.wait_events(2, lambda ev: any(e["event"] == "lux" for e in ev)))
        self.assertEqual([e["data"]["lux"] for e in b.events if e["event"] == "lux"], [250.0])
        b.events.clear()
        self.als.replies["get_status"]["lux"] = 254.0          # within 2 %: no event
        b.wait_events(1.5)
        self.assertEqual([e for e in b.events if e["event"] == "lux"], [])
        self.assertEqual(self.hub.count("als.read"), 0, "no hub read while als-dimmer's lux is live")

    def test_brightness_event_says_whether_nits_are_trustworthy(self):
        st = self.als.replies["get_status"]
        st.update(calibrated=True, calibration_source="reference")
        b = self.start()
        b.call(3, {"subscribe": ["brightness"]})
        self.assertTrue(b.wait_events(2, lambda ev: any(e["event"] == "brightness" for e in ev)))
        self.assertEqual([e["data"] for e in b.events if e["event"] == "brightness"],
                         [{"percent": 3, "nits": 45.77, "calibrated": True, "calibration_source": "reference"}])
        b.events.clear()
        st["calibration_source"] = "measured"            # the owner's calibration replaced the table
        self.assertTrue(b.wait_events(2.5, lambda ev: any(e["event"] == "brightness" for e in ev)))
        self.assertEqual([e["data"]["calibration_source"] for e in b.events if e["event"] == "brightness"], ["measured"])

    def test_no_power_reads_for_the_event_without_an_ioc(self):
        """The 12.3" NQ1 has no display IOC: once the hub says ioc absent, subscribing to
        panel_power makes no panel.get_power reads (each was a failed transaction at 0x66);
        the panel_power event does not come there, the device event says why."""
        self.hub.replies["display.get_state"]["devices"]["ioc"] = {"state": "absent"}
        b = self.start()
        r = b.call(3, {"subscribe": ["panel_power", "device"]})
        self.assertEqual(r["status"], "success")
        self.assertTrue(b.wait_events(2.5, lambda ev: any(e["event"] == "device" and e["data"].get("device") == "ioc"
                                                          for e in ev)))
        time.sleep(1.5)
        self.assertEqual(self.hub.count("panel.get_power"), 0)
        self.assertFalse([e for e in b.events if e["event"] == "panel_power"])

    def test_lux_from_the_hub_before_als_dimmers_first_read(self):
        """The NQ1 rig: als-dimmer started in manual mode never read the sensor; get_status said lux
        0.0 (null from als-dimmer 3b58f8e on) with lux_age_ms null, and the bridge sent 0 as valid.
        A null age means no reading: the hub's als.read instead; no event when that fails too."""
        for lux in (0.0, None):
            with self.subTest(lux=lux):
                self.als.replies["get_status"]["lux"] = lux
                self.als.replies["get_status"]["lux_age_ms"] = None
                self.hub.replies["als.read"] = {"lux": 291.92, "raw": [0, 0, 0, 178], "valid": True}
                b = self.start()
                b.call(3, {"subscribe": ["lux"]})
                self.assertTrue(b.wait_events(2.5, lambda ev: any(e["event"] == "lux" for e in ev)))
                self.assertEqual([e["data"]["lux"] for e in b.events if e["event"] == "lux"], [291.92])
                b.stop()
                self.b = None
        # no reading anywhere: no event
        self.hub.errors["als.read"] = {"code": "io_error", "errno": 121, "device": "fpga_legacy", "message": "x"}
        b = self.start()
        b.call(3, {"subscribe": ["lux"]})
        b.wait_events(2.5)
        self.assertEqual([e for e in b.events if e["event"] == "lux"], [])

    def test_lux_falls_back_to_the_hub_when_stale(self):
        self.als.replies["get_status"]["lux"] = 9.0
        self.als.replies["get_status"]["lux_age_ms"] = 60000   # manual mode with minimal_i2c
        self.hub.replies["als.read"] = {"lux": 412.0, "raw": [0, 0, 1, 156], "valid": True}
        b = self.start()
        b.call(3, {"subscribe": ["lux"]})
        self.assertTrue(b.wait_events(2, lambda ev: any(e["event"] == "lux" for e in ev)))
        self.assertEqual([e["data"]["lux"] for e in b.events if e["event"] == "lux"], [412.0])
        time.sleep(3.2)
        self.assertLessEqual(self.hub.count("als.read"), 3, "the 2 s floor")


LD_SNAPSHOT_CHANGED = {"fpga": "legacy", "applied": True, "revision": 4, "by": "web",
                       "controls": {"ld": {"value": False, "source": "remembered", "age_s": 0.0}}}


# --------------------------------------------------------------------------- channel 3

def names(events):
    return [e["event"] for e in events]


class Channel3(Base):
    def test_subscribe_snapshot_and_change_events(self):
        b = self.start()
        time.sleep(1.5)
        self.assertEqual(self.als.count("get_status"), 0, "no polling without a subscription")
        self.assertEqual(self.hub.count("display.get_state"), 0)
        r = b.call(3, {"subscribe": ["brightness", "mode", "privacy"]})
        self.assertEqual(r, {"status": "success", "data": {"subscribed": ["brightness", "mode", "privacy"]}})
        self.assertTrue(b.wait_events(2, lambda ev: len(ev) >= 3))
        self.assertEqual(sorted(names(b.events)), ["brightness", "mode", "privacy"], "the snapshot")
        self.assertIn({"event": "brightness", "data": {"percent": 3, "nits": 45.77}}, b.events)
        self.assertIn({"event": "privacy", "data": {"level": 0, "film": False}}, b.events)
        b.events.clear()
        b.wait_events(1.5)
        self.assertEqual(b.events, [], "no event without a change")
        b.call(1, {"version": "1.0", "command": "set_brightness", "params": {"brightness": 40}})
        self.assertTrue(b.wait_events(2, lambda ev: any(e["event"] == "brightness" for e in ev)))
        self.assertEqual([e["data"]["percent"] for e in b.events if e["event"] == "brightness"], [40])
        self.assertEqual(self.hub.count("display.get_state"), 0, "no hub poll for als events")
        b.call(3, {"subscribe": []})
        n = self.als.count("get_status")
        time.sleep(2.2)
        self.assertEqual(self.als.count("get_status"), n, "unsubscribed: polling stops")

    def test_bad_subscriptions(self):
        b = self.start()
        r = b.call(3, {"subscribe": ["brightness", "weather"]})
        self.assertEqual((r["code"], r["message"]), ("bad_params", "unknown event weather"))
        r = b.call(3, {"listen": True})
        self.assertEqual(r["code"], "bad_request")

    def test_device_and_panel_events_from_the_hub(self):
        b = self.start()
        r = b.call(3, {"subscribe": ["panel_power", "device"]})
        self.assertEqual(r["data"]["subscribed"], ["panel_power", "device"])
        b.wait_events(2.5, lambda ev: len(ev) >= 4)
        self.assertIn("hub.subscribe", self.hub.calls, "after the reply, before the snapshot")
        self.assertIn({"event": "device", "data": {"device": "hub", "state": "present"}}, b.events)
        self.assertIn({"event": "device", "data": {"device": "ioc", "state": "present"}}, b.events)
        self.assertIn({"event": "panel_power", "data": {"on": True}}, b.events, "the snapshot read")
        self.assertNotIn("ser_mgr", json.dumps(b.events), "unknown states are not events")
        b.events.clear()
        self.hub.push_events([{"event": "device.state", "data": {"device": "ioc", "state": "absent", "errno": 121}},
                              {"event": "fpga.reconfigured", "data": {"changed": ["release_id"]}}])
        b.call(2, {"v": 1, "id": 1, "cmd": "hub.ping"})   # the hub sends them before this reply
        b.wait_events(0.5, lambda ev: len(ev) >= 2)
        self.assertEqual(b.events[:2], [{"event": "device", "data": {"device": "ioc", "state": "absent"}},
                                        {"event": "device", "data": {"device": "fpga", "reconfigured": True}}])
        # panel_power after a set: a real read 1 s later
        b.events.clear()
        b.call(0, {"command": "panel_power", "on": 0})
        self.assertTrue(b.wait_events(2.5, lambda ev: {"event": "panel_power", "data": {"on": False}} in ev))

    def test_panel_power_from_another_clients_read(self):
        """display-hub dc825f8 names IOC 0x0100 panel_power in display.get_state: a read by
        another hub client (the web page) shows as an event within one 2 s poll."""
        b = self.start()
        b.call(3, {"subscribe": ["panel_power"]})
        self.assertTrue(b.wait_events(2.0, lambda ev: {"event": "panel_power", "data": {"on": True}} in ev))
        b.events.clear()
        n = self.hub.count("panel.get_power")
        self.hub.replies["display.get_state"]["registers"] = [
            {"device": "ioc", "reg": 256, "name": "panel_power", "dir": "read", "raw": [0],
             "value": {"on": False}, "ms_ago": 100, "session": 4}]
        self.assertTrue(b.wait_events(3.0, lambda ev: {"event": "panel_power", "data": {"on": False}} in ev))
        self.assertEqual(self.hub.count("panel.get_power"), n, "no I2C read of its own for it")

    def test_overflow(self):
        b = self.start()
        b.call(3, {"subscribe": ["device"]})
        b.wait_events(1.0)
        b.events.clear()
        flips = [{"event": "device.state", "data": {"device": "ioc", "state": "absent" if i % 2 == 0 else "present"}}
                 for i in range(40)]
        self.hub.push_events(flips)
        b.call(2, {"v": 1, "id": 1, "cmd": "hub.ping"})
        b.wait_events(1.0, lambda ev: any(e["event"] == "overflow" for e in ev))
        self.assertEqual(names(b.events).count("device"), 32)
        self.assertEqual(b.events[32], {"event": "overflow", "data": {"dropped": 8}})

    def test_events_wait_for_a_reply_and_never_interleave(self):
        """S1: an event never splits a reply; during a slow request they queue."""
        b = self.start()
        b.call(3, {"subscribe": ["device"]})
        b.wait_events(1.0)
        b.events.clear()
        self.hub.push_events([{"event": "device.state", "data": {"device": "fpga_new", "state": "absent"}}])
        big = b.call(2, {"v": 1, "id": 2, "cmd": "hub.get_capabilities"})   # recv_msg asserts no interleaving
        self.assertTrue(big["ok"])
        b.wait_events(0.5, lambda ev: len(ev) >= 1)
        self.assertIn({"event": "device", "data": {"device": "fpga_new", "state": "absent"}}, b.events)


class Channel3Started(Base):
    def test_started_message_at_start_up(self):
        """§8: one bridge/started message at start-up, outside any subscription, and no other."""
        b = self.start()
        self.assertEqual(b.hello, {"event": "bridge", "data": {"started": True}})
        self.assertNotIn("message dropped", b.stderr(), "one report: never a second fragment")
        self.assertFalse(b.wait_events(1.5, until=lambda ev: ev), "nothing else unsubscribed")


class Channel3HubAbsent(Base):
    hub_up = False

    def test_subscribe_without_hub_then_hub_appears(self):
        b = self.start()
        r = b.call(3, {"subscribe": ["panel_power", "device"]})
        self.assertEqual(r["status"], "success")
        b.wait_events(6.0)
        self.assertEqual(b.events, [{"event": "device", "data": {"device": "hub", "state": "absent"}}])
        if SHIM:
            t = [float(ts) for what, ts, p in b.opened() if what == "connect" and p == self.hub_path]
            gaps = [y - x for x, y in zip(t, t[1:])]
            self.assertGreaterEqual(len(t), 3)
            self.assertGreaterEqual(min(gaps), 1990, f"reconnect attempts {gaps} ms apart")
        self.hub = FakeHub(self.hub_path)
        self.assertTrue(b.wait_events(3.0, lambda ev: {"event": "device", "data": {"device": "hub", "state": "present"}} in ev))
        self.assertTrue(b.wait_events(3.0, lambda ev: {"event": "device", "data": {"device": "ioc", "state": "present"}} in ev))
        self.assertIn("hub.subscribe", self.hub.calls)


class Startup(Base):
    hub_up = False
    als_up = False

    def test_both_backends_appear_later(self):
        """Addition 4: attaches by itself, one log line per transition."""
        b = self.start()
        time.sleep(4.5)
        self.hub = FakeHub(self.hub_path)
        self.als = FakeAls(self.als_path)
        time.sleep(2.5)
        err = b.stderr()
        for name in ("display-hub", "als-dimmer"):
            self.assertEqual(err.count(f"{name}: not reachable"), 1, err)
            self.assertEqual(err.count(f"{name}: connected"), 1, err)
        self.assertEqual(b.call(0, {"command": "get_info"})["data"]["hub"], "up")
        self.assertEqual(b.call(1, {"version": "1.0", "command": "get_status"})["status"], "success")
        self.hub.close()
        time.sleep(0.5)
        self.hub = FakeHub(self.hub_path)
        time.sleep(2.5)
        err = b.stderr()
        self.assertEqual(err.count("display-hub: connection lost"), 1, err)
        self.assertEqual(err.count("display-hub: connected"), 2, err)


# --------------------------------------------------------------------------- process

class Process(Base):
    def test_sigterm_idle(self):
        b = self.start()
        b.call(0, {"command": "link_status"})
        rc, dt = b.stop()
        self.assertEqual(rc, 0)
        self.assertLess(dt, 1.5)

    def test_sigterm_with_subscriptions(self):
        b = self.start()
        b.call(3, {"subscribe": ["brightness", "mode", "privacy", "panel_power", "device"]})
        b.wait_events(1.0)
        rc, dt = b.stop()
        self.assertEqual(rc, 0)
        self.assertLess(dt, 1.5)

    def test_sigterm_during_a_blocked_hub_call(self):
        b = self.start()
        self.hub.hang.add("thermal.read")
        b.send(2, {"v": 1, "id": 1, "cmd": "thermal.read"})
        time.sleep(0.5)
        rc, dt = b.stop()
        self.assertEqual(rc, 0)
        self.assertLess(dt, 3.5, "within the hub wait (2.5 s) plus the 1 s poll")

    def test_gadget_gone_exits_1(self):
        b = self.start()
        b.host.shutdown(socket.SHUT_RDWR)
        self.assertEqual(b.p.wait(3), 1)
        self.assertIn("the gadget is gone", b.stderr())
        b.stop()

    # a host reset: ESHUTDOWN from the shim while the gadget stays bound
    def start_resettable(self):
        if not SHIM:
            self.skipTest("OPENLOG_SHIM not set")
        self.trigger = f"{self.tmp}/eshutdown"
        return self.start(env_extra={"FAKE_ESHUTDOWN_FD": "{fd}", "FAKE_ESHUTDOWN_TRIGGER": self.trigger})

    def reset_link(self, b, burst=1):
        """The host resets the link with a request queued: the bridge's next reads fail."""
        with open(self.trigger, "w") as f:
            f.write(f"{burst}\n")
        return b.send(0, {"command": "link_status"})

    def test_host_reset_burst_is_one_reset(self):
        """f_hid fails a burst of reads for one reset (rig: about 10 when the NUC de-authorized the
        device): one reset in the log and the budget, no exit."""
        b = self.start_resettable()
        seq = self.reset_link(b, burst=15)
        m = b.recv_msg(6.0)
        self.assertEqual(m[:2], (0, seq), "answered once the burst is over")
        self.assertIsNone(b.p.poll())
        err = b.stderr()
        self.assertEqual(err.count("the host reset the link; waiting"), 1, err)
        self.assertEqual(err.count("ctrl: link back after"), 1, err)

    def test_host_reset_is_ridden_out(self):
        """ESHUTDOWN with the UDC still bound: no exit; wait for "configured", then go on, with
        the subscriptions dropped (the host's tools lost their nodes)."""
        b = self.start_resettable()
        b.call(3, {"subscribe": ["brightness"]})
        b.wait_events(1.0)
        self.udc_state("default")
        seq = self.reset_link(b)
        self.assertIsNone(b.recv_msg(1.5), "nothing while the host has not configured the device")
        self.assertIsNone(b.p.poll(), "still running")
        polls = self.als.count("get_status")
        self.udc_state("configured")
        m = b.recv_msg(2.0)
        while m and m[:2] == (3, 0):
            m = b.recv_msg(2.0)
        self.assertEqual(m[:2], (0, seq), "the queued request is answered after the reset")
        self.assertEqual(json.loads(m[2])["status"], "success")
        time.sleep(2.5)
        self.assertLessEqual(self.als.count("get_status"), polls + 1, "subscriptions dropped")
        err = b.stderr()
        self.assertIn("ctrl: the host reset the link; waiting", err)
        self.assertIn("ctrl: link back after", err)
        self.assertNotIn("gadget is gone", err)
        self.assertEqual(b.call(0, {"command": "get_info"})["status"], "success")

    def test_host_reset_with_the_gadget_gone_exits_1(self):
        b = self.start_resettable()
        self.udc_state("not attached")
        self.reset_link(b)
        time.sleep(0.5)
        self.assertIsNone(b.p.poll(), "waiting for the host")
        with open(f"{self.tmp}/gadget/UDC", "w") as f:
            f.write("\n")   # the gadget unbound (fpd-usb-gadget.sh down)
        self.assertEqual(b.p.wait(3), 1)
        self.assertIn("ctrl: the gadget is gone, exiting", b.stderr())
        b.stop()

    def test_host_resetting_the_link_too_often_exits_1(self):
        """Bounded: more than 10 resets within 30 s and systemd takes over."""
        b = self.start_resettable()
        for i in range(10):
            seq = self.reset_link(b)
            m = b.recv_msg(3.0)
            self.assertEqual(m[:2], (0, seq), f"reset {i + 1} ridden out")
        self.reset_link(b)
        self.assertEqual(b.p.wait(3), 1)
        self.assertIn("the host reset the link 10 times within 30 s, exiting", b.stderr())
        b.stop()

    def test_old_i2c_option_is_ignored(self):
        b = self.start(extra=["--i2c=/dev/i2c-1"])
        self.assertIsNone(b.p.poll(), "still running")
        self.assertIn("--i2c is ignored since 0.2.0", b.stderr())
        b.call(0, {"command": "get_info"})
        b.call(0, {"command": "panel_power"})

    def test_no_i2c_device_opened(self):
        """Addition 5: no /dev/i2c* among the bridge's fds, and none ever opened (the openlog shim
        sees every open/openat/fopen; tearDown checks it for every test)."""
        b = self.start()
        for c in ({"command": "get_info"}, {"command": "panel_power"}, {"command": "panel_power", "on": 1},
                  {"command": "link_status"}):
            b.call(0, c)
        b.call(2, {"v": 1, "id": 1, "cmd": "thermal.read"})
        self.assertEqual([f for f in b.fds() if "i2c" in f], [])
        if not SHIM:
            self.skipTest("OPENLOG_SHIM not set")
        opened = [p for what, _, p in b.opened() if what == "open"]
        self.assertTrue(any(p.endswith("serialnumber") for p in opened), "the shim sees the bridge's opens")
        self.assertEqual([p for p in opened if "i2c" in p], [])


# --------------------------------------------------------------------------- fpd-ctl

def load_fpd_ctl():
    import importlib.machinery
    import importlib.util
    path = os.path.join(HERE, "..", "host", "fpd-ctl")
    loader = importlib.machinery.SourceFileLoader("fpd_ctl", path)
    spec = importlib.util.spec_from_loader("fpd_ctl", loader)
    mod = importlib.util.module_from_spec(spec)
    loader.exec_module(mod)
    return mod


class FpdCtl(Base):
    """host/fpd-ctl's framing against the real bridge. Without a hidraw node here, a relay
    stands in for one: fpd-ctl writes report ID 0 + 64 bytes, the bridge gets the 64."""

    def test_fpd_ctl_against_the_bridge(self):
        import threading
        mod = load_fpd_ctl()
        b = self.start()
        ctl_end, relay_end = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        stop = []

        def relay():
            import select
            while not stop:
                r, _, _ = select.select([relay_end, b.host], [], [], 0.2)
                if relay_end in r:
                    d = relay_end.recv(65)
                    self.assertEqual((len(d), d[0]), (65, 0), "hidraw write: report ID 0 + 64 bytes")
                    b.host.send(d[1:])
                if b.host in r:
                    relay_end.send(b.host.recv(64))
        t = threading.Thread(target=relay, daemon=True)
        t.start()
        try:
            c = mod.Bridge.__new__(mod.Bridge)
            c.fd, c.seq, c.hub_id, c.events = ctl_end.fileno(), 254, 2 ** 53 - 3, []
            seqs = []
            for _ in range(3):
                r = c.call(mod.CH_BRIDGE, '{"command":"get_info"}')
                seqs.append(c.seq)
                self.assertEqual(r["data"]["hub"], "up")
            self.assertEqual(seqs, [255, 1, 2], "seq wraps 255 -> 1, never 0")
            r = c.hub("thermal.read")
            self.assertEqual((r["ok"], r["id"]), (True, 2 ** 53 - 2))
            r = c.hub("ioc.read", {"reg": 4098, "len": 2})
            self.assertEqual(r["error"]["reason"], "bridge_refused")
            r = c.call(mod.CH_EVENTS, json.dumps({"subscribe": ["brightness"]}))
            self.assertEqual(r["data"]["subscribed"], ["brightness"])
            m = c.recv(2.0)
            self.assertEqual(m[:2], (3, 0))
            self.assertEqual(m[2]["event"], "brightness")
        finally:
            stop.append(1)
            t.join(1)
            ctl_end.close()
            relay_end.close()

    def test_fpd_ctl_soak(self):
        """fpd-ctl soak: 3 s of the 1 Hz load against the real bridge; the summary counts every
        reply and the events, and nothing is refused at 1 Hz."""
        import io
        import threading
        mod = load_fpd_ctl()
        b = self.start()
        ctl_end, relay_end = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        stop = []

        def relay():
            import select
            while not stop:
                r, _, _ = select.select([relay_end, b.host], [], [], 0.2)
                if relay_end in r:
                    b.host.send(relay_end.recv(65)[1:])
                if b.host in r:
                    relay_end.send(b.host.recv(64))
        t = threading.Thread(target=relay, daemon=True)
        t.start()
        out, old = io.StringIO(), sys.stdout
        try:
            c = mod.Bridge.__new__(mod.Bridge)
            c.fd, c.seq, c.hub_id, c.events = ctl_end.fileno(), 1, 1, []
            sys.stdout = out
            mod.soak(c, 3, False)
        finally:
            sys.stdout = old
            stop.append(1)
            t.join(1)
            ctl_end.close()
            relay_end.close()
        s = json.loads(out.getvalue().strip().splitlines()[-1])
        self.assertEqual(s["fpga"], "legacy")
        for k in ("ld_controls.get", "ld_controls.set", "get_status", "set_brightness"):
            self.assertEqual(list(s["replies"][k]), ["ok"], (k, s["replies"][k]))
            self.assertGreaterEqual(s["replies"][k]["ok"], 3)
        self.assertIn("ld_controls", s["events"])
        self.assertIn("lux", s["events"])

    def test_soak_events_keep_coming(self):
        """The rig's finding (NQ1, 2026-12-01): in a 90 s changing-values soak the host stopped
        getting events after about 20 s. 40 s of the soak's pattern (four requests a second, an
        ld_controls.changed for every set, a brightness change every second): events must keep
        arriving in the second half too, and the subscription must hold."""
        import io
        import threading
        mod = load_fpd_ctl()
        rev = [10]

        def on_set(req):
            rev[0] += 1
            self.hub.events_before.extend([{"event": "ld_controls.changed",   # answer() holds the lock
                                   "data": {"fpga": "legacy", "applied": True, "revision": rev[0], "by": "usb",
                                            "controls": {"alpha1": {"value": rev[0], "source": "remembered"}}}}])
        if not SHIM:
            self.skipTest("needs the openlog shim's f_hid emulation (tests/run.sh builds it)")
        self.hub.on_request = {"ld_controls.set": on_set}
        # f_hid: a written report stays queued for one interrupt poll (here 2 ms)
        b = self.start(env_extra={"FAKE_HIDG_FD": "{fd}", "FAKE_HIDG_HOLD_MS": "2"})
        ctl_end, relay_end = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        stop = []

        def relay():
            import select
            while not stop:
                r, _, _ = select.select([relay_end, b.host], [], [], 0.2)
                if relay_end in r:
                    b.host.send(relay_end.recv(65)[1:])
                if b.host in r:
                    relay_end.send(b.host.recv(64))
        t = threading.Thread(target=relay, daemon=True)
        t.start()
        out, old = io.StringIO(), sys.stdout
        try:
            c = mod.Bridge.__new__(mod.Bridge)
            c.fd, c.seq, c.hub_id, c.events = ctl_end.fileno(), 1, 1, []
            sys.stdout = out
            mod.soak(c, 40, False, report_s=20)
        finally:
            sys.stdout = old
            stop.append(1)
            t.join(1)
            ctl_end.close()
            relay_end.close()
        lines = [json.loads(x) for x in out.getvalue().strip().splitlines()]
        first, last = lines[0], lines[-1]
        for name in ("ld_controls", "brightness"):
            n1 = first["events"].get(name, 0)
            n2 = last["events"].get(name, 0) - n1
            self.assertGreaterEqual(n1, 15, (name, first))
            self.assertGreaterEqual(n2, 15, ("events stopped in the second half", name, last))
        self.assertEqual(last.get("resubscribed", 0), 0, last)
        self.assertNotIn("host not reading", b.stderr())

    def test_events_survive_a_busy_host(self):
        """The mechanism behind the rig's event loss, made deterministic: 1 s after an event the
        bridge checked once whether the node was writable, and f_hid is not right after any
        reply (one report queued until the host's next poll). A host busy with requests at that
        moment was taken for gone. Here the host sends requests back to back for 1.5 s after an
        event; its subscription must hold and the next event must arrive."""
        if not SHIM:
            self.skipTest("needs the openlog shim's f_hid emulation (tests/run.sh builds it)")
        b = self.start(env_extra={"FAKE_HIDG_FD": "{fd}", "FAKE_HIDG_HOLD_MS": "2"})
        r = b.call(3, {"subscribe": ["brightness"]})
        self.assertEqual(r["status"], "success")
        self.assertTrue(b.wait_events(2, lambda ev: any(e["event"] == "brightness" for e in ev)))
        end = time.time() + 1.5
        i = 0
        while time.time() < end:
            i += 1
            self.assertTrue(b.call(2, {"v": 1, "id": i, "cmd": "hub.ping"})["ok"])
        self.assertNotIn("host not reading", b.stderr())
        b.events.clear()
        self.als.replies["get_status"]["brightness"] = 77
        self.assertTrue(b.wait_events(2.5, lambda ev: any(e["event"] == "brightness" for e in ev)),
                        "the subscription is still there")

    def test_a_host_that_stops_reading_loses_its_subscriptions(self):
        """The other side of the rule: a host tool that exits without unsubscribing (it neither
        reads nor sends) still has its subscriptions dropped, so the polls stop."""
        b = self.start(hidg_like=True)
        r = b.call(3, {"subscribe": ["brightness", "lux"]})
        self.assertEqual(r["status"], "success")
        # the host goes away without reading: the snapshot events fill the node
        n0 = self.als.count("get_status")
        end = time.time() + 6
        while time.time() < end and "host not reading" not in b.stderr():
            self.als.replies["get_status"]["brightness"] += 1     # an event every second
            time.sleep(0.5)
        self.assertIn("host not reading, subscriptions dropped", b.stderr())
        n = self.als.count("get_status")
        time.sleep(2.2)
        self.assertLessEqual(self.als.count("get_status") - n, 1, "the polls stopped")
        self.assertGreater(n, n0)

    def test_events_subscribe_again_after_a_bridge_restart(self):
        """A restart of the bridge alone keeps the host's node: fpd-ctl events subscribes again
        on the bridge's start-up message and goes on receiving events."""
        import io
        import threading
        mod = load_fpd_ctl()
        cur = [self.start()]
        ctl_end, relay_end = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        stop = []

        def relay():
            import select
            while not stop:
                b = cur[0]
                try:
                    r, _, _ = select.select([relay_end, b.host], [], [], 0.1)
                    if relay_end in r:
                        b.host.send(relay_end.recv(65)[1:])
                    if b.host in r:
                        d = b.host.recv(64)
                        if d:
                            relay_end.send(d)
                except (OSError, ValueError):
                    time.sleep(0.05)   # the bridge is being swapped
        t = threading.Thread(target=relay, daemon=True)
        t.start()
        out = io.StringIO()
        done = []
        loop = None
        try:
            c = mod.Bridge.__new__(mod.Bridge)
            c.fd, c.seq, c.hub_id, c.events = ctl_end.fileno(), 0, 1000, []
            self.assertEqual(mod.subscribe(c, ["brightness"])["status"], "success")
            loop = threading.Thread(target=mod.events_loop, args=(c, ["brightness"], out, lambda: done),
                                    daemon=True)
            loop.start()
            time.sleep(1.5)
            self.assertIn('"brightness"', out.getvalue(), "the snapshot")
            # restart the bridge alone: a new process on a new "node", the host fd stays
            old = cur[0]
            old.stop()
            b2 = Bridge(self.tmp, self.hub_path, self.als_path)
            self.b = b2
            cur[0] = b2
            n = self.als.count("get_status")
            time.sleep(2.5)
            self.assertIn('"event": "bridge"', out.getvalue())
            self.assertGreaterEqual(self.als.count("get_status"), n + 1, "polling again: subscribed")
            self.als.replies["get_status"]["brightness"] = 77
            deadline = time.monotonic() + 3
            while '"percent": 77' not in out.getvalue() and time.monotonic() < deadline:
                time.sleep(0.1)
            self.assertIn('"percent": 77', out.getvalue(), "events from the restarted bridge")
        finally:
            done.append(1)
            stop.append(1)
            if loop:
                loop.join(3)   # it checks done once per recv (1 s); then the fds can go
            t.join(1)
            ctl_end.close()
            relay_end.close()


if __name__ == "__main__":
    unittest.main()
