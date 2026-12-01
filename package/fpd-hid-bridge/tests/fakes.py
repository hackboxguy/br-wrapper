"""Fake display-hub and als-dimmer unix-socket servers for the bridge's host tests.

Derived from display-hub-web's tests/fakes.py (same values, the 12.3" rig's), with what the
bridge tests need on top: requests recorded whole (ids, deadline_ms), commands that hang, the
hub's age_ms on display.get_info, events pushed before a reply, and connection counts."""

import copy
import json
import os
import socket
import tempfile
import threading
import time

I2C_CMDS = {"als.read", "thermal.read", "ld.get", "privacy_film.get", "privacy_light.get",
            "panel.get_power", "panel.set_power", "display.get_info", "fpga.read", "fpga.write",
            "ioc.read", "ioc.write", "reg.read", "reg.write", "ld_controls.set", "ld_controls.restore"}

# display-hub ld_controls.* on the 12.3" NQ1 (legacy FPGA), protocol.md §6.2b
LD_SNAPSHOT = {"fpga": "legacy", "applied": True, "revision": 3,
               "controls": {"ld": {"value": True, "source": "remembered", "age_s": 12.0},
                            "pc": {"value": True, "source": "remembered", "age_s": 12.0},
                            "pc_strength": {"value": 160, "source": "remembered", "age_s": 12.0},
                            "alpha1": {"value": 32, "source": "default"},
                            "alpha2": {"value": 96, "source": "remembered", "age_s": 3.5}}}

INFO = {"display_type": "12.3", "panel": {"width_px": 1920, "height_px": 720, "width_mm": 292, "height_mm": 110},
        "fpga": {"slave": "new", "release_id": [17, 22, 0, 139], "image_version": 139, "image_version_hex": "0x8B",
                 "chip_id_hex": "00010123", "slot": "OTA"},
        "ioc": {"version": "1.12", "build": "2026-11-15 16:01", "app_name": "display_mgr_s4"},
        "ser_mgr": {"version": "1.17", "build": "2026-10-28 14:48", "app_name": None},
        "serializer": {"config_mode": 1, "mask_id_rev": 48, "unique_id3": 0}, "age_ms": 0}

HUB_DEFAULTS = {
    "hub.ping": {},
    "hub.get_info": {"hub_version": "0.1.0", "protocol": 1, "display_type": "12.3", "profile": "12.3"},
    "hub.get_capabilities": {"protocol": 1, "commands": ["hub.ping", "display.get_info", "panel.get_power"]},
    "display.get_state": {"devices": {"fpga_new": {"state": "present"}, "ioc": {"state": "present"},
                                      "ser_mgr": {"state": "unknown"}},
                          "registers": []},
    "link.get_status": {"loaded": True, "params": {"link_lost_count": 2, "dp_kick_count": 1, "bus_wedge_count": 0,
                                                   "link_retrain_count": 5}},
    "display.get_info": INFO,
    "als.read": {"lux": 1.0, "raw": [0, 0, 0, 1], "valid": True},
    "thermal.read": {"bl_temp_c": 33.8, "raw": [1, 82], "valid": True},
    "ld.get": {"ld_alpha": 16, "pc_tune": 64},
    "privacy_film.get": {"on": False, "slave": "new"},
    "privacy_light.get": {"level": 0, "running": True, "present": True},
    "panel.get_power": {"on": True, "raw": 1},
    "hub.subscribe": {"events": ["device.state", "fpga.reconfigured"]},
    "hub.unsubscribe": {"events": []},
    "ld_controls.get": LD_SNAPSHOT,
    "ld_controls.set": dict(LD_SNAPSHOT, written={"alpha1": 48}, unchanged=[], requested={"alpha1": 48}),
    "ld_controls.restore": dict(LD_SNAPSHOT, written={}),
}

ALS_DEFAULTS = {
    "get_status": {"brightness": 3, "nits": 45.77, "mode": "manual", "zone": "night", "lux": 1.0,
                   "privacy": {"available": True, "level": 0, "running": True},
                   "privacy_mode": {"available": True, "enabled": False}},
    "get_ld_status": {"ld": {"dynamic_enabled": True, "current": {"ld_alpha": 16}}},
}


class _Server:
    def __init__(self, path=None):
        self.dir = os.path.dirname(path) if path else tempfile.mkdtemp(prefix="fpd-test-")
        self.path = path or os.path.join(self.dir, "sock")
        self.calls = []        # command names, in order
        self.requests = []     # whole request objects
        self.hang = set()      # commands never answered
        self.connections = 0
        self._live = []
        self._srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self._srv.bind(self.path)
        self._srv.listen(8)
        self._stop = False
        self.lock = threading.Lock()
        self._acceptor = threading.Thread(target=self._accept, daemon=True)
        self._acceptor.start()

    def _accept(self):
        while not self._stop:
            try:
                c, _ = self._srv.accept()
            except OSError:
                return
            self.connections += 1
            self._live.append(c)
            threading.Thread(target=self._serve, args=(c,), daemon=True).start()

    def _serve(self, c):
        buf = b""
        with c:
            while True:
                try:
                    d = c.recv(65536)
                except OSError:
                    return
                if not d:
                    return
                buf += d
                while b"\n" in buf:
                    line, buf = buf.split(b"\n", 1)
                    req = json.loads(line)
                    with self.lock:
                        out = self.answer(req)
                    for o in out:
                        try:
                            c.sendall(json.dumps(o).encode() + b"\n")
                        except OSError:
                            return

    def close(self):
        self._stop = True
        try:
            self._srv.shutdown(socket.SHUT_RDWR)   # wakes the blocked accept()
        except OSError:
            pass
        self._srv.close()
        # a connection accepted just before the close must be shut down too
        self._acceptor.join(2)
        for c in self._live:
            try:
                c.shutdown(socket.SHUT_RDWR)
                c.close()
            except OSError:
                pass
        try:
            os.unlink(self.path)
        except OSError:
            pass

    def count(self, cmds):
        if isinstance(cmds, str):
            cmds = {cmds}
        return sum(1 for c in self.calls if c in cmds)


class FakeHub(_Server):
    def __init__(self, path=None):
        super().__init__(path)
        self.replies = copy.deepcopy(HUB_DEFAULTS)
        self.errors = {}          # cmd -> error object
        self.flash_lock = False
        self.events_before = []   # events sent before the next reply
        self.info_age_ms = 0
        self.on_request = {}      # cmd -> fn(req), called before the reply (e.g. to push events)

    def push_events(self, events):
        with self.lock:
            self.events_before.extend(events)

    def answer(self, req):
        cmd = req.get("cmd")
        self.calls.append(cmd)
        self.requests.append(req)
        if cmd in self.on_request:
            self.on_request[cmd](req)
        out = [dict(v=1, **e) for e in self.events_before]
        self.events_before = []
        rid = req.get("id")
        if cmd in self.hang:
            return out
        if cmd == "panel.set_power" and not self.flash_lock and cmd not in self.errors:
            on = bool((req.get("params") or {}).get("on"))
            self.replies["panel.get_power"] = {"on": on, "raw": int(on)}
            self.replies["panel.set_power"] = {"on": not on, "raw": int(not on), "requested": on}
        if self.flash_lock and cmd in I2C_CMDS - {"fpga.read", "fpga.write", "ioc.read", "ioc.write"}:
            out.append({"v": 1, "id": rid, "ok": False, "error": {"code": "busy", "reason": "flash_lock", "message": "reserved"}})
        elif cmd in self.errors:
            out.append({"v": 1, "id": rid, "ok": False, "error": self.errors[cmd]})
        elif cmd in self.replies:
            data = copy.deepcopy(self.replies[cmd])
            if cmd == "display.get_info":
                data["age_ms"] = self.info_age_ms
            out.append({"v": 1, "id": rid, "ok": True, "data": data})
        else:
            out.append({"v": 1, "id": rid, "ok": False, "error": {"code": "unknown_command", "message": cmd}})
        return out

    def i2c_calls(self):
        return self.count(I2C_CMDS)


class FakeAls(_Server):
    """Answers like als-dimmer and applies the writes to its get_status."""

    def __init__(self, path=None):
        super().__init__(path)
        self.replies = copy.deepcopy(ALS_DEFAULTS)

    def answer(self, req):
        cmd = req.get("command")
        p = req.get("params") or {}
        self.calls.append(cmd)
        self.requests.append(req)
        if cmd in self.hang:
            return []
        st = self.replies["get_status"]
        if cmd == "set_brightness":
            st["brightness"] = p["brightness"]
            return [{"version": "1.0", "status": "success", "data": {"brightness": p["brightness"]}}]
        if cmd == "set_mode":
            st["mode"] = p["mode"]
            return [{"version": "1.0", "status": "success", "data": {}}]
        if cmd == "set_privacy_level":
            st["privacy"]["level"] = p["level"]
            return [{"version": "1.0", "status": "success", "data": {}}]
        if cmd in self.replies:
            return [{"version": "1.0", "status": "success", "message": "ok", "data": copy.deepcopy(self.replies[cmd])}]
        return [{"version": "1.0", "status": "error", "message": f"unknown command {cmd}", "error_code": "invalid_command"}]
