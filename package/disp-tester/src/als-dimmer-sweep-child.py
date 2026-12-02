#!/usr/bin/env python3
"""
als-dimmer-sweep-child.py

Child script for disp-tester. It assumes disp-tester has already been started
by qt-demo-launcher and uses the parent disp-tester socket to show a white
pattern plus progress overlay while sweeping als-dimmer brightness and reading
spotread luminance values.

The script intentionally does not start or stop qt-demo-launcher/disp-tester.
On normal completion it leaves disp-tester running with a completion overlay.
On SIGTERM/SIGINT it restores the original als-dimmer mode/brightness as
quickly as possible and exits, allowing disp-tester to finish shutting down.

--display=hub (display-hub-web docs/calibration-plan.md §2): the same sweep with no disp-tester
and no HDMI picture, for the web page's calibration unit. White comes from the deserializer's
pattern generator through display-hub (serdes.set_pattern, owner "calibration"), progress goes to
a JSON status file, the temperature comes from hub thermal.read, and every als-dimmer write is
made under the brightness hold (als-dimmer "hold", a 30 s lease renewed while the sweep runs).
The run stops with a plain reason when the white goes dark (the source stopped sending video:
the deserializer's white needs it, and stays dark after the source returns), the hold is lost,
LD / PC change, or the thermal limiter cuts in; it never installs such a run.
--restore-from-record undoes a run that could not clean up (unit stop, reboot).
"""

import argparse
import csv
import ctypes
import datetime
import fcntl
import hashlib
import json
import math
import os
import re
import signal
import socket
import subprocess
import sys
import time


DEFAULT_ALS_SOCKET = "/tmp/als-dimmer.sock"
DEFAULT_HUB_CTL = "/home/pi/display-hub/bin/display-hub-ctl"
DEFAULT_DISPTOOL = "/home/pi/micropanel/bin/disptool"
DEFAULT_HUB_SOCKET = "/run/display-hub/display-hub.sock"
DEFAULT_WHITE_POINT_FILE = "/home/pi/system-settings/white-point-calibration.json"
PATTERN_OWNER = "calibration"
HOLD_OWNER = "calibration"
HOLD_LEASE_S = 30
HOLD_RENEW_S = 10
PATTERN_EXTEND_S = 60
# The short sweep (calibration-plan.md §4): every 5 % down to 15, then every 1 % to 0, where the
# reference tables were furthest off and the Dolby team looks. 29 rows.
SHORT_STEPS = list(range(100, 14, -5)) + list(range(10, -1, -1))
# als-dimmer commands that change what the sweep measures: made with the hold's token.
ALS_WRITE_COMMANDS = {"set_mode", "set_brightness", "adjust_brightness", "set_absolute_brightness",
                      "set_ld_dynamic", "set_privacy_level", "set_privacy_mode"}


def unit_serial(hub_ctl, disptool):
    """The display IOC's short chip serial (XXXX-XXXX-XXXXX), for the table's '# unit=' line:
    display-hub board.get_identity (read once per hub run, then cached), else disptool chipid as
    the D65 calibration does. Empty when neither answers."""
    pat = re.compile(r"^[0-9A-Z]{4}-[0-9A-Z]{4}-[0-9A-Z]{5}$")
    if os.access(hub_ctl, os.X_OK):
        try:
            out = subprocess.run([hub_ctl, "--compact", "--timeout=5000", "board.get_identity"],
                                 capture_output=True, text=True, timeout=10).stdout
            short = ((json.loads(out).get("data") or {}).get("ioc") or {}).get("short") or ""
            if pat.match(short):
                return short
        except (OSError, subprocess.SubprocessError, ValueError, AttributeError):
            pass
    if os.access(disptool, os.X_OK):
        try:
            out = subprocess.run([disptool, "--autotestformat", "--command", "chipid", "--device=ioc"],
                                 capture_output=True, text=True, timeout=10).stdout
            m = re.search(r"^Short\s*:\s*([0-9A-Z]{4}-[0-9A-Z]{4}-[0-9A-Z]{5})", out, re.MULTILINE)
            if m:
                return m.group(1)
        except (OSError, subprocess.SubprocessError):
            pass
    return ""
DEFAULT_DISP_HOST = os.environ.get("DISP_TESTER_HOST", "127.0.0.1")
DEFAULT_DISP_PORT = int(os.environ.get("DISP_TESTER_PORT", "8082"))
DEFAULT_ALS_CONFIG = "/home/pi/als-dimmer/etc/als-dimmer/config.json"
DEFAULT_CALIBRATION_DIR = "/home/pi/als-dimmer/etc/als-dimmer/calibrations"
DEFAULT_CALIBRATION_FALLBACK = "dimmer_neutral.csv"
DEFAULT_RESTART_COMMAND = "systemctl restart als-dimmer"
DEFAULT_I2C_TEMP_BUS = "/dev/i2c-1"
DEFAULT_I2C_TEMP_ADDRESS = 0x66
DEFAULT_I2C_TEMP_REGISTER = 0x1002
CONFIG_CALIBRATION_MAP = {
    "config_fpga_opti4001_dimmer2048.json": "dimmer_neutral.csv",
    "config_opti4001_boepwm.json": "boe_pwm_2khz_reference.csv",
    "config_opti4001_ddcutil_rtk_hg560t34.json": "dimmer_15_6_rtk_hg560t34.csv",
}
DEFAULT_PROGRESS_TEXT = (
    "Brightness Calibration in Progress\\n"
    "Step: {step}/{total}\\n"
    "Brightness: {brightness_pct}%"
)
DEFAULT_COMPLETE_TEXT = (
    "Brightness Calibration Complete\\n"
    "Rows: {rows}/{total}\\n"
    "Output: {output}"
)
DEFAULT_CALIBRATION_SUCCESS_TEXT = (
    "Brightness Calibration Success\\n"
    "Calibration Applied\\n"
    "als-dimmer restarted"
)
DEFAULT_ABORT_TEXT = (
    "Brightness Calibration Aborted\\n"
    "Rows: {rows}/{total}\\n"
    "Reason: {reason}"
)
DEFAULT_SENSOR_NOT_FOUND_TEXT = (
    "i1 Display Pro Not Found\\n"
    "Connect USB colorimeter\\n"
    "Sweep not started"
)
DEFAULT_SENSOR_DISCONNECTED_TEXT = (
    "i1 Display Pro Disconnected\\n"
    "Reconnect USB colorimeter\\n"
    "Sweep aborted"
)
DEFAULT_PLACEMENT_TEXT = (
    "Place i1 Display Pro\\n"
    "At center of white screen\\n"
    "Current: {nits_text} nits"
)
DEFAULT_PLACEMENT_SUCCESS_TEXT = (
    "Colorimeter Placement OK\\n"
    "Initial: {nits:.1f} nits\\n"
    "Starting sweep"
)
DEFAULT_PLACEMENT_FAILED_TEXT = (
    "Colorimeter Placement Failed\\n"
    "Reading below {min_nits:.0f} nits\\n"
    "Sweep not started"
)
DEFAULT_COLORIMETER_MATCH = [
    "i1display",
    "i1 display",
    "i1display pro",
    "i1 display pro",
]
DEFAULT_COLORIMETER_USB_IDS = [
    "0765:5020",
]
CSV_HEADER = ["brightness_pct", "nits", "status", "backlight_temp_c", "retries"]

I2C_RDWR = 0x0707
I2C_M_RD = 0x0001

_YXY_RE = re.compile(r"Result is XYZ:.*Yxy:\s*([0-9.]+)")

_stop_requested = False
_stop_signal = None
_active_process = None


class ColorimeterDisconnectedError(RuntimeError):
    pass


class SweepAbort(RuntimeError):
    """A hub-mode stop with a plain reason for the page (the white went dark, the hold was lost,
    LD / PC changed, the thermal limiter cut in, the display bus was reserved)."""


class I2cMsg(ctypes.Structure):
    _fields_ = [
        ("addr", ctypes.c_uint16),
        ("flags", ctypes.c_uint16),
        ("len", ctypes.c_uint16),
        ("buf", ctypes.POINTER(ctypes.c_uint8)),
    ]


class I2cRdwrIoctlData(ctypes.Structure):
    _fields_ = [
        ("msgs", ctypes.POINTER(I2cMsg)),
        ("nmsgs", ctypes.c_uint32),
    ]


def _signal_handler(signum, _frame):
    global _stop_requested, _stop_signal
    _stop_requested = True
    _stop_signal = signum
    terminate_active_process()


def install_signal_handlers():
    signal.signal(signal.SIGINT, _signal_handler)
    signal.signal(signal.SIGTERM, _signal_handler)


def stop_requested():
    return _stop_requested


def signal_exit_code():
    if _stop_signal == signal.SIGINT:
        return 130
    if _stop_signal == signal.SIGTERM:
        return 143
    return 1


def terminate_active_process():
    proc = _active_process
    if proc and proc.poll() is None:
        try:
            proc.terminate()
        except OSError:
            pass


# Periodic work that must go on while the sweep waits (renew the hold, extend the pattern, write
# the status): run from every sleep and spotread wait. A hook never raises; it records a failure
# in _tick_failure, which the sweep checks before each reading (tick_failure_check()).
_tick_hooks = []
_tick_failure = None


def run_ticks():
    global _tick_failure
    for hook in list(_tick_hooks):
        try:
            hook()
        except Exception as e:  # noqa: BLE001 - a hook must not break a sleep
            if _tick_failure is None:
                _tick_failure = str(e)


def tick_failure_check():
    if _tick_failure:
        raise SweepAbort(_tick_failure)


def interruptible_sleep(seconds):
    end = time.monotonic() + max(0.0, seconds)
    while not stop_requested():
        run_ticks()
        remaining = end - time.monotonic()
        if remaining <= 0:
            return True
        time.sleep(min(0.1, remaining))
    return False


class JsonLineClient:
    def __init__(self, socket_path=None, host="127.0.0.1", port=9000, timeout=2.0):
        if socket_path:
            self._sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            self._sock.settimeout(timeout)
            self._sock.connect(socket_path)
        else:
            self._sock = socket.create_connection((host, port), timeout=timeout)
        self._sock.settimeout(timeout)
        self._buffer = b""

    def call(self, command, **params):
        if stop_requested():
            raise InterruptedError("stop requested")
        return self.call_always(command, **params)

    def call_always(self, command, **params):
        """call() also after a stop signal: for the restore on the way out (a SIGTERM must still
        put mode and brightness back)."""
        msg = {"command": command}
        if params:
            msg["params"] = params

        self._sock.sendall((json.dumps(msg) + "\n").encode("utf-8"))
        while b"\n" not in self._buffer:
            chunk = self._sock.recv(4096)
            if not chunk:
                raise RuntimeError("als-dimmer closed connection")
            self._buffer += chunk

        line, self._buffer = self._buffer.split(b"\n", 1)
        return json.loads(line.decode("utf-8"))

    def close(self):
        try:
            self._sock.close()
        except OSError:
            pass


class DispTesterClient:
    def __init__(self, host, port, timeout=1.0, gap=0.15):
        self.host = host
        self.port = port
        self.timeout = timeout
        self.gap = gap
        self._last_call = 0.0

    def _wait_gap(self):
        elapsed = time.monotonic() - self._last_call
        if elapsed < self.gap:
            interruptible_sleep(self.gap - elapsed)

    def command(self, command, required=False):
        if stop_requested():
            raise InterruptedError("stop requested")

        self._wait_gap()
        response = ""
        try:
            with socket.create_connection((self.host, self.port), timeout=self.timeout) as sock:
                sock.settimeout(self.timeout)
                sock.sendall((command + "\n").encode("utf-8"))
                response = self._recv_line(sock)
        except OSError as e:
            if required:
                raise RuntimeError(f"disp-tester command failed: {command}: {e}")
            print(f"warning: disp-tester command failed: {command}: {e}", file=sys.stderr)
        finally:
            self._last_call = time.monotonic()

        if required and not response.startswith("OK"):
            raise RuntimeError(f"disp-tester rejected {command!r}: {response!r}")
        return response

    def best_effort(self, command):
        try:
            self.command(command, required=False)
        except InterruptedError:
            raise
        except Exception as e:
            print(f"warning: disp-tester command failed: {e}", file=sys.stderr)

    def set_overlay_text(self, message):
        if message is None:
            return
        safe_message = str(message).replace("\n", "\\n")
        self.best_effort(f"set-metadata-text {safe_message}")

    def _recv_line(self, sock):
        data = b""
        while b"\n" not in data:
            chunk = sock.recv(1024)
            if not chunk:
                break
            data += chunk
        return data.decode("utf-8", errors="replace").strip()


class CsvRecorder:
    def __init__(self, path, args, output_type, total_steps):
        self.path = path
        self.args = args
        self.output_type = output_type
        self.total_steps = total_steps
        self.file = None
        self.writer = None
        self.rows = 0

    def __enter__(self):
        directory = os.path.dirname(os.path.abspath(self.path))
        if directory:
            os.makedirs(directory, exist_ok=True)
        self.file = open(self.path, "w", newline="")
        self.writer = csv.writer(self.file)
        self._write_header()
        self.flush()
        return self

    def __exit__(self, _exc_type, _exc, _tb):
        self.close()

    def _write_header(self):
        self.file.write("# als-dimmer brightness-to-nits sweep\n")
        self.file.write("# script=als-dimmer-sweep-child.py\n")
        if self.args.label:
            self.file.write(f"# label={self.args.label}\n")
        # Measured on this unit: als-dimmer reports it as calibration_source "measured", the only
        # source whose nits a host (the Android HAL) may trust for this display.
        self.file.write("# provenance=measured\n")
        unit = self.args.unit if self.args.unit != "auto" else unit_serial(self.args.hub_ctl, self.args.disptool)
        if unit:
            self.file.write(f"# unit={unit}\n")
        self.file.write(f"# output_type={self.output_type}\n")
        self.file.write(f"# timestamp={datetime.datetime.now().astimezone().isoformat()}\n")
        if getattr(self.args, "steps_list", None):
            self.file.write(
                f"# points={self.args.points or 'list'} steps={','.join(str(x) for x in self.args.steps_list)} "
                f"settle_seconds={self.args.settle_seconds} max_retries={self.args.max_retries}\n"
            )
        else:
            self.file.write(
                f"# start={self.args.start} end={self.args.end} step={self.args.step} "
                f"settle_seconds={self.args.settle_seconds} max_retries={self.args.max_retries}\n"
            )
        for key, value in getattr(self.args, "extra_header", []):
            self.file.write(f"# {key}={one_line(str(value), 300)}\n")
        self.file.write(f"# planned_steps={self.total_steps}\n")
        if self.args.temp_cmd:
            self.file.write(f"# temp_source_cmd={one_line(self.args.temp_cmd, 200)}\n")
        elif self.args.temp_source_description:
            self.file.write(
                f"# temp_source={one_line(self.args.temp_source_description, 200)}\n"
            )
        self.writer.writerow(CSV_HEADER)

    def write_row(self, pct, nits, status, temp, retries):
        nits_str = f"{nits:.4f}" if nits is not None else ""
        temp_str = f"{temp:.2f}" if temp is not None else ""
        self.writer.writerow([pct, nits_str, status, temp_str, retries])
        self.rows += 1
        self.flush()

    def write_comment(self, key, value):
        if self.file:
            self.file.write(f"# {key}={one_line(str(value), 200)}\n")
            self.flush()

    def flush(self):
        if self.file:
            self.file.flush()

    def close(self):
        if self.file:
            self.flush()
            self.file.close()
            self.file = None


def one_line(text, max_len):
    collapsed = " ".join(str(text).split())
    if len(collapsed) > max_len:
        return collapsed[:max_len - 3] + "..."
    return collapsed


def default_output_path():
    ts = datetime.datetime.now().strftime("%Y%m%d_%H%M%S")
    return f"/tmp/als-dimmer-sweep-{ts}.csv"


def validate_output_path(path):
    try:
        directory = os.path.dirname(os.path.abspath(path))
        if directory:
            os.makedirs(directory, exist_ok=True)
        with open(path, "a"):
            pass
        return True
    except OSError as e:
        print(f"error: cannot write output CSV {path}: {e}", file=sys.stderr)
        return False


def read_text_file(path):
    try:
        with open(path, "r", encoding="utf-8", errors="replace") as f:
            return f.read().strip()
    except OSError:
        return ""


def normalize_usb_id(value):
    return value.lower().replace(":", "").replace("-", "").strip()


def usb_device_records(sysfs_root="/sys/bus/usb/devices"):
    try:
        entries = sorted(os.listdir(sysfs_root))
    except OSError:
        return []

    records = []
    for entry in entries:
        path = os.path.join(sysfs_root, entry)
        vendor = read_text_file(os.path.join(path, "idVendor"))
        product_id = read_text_file(os.path.join(path, "idProduct"))
        manufacturer = read_text_file(os.path.join(path, "manufacturer"))
        product = read_text_file(os.path.join(path, "product"))
        if not vendor and not product_id and not manufacturer and not product:
            continue
        records.append({
            "path": path,
            "usb_id": f"{vendor}:{product_id}".lower() if vendor and product_id else "",
            "text": f"{manufacturer} {product}".lower(),
        })
    return records


def find_colorimeter(match_terms, usb_ids, sysfs_root="/sys/bus/usb/devices"):
    wanted_ids = {normalize_usb_id(item) for item in usb_ids if item}
    wanted_terms = [term.lower() for term in match_terms if term]

    for record in usb_device_records(sysfs_root):
        if wanted_ids and normalize_usb_id(record["usb_id"]) in wanted_ids:
            return record
        if any(term in record["text"] for term in wanted_terms):
            return record
    return None


def find_configured_colorimeter(args):
    return find_colorimeter(args.colorimeter_match, args.colorimeter_usb_id,
                            args.usb_sysfs_root)


def show_status_message(display, args, message):
    display.best_effort("set-metadata-status enable")
    display.best_effort(f"set-metadata-fontsize {args.progress_fontsize}")
    display.set_overlay_text(message)


def check_colorimeter_or_report(display, args):
    if not args.require_colorimeter:
        return True

    device = find_configured_colorimeter(args)
    if device:
        print(f"colorimeter found: {device['usb_id']} {device['text']}", file=sys.stderr)
        return True

    print("error: i1 Display Pro USB colorimeter not found", file=sys.stderr)
    show_status_message(display, args, args.sensor_not_found_text)
    return False


def check_colorimeter_still_connected(display, args):
    if not args.require_colorimeter or not args.check_colorimeter_during_sweep:
        return True

    if find_configured_colorimeter(args):
        return True

    print("error: i1 Display Pro USB colorimeter disconnected", file=sys.stderr)
    show_status_message(display, args, args.sensor_disconnected_text)
    return False


def require_colorimeter_still_connected(display, args):
    if not check_colorimeter_still_connected(display, args):
        raise ColorimeterDisconnectedError(
            "i1 Display Pro USB colorimeter disconnected"
        )


def build_step_list(start, end, step):
    if start == end:
        return [start]
    if start > end:
        steps = list(range(start, end - 1, -abs(step)))
        if steps[-1] != end:
            steps.append(end)
    else:
        steps = list(range(start, end + 1, abs(step)))
        if steps[-1] != end:
            steps.append(end)
    return steps


def parse_y_from_spotread(text):
    match = _YXY_RE.search(text)
    return float(match.group(1)) if match else None


def run_process_capture(argv, timeout, shell=False):
    global _active_process

    if stop_requested():
        raise InterruptedError("stop requested")

    proc = subprocess.Popen(
        argv,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        shell=shell,
        text=True,
        errors="replace",
    )
    _active_process = proc
    start = time.monotonic()

    try:
        while proc.poll() is None:
            if stop_requested():
                terminate_active_process()
                raise InterruptedError("stop requested")
            if time.monotonic() - start > timeout:
                proc.kill()
                out, _ = proc.communicate(timeout=1)
                raise subprocess.TimeoutExpired(argv, timeout, output=out)
            run_ticks()
            time.sleep(0.1)
        out, _ = proc.communicate(timeout=1)
        if proc.returncode != 0:
            raise subprocess.CalledProcessError(proc.returncode, argv, output=out)
        return out
    finally:
        if _active_process is proc:
            _active_process = None


def run_admin_command(argv, timeout, use_sudo=True, shell=False):
    if use_sudo and hasattr(os, "geteuid") and os.geteuid() != 0:
        if shell:
            argv = ["sudo", "-n", "sh", "-c", argv]
            shell = False
        else:
            argv = ["sudo", "-n"] + argv
    return run_process_capture(argv, timeout, shell=shell)


def measure_nits(max_retries, retry_sleep_s, spotread_timeout, before_attempt=None):
    retries = 0
    for attempt in range(max_retries + 1):
        if before_attempt:
            before_attempt()

        try:
            out = run_process_capture(["spotread", "-x", "-O"], spotread_timeout)
        except InterruptedError:
            raise
        except (subprocess.CalledProcessError, subprocess.TimeoutExpired,
                FileNotFoundError) as e:
            out = getattr(e, "output", None) or str(e)

        nits = parse_y_from_spotread(out)
        if nits is not None:
            return nits, retries

        retries += 1
        if attempt < max_retries and not stop_requested():
            print(f"    retry {retries}/{max_retries} (spotread parse failed)",
                  file=sys.stderr)
            interruptible_sleep(retry_sleep_s)
    return None, retries


def read_temp(temp_cmd):
    if not temp_cmd or stop_requested():
        return None
    try:
        out = run_process_capture(temp_cmd, timeout=5, shell=True).strip()
    except (InterruptedError, subprocess.CalledProcessError,
            subprocess.TimeoutExpired, FileNotFoundError):
        return None
    match = re.search(r"-?\d+(\.\d+)?", out)
    return float(match.group(0)) if match else None


def parse_int_auto(value):
    try:
        return int(str(value), 0)
    except ValueError as e:
        raise argparse.ArgumentTypeError(str(e))


def i2c_read_register(bus_path, address, register, length):
    write_buf = (ctypes.c_uint8 * 2)(
        (register >> 8) & 0xFF,
        register & 0xFF,
    )
    read_buf = (ctypes.c_uint8 * length)()
    messages = (I2cMsg * 2)(
        I2cMsg(
            ctypes.c_uint16(address),
            ctypes.c_uint16(0),
            ctypes.c_uint16(len(write_buf)),
            ctypes.cast(write_buf, ctypes.POINTER(ctypes.c_uint8)),
        ),
        I2cMsg(
            ctypes.c_uint16(address),
            ctypes.c_uint16(I2C_M_RD),
            ctypes.c_uint16(length),
            ctypes.cast(read_buf, ctypes.POINTER(ctypes.c_uint8)),
        ),
    )
    ioctl_data = I2cRdwrIoctlData(
        ctypes.cast(messages, ctypes.POINTER(I2cMsg)),
        ctypes.c_uint32(len(messages)),
    )

    with open(bus_path, "rb+", buffering=0) as bus:
        fcntl.ioctl(bus.fileno(), I2C_RDWR, ioctl_data)

    return bytes(read_buf)


def read_i2c_backlight_temp(args):
    if stop_requested():
        return None
    raw = i2c_read_register(
        args.i2c_temp_bus,
        args.i2c_temp_address,
        args.i2c_temp_register,
        2,
    )
    value = int.from_bytes(raw, byteorder="big", signed=True)
    temp = value / 10.0
    if not math.isfinite(temp):
        raise ValueError("temperature is not finite")
    return temp


def setup_temperature_sampler(args):
    args.temp_source_description = ""
    if args.temp_cmd is not None:
        return lambda: read_temp(args.temp_cmd)
    if not args.i2c_temp:
        return lambda: None

    source = (
        f"i2c:{args.i2c_temp_bus}@0x{args.i2c_temp_address:02X}"
        f"/0x{args.i2c_temp_register:04X}"
    )
    try:
        temp = read_i2c_backlight_temp(args)
    except (OSError, ValueError) as e:
        print(f"warning: backlight temperature sensor unavailable ({source}): {e}",
              file=sys.stderr)
        return lambda: None

    args.temp_source_description = source
    print(f"backlight temperature sensor found: {source} ({temp:.1f}C)",
          file=sys.stderr)

    warned = False

    def sample():
        nonlocal warned
        try:
            return read_i2c_backlight_temp(args)
        except (OSError, ValueError) as e:
            if not warned:
                print(f"warning: backlight temperature read failed: {e}",
                      file=sys.stderr)
                warned = True
            return None

    return sample


def response_ok(response):
    return isinstance(response, dict) and response.get("status") == "success"


def connect_als(args, cls=None):
    socket_path = args.als_socket
    if socket_path is None and os.path.exists(DEFAULT_ALS_SOCKET):
        socket_path = DEFAULT_ALS_SOCKET

    target = f"socket={socket_path}" if socket_path else f"tcp={args.als_host}:{args.als_port}"
    print(f"connecting to als-dimmer ({target})...", file=sys.stderr)
    return (cls or JsonLineClient)(socket_path, args.als_host, args.als_port, args.als_timeout)


def restore_als(client, original_mode, original_brightness, no_restore):
    """True when mode and brightness were put back (or nothing was to be done)."""
    if no_restore or client is None:
        return True
    if original_mode is None:
        return True
    try:
        if original_mode == "manual":
            client.call_always("set_brightness", brightness=original_brightness)
        else:
            client.call_always("set_mode", mode="auto")
    except Exception as e:
        print(f"warning: failed to restore als-dimmer state: {e}", file=sys.stderr)
        return False
    return True


def resolve_calibration_target(args):
    # The table als-dimmer actually loads (get_calibration_info table_path, als-dimmer with
    # measured/ support): its name is the one a measured table must carry. The config-name map
    # below is the fallback for an older als-dimmer (its default, dimmer_neutral.csv, is not the
    # table every config loads: the 12.3" NQ1's is dimmer_12_3_nq1v1.csv).
    if not args.calibration_target and getattr(args, "als_table_path", ""):
        return args.als_table_path, "als-dimmer get_calibration_info"
    if args.calibration_target:
        if os.path.isabs(args.calibration_target):
            return args.calibration_target, "explicit"
        return os.path.join(args.calibration_dir, args.calibration_target), "explicit"

    if os.path.exists(args.calibration_config) or os.path.islink(args.calibration_config):
        resolved = os.path.realpath(args.calibration_config)
        config_name = os.path.basename(resolved)
    else:
        resolved = args.calibration_config
        config_name = os.path.basename(args.calibration_config)

    filename = CONFIG_CALIBRATION_MAP.get(config_name, args.calibration_fallback)
    return os.path.join(args.calibration_dir, filename), resolved


def measured_target(target):
    """Where a measured table goes: calibrations/measured/<name> (calibration-plan.md §7.2, C6).
    als-dimmer loads it instead of the reference table <name>; the reference stays untouched, a
    factory reset keeps measured/, and deleting the file reverts to the reference."""
    d, name = os.path.split(os.path.abspath(target))
    if os.path.basename(d) == "measured":
        return os.path.join(d, name)
    return os.path.join(d, "measured", name)


def install_calibration(args):
    target, source_config = resolve_calibration_target(args)
    target = measured_target(target)
    target_dir = os.path.dirname(os.path.abspath(target))
    use_sudo = not args.no_calibration_sudo

    print(f"installing calibration: {args.output} -> {target}", file=sys.stderr)
    print(f"selected from config: {source_config}", file=sys.stderr)

    try:
        run_admin_command(["mkdir", "-p", target_dir], timeout=5, use_sudo=use_sudo)
        run_admin_command(["cp", "-f", args.output, target], timeout=10, use_sudo=use_sudo)
        if args.restart_command:
            print(f"restarting als-dimmer: {args.restart_command}", file=sys.stderr)
            run_admin_command(args.restart_command, timeout=15, use_sudo=use_sudo, shell=True)
    except InterruptedError:
        raise
    except (subprocess.CalledProcessError, subprocess.TimeoutExpired,
            FileNotFoundError, OSError) as e:
        detail = getattr(e, "output", None) or str(e)
        return False, target, one_line(detail, 160)

    return True, target, "installed"


def validate_sweep_csv(path, expected_steps, args):
    try:
        if not os.path.exists(path):
            return False, "output CSV missing"
        if os.path.getsize(path) == 0:
            return False, "output CSV empty"

        with open(path, "r", newline="", encoding="utf-8", errors="replace") as f:
            data_lines = (
                line for line in f
                if line.strip() and not line.lstrip().startswith("#")
            )
            reader = csv.reader(data_lines)
            header = next(reader, None)
            rows = list(reader)
    except OSError as e:
        return False, f"cannot read output CSV: {one_line(str(e), 120)}"
    except csv.Error as e:
        return False, f"cannot parse output CSV: {one_line(str(e), 120)}"

    if header != CSV_HEADER:
        return False, "unexpected CSV header"
    if len(rows) != len(expected_steps):
        return False, f"expected {len(expected_steps)} rows, found {len(rows)}"

    expected = [int(step) for step in expected_steps]
    observed = []
    nits_by_pct = {}
    nits_values = []

    for row_index, row in enumerate(rows, start=1):
        if len(row) != len(CSV_HEADER):
            return False, f"row {row_index} has {len(row)} columns"

        try:
            brightness_pct = int(row[0])
        except ValueError:
            return False, f"row {row_index} has invalid brightness"

        status = row[2].strip()
        if status != "OK":
            return False, f"row {row_index} status is {status or 'empty'}"

        try:
            nits = float(row[1])
        except ValueError:
            return False, f"row {row_index} has invalid nits"

        if not math.isfinite(nits) or nits < 0:
            return False, f"row {row_index} has invalid nits"

        if row[3].strip():
            try:
                temp = float(row[3])
            except ValueError:
                return False, f"row {row_index} has invalid temperature"
            if not math.isfinite(temp):
                return False, f"row {row_index} has invalid temperature"

        try:
            retries = int(row[4])
        except ValueError:
            return False, f"row {row_index} has invalid retries"
        if retries < 0:
            return False, f"row {row_index} has invalid retries"

        observed.append(brightness_pct)
        nits_by_pct[brightness_pct] = nits
        nits_values.append(nits)

    if observed != expected:
        return False, "brightness steps do not match the requested sweep"
    if len(set(observed)) != len(observed):
        return False, "duplicate brightness steps found"

    if args.placement_check and 100 in nits_by_pct:
        fullscale_nits = nits_by_pct[100]
        if fullscale_nits < args.placement_min_nits:
            return False, (
                f"100% row is {fullscale_nits:.1f} nits, "
                f"below {args.placement_min_nits:.0f}"
            )

    if len(nits_values) > 1 and max(nits_values) <= min(nits_values):
        return False, "nits did not change across sweep"

    # More brightness never gives less light: a row below one at a lower % (beyond the probe's
    # noise, 2 % or 0.5 cd/m2) is a bad reading, not the panel.
    ordered = sorted(nits_by_pct.items())
    for (p_lo, n_lo), (p_hi, n_hi) in zip(ordered, ordered[1:]):
        if n_hi < n_lo - max(0.5, n_lo * 0.02):
            return False, f"not monotonic: {n_hi:.1f} nits at {p_hi} % after {n_lo:.1f} at {p_lo} %"

    return True, "ok"


def format_placement_message(template, args, nits=None, attempt=1,
                             elapsed_seconds=0.0):
    nits_text = f"{nits:.1f}" if nits is not None else "NA"
    return template.format(
        nits=nits if nits is not None else 0.0,
        nits_text=nits_text,
        min_nits=args.placement_min_nits,
        brightness_pct=args.placement_brightness,
        attempt=attempt,
        elapsed_seconds=elapsed_seconds,
    )


def wait_for_colorimeter_placement(client, display, args):
    if not args.placement_check:
        return True

    show_status_message(display, args,
                        format_placement_message(args.placement_text, args))

    response = client.call("set_brightness", brightness=int(args.placement_brightness))
    if not response_ok(response):
        raise RuntimeError(f"placement set_brightness failed: {response}")

    if not interruptible_sleep(args.placement_settle_seconds):
        raise InterruptedError("stop requested")

    start = time.monotonic()
    attempt = 1
    while not stop_requested():
        require_colorimeter_still_connected(display, args)
        reading_guard()

        elapsed = time.monotonic() - start
        nits, _retries = measure_nits(0, args.retry_sleep, args.spotread_timeout)
        if nits is not None and nits >= args.placement_min_nits:
            if args.placement_success_text:
                display.set_overlay_text(
                    format_placement_message(args.placement_success_text, args,
                                             nits, attempt, elapsed)
                )
            print(f"placement check OK: {nits:.2f} nits", file=sys.stderr)
            return True

        if args.placement_text:
            display.set_overlay_text(
                format_placement_message(args.placement_text, args,
                                         nits, attempt, elapsed)
            )

        if args.placement_timeout_seconds > 0 and elapsed >= args.placement_timeout_seconds:
            if args.placement_failed_text:
                display.set_overlay_text(
                    format_placement_message(args.placement_failed_text, args,
                                             nits, attempt, elapsed)
                )
            print("error: colorimeter placement check timed out", file=sys.stderr)
            return False

        attempt += 1
        if not interruptible_sleep(args.placement_retry_seconds):
            raise InterruptedError("stop requested")

    raise InterruptedError("stop requested")


# Hub mode sets this to its per-reading checks (the hold, the white, the source).
_reading_guard = None


def reading_guard():
    if _reading_guard:
        _reading_guard()


def setup_display(display, args):
    if args.pattern:
        display.command(f"pattern {args.pattern}", required=True)
    if args.progress_text:
        display.best_effort("set-metadata-status enable")
        display.best_effort(f"set-metadata-fontsize {args.progress_fontsize}")
        display.set_overlay_text(args.initial_text)


def update_progress(display, args, step, total, brightness_pct):
    if not args.progress_text:
        return
    try:
        message = args.progress_text.format(
            step=step,
            total=total,
            brightness_pct=brightness_pct,
        )
    except (KeyError, IndexError) as e:
        print(f"warning: invalid progress text template: {e}", file=sys.stderr)
        return
    display.set_overlay_text(message)


def validate_args(args):
    if not (0 <= args.start <= 100 and 0 <= args.end <= 100):
        print("error: --start and --end must be in [0, 100]", file=sys.stderr)
        return False
    if args.step <= 0:
        print("error: --step must be > 0", file=sys.stderr)
        return False
    if not (0 <= args.placement_brightness <= 100):
        print("error: --placement-brightness must be in [0, 100]", file=sys.stderr)
        return False
    if args.placement_min_nits <= 0:
        print("error: --placement-min-nits must be > 0", file=sys.stderr)
        return False
    if args.placement_settle_seconds < 0:
        print("error: --placement-settle-seconds must be >= 0", file=sys.stderr)
        return False
    if args.placement_retry_seconds <= 0:
        print("error: --placement-retry-seconds must be > 0", file=sys.stderr)
        return False
    if args.placement_timeout_seconds < 0:
        print("error: --placement-timeout-seconds must be >= 0", file=sys.stderr)
        return False
    if args.max_retries < 0:
        print("error: --max-retries must be >= 0", file=sys.stderr)
        return False
    if args.zero_nits_max_retries < 0:
        print("error: --zero-nits-max-retries must be >= 0", file=sys.stderr)
        return False
    if not (0 <= args.i2c_temp_address <= 0x7F):
        print("error: --i2c-temp-address must be a 7-bit I2C address",
              file=sys.stderr)
        return False
    if not (0 <= args.i2c_temp_register <= 0xFFFF):
        print("error: --i2c-temp-register must be in [0, 0xFFFF]",
              file=sys.stderr)
        return False
    if not (8 <= args.progress_fontsize <= 48):
        print("error: --progress-fontsize must be in [8, 48]", file=sys.stderr)
        return False
    if args.progress_text:
        try:
            args.progress_text.format(step=1, total=1, brightness_pct=100)
        except (KeyError, IndexError) as e:
            print(f"error: invalid --progress-text placeholder: {e}", file=sys.stderr)
            return False

    test_values = {
        "rows": 1,
        "total": 1,
        "output": args.output,
        "reason": "test",
        "calibration_target": "/tmp/test.csv",
        "calibration_status": "test",
        "nits": 300.0,
        "nits_text": "300.0",
        "min_nits": args.placement_min_nits,
        "brightness_pct": args.placement_brightness,
        "attempt": 1,
        "elapsed_seconds": 0.0,
    }
    for name in ("complete_text", "calibration_success_text",
                 "abort_text", "sensor_not_found_text",
                 "sensor_disconnected_text",
                 "placement_text", "placement_success_text",
                 "placement_failed_text"):
        template = getattr(args, name)
        if template:
            try:
                template.format(**test_values)
            except (KeyError, IndexError) as e:
                print(f"error: invalid --{name.replace('_', '-')} placeholder: {e}",
                      file=sys.stderr)
                return False

    return True


# ---- --display=hub: the headless sweep (display-hub-web calibration-plan.md §2) -------------

class HubClient:
    """display-hub's line-JSON socket (display-hub protocol.md §2). Reconnects once on a broken
    connection (a hub restart); events (only sent after a subscribe) are skipped."""

    def __init__(self, path, timeout=6.0):
        self.path = path
        self.timeout = timeout
        self._sock = None
        self._buf = b""
        self._id = 0

    def _connect(self):
        sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        sock.settimeout(self.timeout)
        sock.connect(self.path)
        self._sock = sock
        self._buf = b""

    def close(self):
        if self._sock:
            try:
                self._sock.close()
            except OSError:
                pass
        self._sock = None

    def call(self, cmd, params=None):
        last = None
        for _attempt in range(2):
            try:
                if not self._sock:
                    self._connect()
                self._id += 1
                req = {"v": 1, "id": self._id, "cmd": cmd}
                if params:
                    req["params"] = params
                self._sock.sendall((json.dumps(req) + "\n").encode("utf-8"))
                while True:
                    while b"\n" not in self._buf:
                        chunk = self._sock.recv(65536)
                        if not chunk:
                            raise OSError("display-hub closed the connection")
                        self._buf += chunk
                    line, self._buf = self._buf.split(b"\n", 1)
                    reply = json.loads(line.decode("utf-8"))
                    if reply.get("id") == self._id:
                        return reply
            except (OSError, ValueError) as e:
                last = e
                self.close()
        raise RuntimeError(f"display-hub not reachable: {last}")


def hub_data(reply, what):
    """The reply's data, or a plain SweepAbort (the display bus reserved, or the hub's error)."""
    if reply.get("ok"):
        return reply.get("data") or {}
    err = reply.get("error") or {}
    if err.get("code") == "busy" and err.get("reason") == "flash_lock":
        raise SweepAbort("a display firmware update or the display re-init started: the display bus is reserved")
    raise SweepAbort(f"{what}: {err.get('message') or err.get('code') or 'display-hub refused'}")


class StatusFile:
    """The run's state for the gateway (GET /api/v1/calibration): one JSON object, written
    atomically (temporary file and rename), at most twice a second unless forced."""

    def __init__(self, path):
        self.path = path
        self.data = {"phase": "starting", "started_at": time.time(), "readings": [],
                     "message": "", "result": None, "reason": None}
        self._written = 0.0

    def update(self, force=False, **fields):
        self.data.update(fields)
        self.write(force)

    def write(self, force=False):
        if not self.path:
            return
        now = time.monotonic()
        if not force and now - self._written < 0.5:
            return
        self._written = now
        self.data["updated_at"] = time.time()
        self.data["elapsed_s"] = round(time.time() - self.data["started_at"], 1)
        tmp = self.path + ".tmp"
        try:
            os.makedirs(os.path.dirname(os.path.abspath(self.path)), exist_ok=True)
            with open(tmp, "w") as f:
                json.dump(self.data, f)
            os.replace(tmp, self.path)
        except OSError as e:
            print(f"warning: status file not written: {e}", file=sys.stderr)


class HubDisplay:
    """The disp-tester interface the sweep uses (command / best_effort / set_overlay_text),
    backed by display-hub's deserializer pattern and the status file."""

    def __init__(self, hub, status):
        self.hub = hub
        self.status = status
        self.on = False
        self._extended = 0.0
        self._checked = 0.0

    def command(self, command, required=False):
        if command.startswith("pattern "):
            self.start_white()
        return "OK"

    def best_effort(self, _command):
        pass

    def set_overlay_text(self, message):
        if message is not None:
            self.status.update(message=str(message).replace("\\n", "\n"))

    def start_white(self):
        if self.on:
            return
        hub_data(self.hub.call("serdes.set_pattern", {"generator": "des", "pattern": "white",
                                                      "owner": PATTERN_OWNER}),
                 "the white could not be turned on")
        self.on = True
        self._extended = time.monotonic()
        print("white on (deserializer pattern generator)", file=sys.stderr)

    def check_white(self):
        """Before every reading: the white is still on, and the source still sends video.
        src_video false once ends the run: the white stays dark after the source returns."""
        d = hub_data(self.hub.call("serdes.get_pattern"), "the pattern state could not be read")
        self._checked = time.monotonic()
        if d.get("src_video") is False:
            raise SweepAbort("the video source stopped sending: the white went dark "
                             "(keep the PC awake: no screensaver or display sleep)")
        if not d.get("on") or d.get("owner") != PATTERN_OWNER:
            raise SweepAbort(f"the white ended ({d.get('last_end') or 'turned off'})")

    def tick(self):
        if not self.on:
            return
        now = time.monotonic()
        if now - self._extended >= PATTERN_EXTEND_S:
            r = self.hub.call("serdes.set_pattern", {"generator": "des", "extend": True, "owner": PATTERN_OWNER})
            self._extended = now
            if not r.get("ok"):
                err = r.get("error") or {}
                raise RuntimeError(f"the white ended ({err.get('reason') or err.get('code')})")
        if now - self._checked >= 5:
            self.check_white()   # also between readings: a drop during a settle or a spotread

    def stop_white(self):
        if not self.on:
            return
        self.on = False
        for _attempt in range(3):
            try:
                r = self.hub.call("serdes.set_pattern", {"generator": "des", "pattern": "off", "owner": PATTERN_OWNER})
            except RuntimeError as e:
                print(f"warning: white off: {e}", file=sys.stderr)
                return
            if r.get("ok") or (r.get("error") or {}).get("reason") != "rate_limited":
                break
            time.sleep(1.1)
        print("white off", file=sys.stderr)


class HeldAlsClient(JsonLineClient):
    """als-dimmer under the brightness hold: every write carries the hold's token; HOLD_LOST /
    HELD on a write ends the run (another writer could have changed what is measured)."""

    token = None
    _renewed = 0.0

    def take_hold(self):
        r = JsonLineClient.call(self, "hold", owner=HOLD_OWNER, lease_s=HOLD_LEASE_S)
        if not response_ok(r):
            data = r.get("data") or {}
            if data.get("error_code") == "HELD":
                raise SweepAbort(f"brightness is held by {data.get('owner')}: another calibration is running")
            raise SweepAbort(f"the brightness hold could not be taken: {r.get('message')}")
        self.token = r["data"]["token"]
        self._renewed = time.monotonic()

    def _with_token(self, command, params):
        if self.token and command in ALS_WRITE_COMMANDS:
            params = dict(params, hold_token=self.token)
        return params

    def _check(self, r):
        code = (r.get("data") or {}).get("error_code") if isinstance(r, dict) else None
        if code in ("HOLD_LOST", "HELD"):
            self.token = None   # the restore then writes without it
            raise SweepAbort("the brightness hold was lost (als-dimmer restarted?): another writer could have "
                             "changed the brightness")
        return r

    def call(self, command, **params):
        return self._check(JsonLineClient.call(self, command, **self._with_token(command, params)))

    def call_always(self, command, **params):
        return self._check(JsonLineClient.call_always(self, command, **self._with_token(command, params)))

    def tick(self):
        if self.token and time.monotonic() - self._renewed >= HOLD_RENEW_S:
            r = JsonLineClient.call_always(self, "hold", owner=HOLD_OWNER, lease_s=HOLD_LEASE_S, token=self.token)
            self._renewed = time.monotonic()
            if not response_ok(r):
                self.token = None
                raise RuntimeError("the brightness hold was lost (als-dimmer restarted?)")

    def release(self):
        if self.token:
            try:
                JsonLineClient.call_always(self, "release", token=self.token)
            except Exception as e:  # noqa: BLE001
                print(f"warning: hold release: {e}", file=sys.stderr)
            self.token = None


def hub_temperature_sampler(args, hub):
    """thermal.read through the hub (one transaction). Absent on a type without the display IOC
    (the 12.3" NQ1: device_not_configured): no temperature, an empty column."""
    try:
        r = hub.call("thermal.read")
    except RuntimeError:
        r = {}
    d = r.get("data") or {}
    if not r.get("ok") or not d.get("valid"):
        args.temp_source_description = ""
        print("backlight temperature: not available through display-hub", file=sys.stderr)
        return lambda: None
    args.temp_source_description = "display-hub thermal.read"

    def sample():
        try:
            rr = hub.call("thermal.read")
        except RuntimeError:
            return None
        dd = rr.get("data") or {}
        return float(dd["bl_temp_c"]) if rr.get("ok") and dd.get("valid") else None

    return sample


def ld_snapshot(hub):
    """LD / PC / alpha as the hub's record has them (no I2C on the legacy FPGA; at most two reads
    per 10 s on a Spartan-7)."""
    d = hub_data(hub.call("ld_controls.get"), "LD / PC could not be read")
    controls = {k: (v or {}).get("value") for k, v in (d.get("controls") or {}).items()}
    return d.get("fpga"), controls


def white_point_line(path):
    try:
        st = os.stat(path)
        with open(path, "rb") as f:
            digest = hashlib.sha1(f.read()).hexdigest()[:12]
        when = datetime.datetime.fromtimestamp(st.st_mtime).astimezone().isoformat(timespec="minutes")
        return f"{os.path.basename(path)} {when} sha1={digest}"
    except OSError:
        return "none"


def collapsed(prev, pct, nits):
    """A reading that collapsed against the last good one (calibration-plan.md §8): below a quarter
    of what the last row predicts at this level, or under 1 cd/m2 above 5 %. A short source drop
    between two pattern checks leaves the white dark with src_video true at both: only the
    measured value shows it."""
    if nits is None or pct <= 0:
        return False
    if pct > 5 and nits < 1.0:
        return True
    if not prev:
        return False
    prev_pct, prev_nits = prev
    if prev_pct <= 0 or prev_nits <= 0:
        return False
    expected = prev_nits * pct / prev_pct
    return nits < expected / 4.0


def predicted_nits(good, pct):
    """What the rows measured so far predict at pct: the line through the last two good rows,
    or the last row scaled through zero when there is only one. None without a row."""
    if not good:
        return None
    if len(good) == 1:
        p1, n1 = good[-1]
        return n1 * pct / p1 if p1 > 0 else None
    (p2, n2), (p1, n1) = good[-2], good[-1]
    if p1 == p2:
        return n1
    return n1 + (n1 - n2) * (pct - p1) / (p1 - p2)


def implausible(good, pct, nits, tolerance_pct):
    """A reading further than tolerance_pct from what its neighbours predict (calibration-plan.md
    §8; the curves on both rigs are straight within about 1 %): a blip inside one reading, with
    the source back at both pattern checks, leaves a wrong value that is still far above zero
    (.196: 518.8 at 55 % where 775 was predicted). Not at 0 %, and never under 0.5 cd/m2 apart."""
    if tolerance_pct <= 0 or nits is None or pct <= 0:
        return False
    expected = predicted_nits(good, pct)
    if expected is None or expected <= 0:
        return False
    return abs(nits - expected) > max(0.5, expected * tolerance_pct / 100.0)


def least_squares_slope(points):
    """Slope of y over t (per second) through (t, y) points."""
    n = len(points)
    if n < 2:
        return 0.0
    mt = sum(p[0] for p in points) / n
    my = sum(p[1] for p in points) / n
    den = sum((p[0] - mt) ** 2 for p in points)
    if den <= 0:
        return 0.0
    return sum((p[0] - mt) * (p[1] - my) for p in points) / den


def stabilise_decision(readings, window_s, max_slope_pct_min, max_temp_delta):
    """readings: (t, nits, temp_or_None). Stable when, over the last window_s, the luminance
    slope is below max_slope_pct_min (% of the mean per minute) and, where there is a
    temperature, it moved less than max_temp_delta. Returns (stable, slope_pct_min, temp_delta),
    or (None, ...) while the window is not yet full."""
    if not readings:
        return None, None, None
    t_end = readings[-1][0]
    if t_end - readings[0][0] < window_s:
        return None, None, None
    win = [r for r in readings if r[0] >= t_end - window_s]
    mean = sum(r[1] for r in win) / len(win)
    if mean <= 0:
        return False, None, None
    slope = least_squares_slope([(r[0], r[1]) for r in win]) * 60.0 / mean * 100.0
    temps = [r[2] for r in win if r[2] is not None]
    tdelta = (max(temps) - min(temps)) if len(temps) >= 2 else None
    stable = abs(slope) < max_slope_pct_min and (tdelta is None or tdelta < max_temp_delta)
    return stable, slope, tdelta


def wait_for_stability(client, display, args, status, temperature_sampler, brightness):
    """The thermal-stabilisation option (calibration-plan.md §5): white at the sweep's start
    brightness, one reading every stabilise_interval_s, until stable or stabilise_max_s."""
    response = client.call("set_brightness", brightness=int(brightness))
    if not response_ok(response):
        raise RuntimeError(f"stabilise set_brightness failed: {response}")
    readings = []
    start = time.monotonic()
    while True:
        tick_failure_check()
        display.check_white()
        require_colorimeter_still_connected(display, args)
        nits, _ = measure_nits(args.max_retries, args.retry_sleep, args.spotread_timeout)
        temp = temperature_sampler()
        now = time.monotonic()
        if nits is not None:
            readings.append((now, nits, temp))
        stable, slope, tdelta = stabilise_decision(readings, args.stabilise_window_s,
                                                   args.stabilise_max_slope, args.stabilise_max_temp_delta)
        waited = now - start
        info = {"method": "probe+temp" if any(r[2] is not None for r in readings) else "probe",
                "waited_s": round(waited), "max_s": args.stabilise_max_s,
                "drift_pct_per_min": None if slope is None else round(slope, 3),
                "target": args.stabilise_max_slope,
                "temp_delta_c": None if tdelta is None else round(tdelta, 2),
                "nits": None if nits is None else round(nits, 2), "temp_c": temp}
        status.update(stabilise_info=info)
        if stable:
            info["stable"] = True
            return info
        if waited >= args.stabilise_max_s:
            info["stable"] = False
            print("stabilise: maximum wait reached, sweeping anyway (stable=no)", file=sys.stderr)
            return info
        if not interruptible_sleep(args.stabilise_interval_s):
            raise InterruptedError("stop requested")


def write_restore_record(path, data):
    if not path:
        return
    tmp = path + ".tmp"
    os.makedirs(os.path.dirname(os.path.abspath(path)), exist_ok=True)
    with open(tmp, "w") as f:
        json.dump(data, f)
        f.flush()
        os.fsync(f.fileno())
    os.replace(tmp, path)


def remove_restore_record(path):
    if path:
        try:
            os.unlink(path)
        except FileNotFoundError:
            pass


def restore_from_record(args):
    """Undo a hub-mode run that could not clean up (the unit's ExecStopPost, the gateway at
    start after a reboot): als-dimmer mode and brightness as they were, the hold released, the
    white off (if this run's owner still has it). Then the record goes. 0 = nothing to do or
    done."""
    path = args.restore_from_record
    try:
        with open(path) as f:
            rec = json.load(f)
    except FileNotFoundError:
        return 0
    except (OSError, ValueError) as e:
        print(f"restore record unreadable ({e}); removing it", file=sys.stderr)
        remove_restore_record(path)
        return 1
    ok = True
    try:
        als = connect_als(args)
        token = rec.get("hold_token")
        if rec.get("mode") is not None:
            if rec["mode"] == "manual":
                cmd, params = "set_brightness", {"brightness": rec.get("brightness")}
            else:
                cmd, params = "set_mode", {"mode": "auto"}
            # With the run's token while its hold may still run (up to its lease); without it
            # once the hold has gone (HOLD_LOST).
            r = als.call_always(cmd, **(dict(params, hold_token=token) if token else params))
            if not response_ok(r) and (r.get("data") or {}).get("error_code") == "HOLD_LOST":
                r = als.call_always(cmd, **params)
            ok = ok and response_ok(r)
            print(f"restore: {cmd} {params} -> {'ok' if response_ok(r) else r}", file=sys.stderr)
        if token:
            als.call_always("release", token=token)
        als.close()
    except Exception as e:  # noqa: BLE001
        print(f"restore: als-dimmer: {e}", file=sys.stderr)
        ok = False
    try:
        hub = HubClient(args.hub_socket)
        d = (hub.call("serdes.get_pattern").get("data") or {})
        if d.get("on") and d.get("owner") == PATTERN_OWNER:
            hub.call("serdes.set_pattern", {"generator": "des", "pattern": "off", "owner": PATTERN_OWNER})
            print("restore: white off", file=sys.stderr)
        hub.close()
    except Exception as e:  # noqa: BLE001
        print(f"restore: display-hub: {e}", file=sys.stderr)
        ok = False
    if args.status_file:
        try:
            with open(args.status_file) as f:
                st = json.load(f)
        except (OSError, ValueError):
            st = None
        if st and st.get("phase") not in ("done", "failed", "cancelled"):
            st.update(phase="failed", result="interrupted",
                      reason=rec.get("why") or "interrupted (stopped or restarted); mode, brightness and the picture were put back")
            sf = StatusFile(args.status_file)
            sf.data = st
            sf.write(force=True)
    if ok:
        remove_restore_record(path)
    return 0 if ok else 1


def parse_args():
    parser = argparse.ArgumentParser(
        description="Child-script ALS brightness sweep for disp-tester.",
    )

    parser.add_argument("--als-socket", default=None,
                        help=f"als-dimmer Unix socket. If omitted, {DEFAULT_ALS_SOCKET} is used when present.")
    parser.add_argument("--als-host", default="127.0.0.1",
                        help="als-dimmer TCP host when no Unix socket is used.")
    parser.add_argument("--als-port", type=int, default=9000,
                        help="als-dimmer TCP port when no Unix socket is used.")
    parser.add_argument("--als-timeout", type=float, default=1.0,
                        help="als-dimmer socket timeout in seconds.")

    parser.add_argument("--disp-host", default=DEFAULT_DISP_HOST,
                        help="Parent disp-tester host.")
    parser.add_argument("--disp-port", type=int, default=DEFAULT_DISP_PORT,
                        help="Parent disp-tester port.")
    parser.add_argument("--disp-timeout", type=float, default=1.0,
                        help="disp-tester command timeout in seconds.")

    parser.add_argument("--start", type=int, default=100,
                        help="Starting brightness percent.")
    parser.add_argument("--end", type=int, default=0,
                        help="Ending brightness percent.")
    parser.add_argument("--step", type=int, default=1,
                        help="Step size in percent.")
    parser.add_argument("--ascending", action="store_true",
                        help="Sweep low to high instead of high to low.")

    parser.add_argument("--settle-seconds", type=float, default=3.0,
                        help="Seconds to wait after each brightness set.")
    parser.add_argument("--warmup-seconds", type=float, default=0.0,
                        help="Extra warmup at the first brightness before step 1.")
    parser.add_argument("--max-retries", type=int, default=5,
                        help="spotread parse retries per row.")
    parser.add_argument("--retry-sleep", type=float, default=1.0,
                        help="Seconds between spotread retries.")
    parser.add_argument("--spotread-timeout", type=float, default=15.0,
                        help="Timeout for each spotread attempt.")
    parser.add_argument("--zero-nits-on-zero-fail", action=argparse.BooleanOptionalAction,
                        default=True,
                        help="Treat a failed spotread at exactly 0%% brightness as 0.0 nits.")
    parser.add_argument("--zero-nits-max-retries", type=int, default=0,
                        help="spotread parse retries at 0%% brightness before using the zero-nits fallback.")
    parser.add_argument("--max-consecutive-failures", type=int, default=10,
                        help="Abort after this many consecutive failed rows.")

    parser.add_argument("--pattern", default="white",
                        help="disp-tester pattern to show before sweep. Empty string skips setup.")
    parser.add_argument("--progress-text", default=DEFAULT_PROGRESS_TEXT,
                        help="disp-tester progress overlay template. Empty string disables overlay.")
    parser.add_argument("--initial-text", default="Starting calibration sweep...",
                        help="Initial overlay text.")
    parser.add_argument("--complete-text", default=DEFAULT_COMPLETE_TEXT,
                        help="Completion overlay template. Empty string disables completion overlay.")
    parser.add_argument("--calibration-success-text", default=DEFAULT_CALIBRATION_SUCCESS_TEXT,
                        help="Overlay shown after calibration CSV install and als-dimmer restart succeed.")
    parser.add_argument("--abort-text", default=DEFAULT_ABORT_TEXT,
                        help="Abort overlay template. Empty string disables abort overlay.")
    parser.add_argument("--sensor-not-found-text", default=DEFAULT_SENSOR_NOT_FOUND_TEXT,
                        help="Overlay shown when the required USB colorimeter is not detected.")
    parser.add_argument("--sensor-disconnected-text", default=DEFAULT_SENSOR_DISCONNECTED_TEXT,
                        help="Overlay shown when the USB colorimeter is disconnected during the sweep.")
    parser.add_argument("--placement-check", action=argparse.BooleanOptionalAction,
                        default=True,
                        help="Require an initial bright reading before starting the sweep.")
    parser.add_argument("--placement-min-nits", type=float, default=250.0,
                        help="Minimum initial white-screen reading required before sweep starts.")
    parser.add_argument("--unit", default="auto",
                        help="The unit measured, written as '# unit=' (auto: the display IOC's short chip serial "
                             "from display-hub, else disptool; empty: none).")
    parser.add_argument("--hub-ctl", default=DEFAULT_HUB_CTL, help="display-hub-ctl, for --unit auto.")
    parser.add_argument("--disptool", default=DEFAULT_DISPTOOL, help="disptool, for --unit auto.")
    parser.add_argument("--placement-brightness", type=int, default=100,
                        help="Brightness percent used for the placement check.")
    parser.add_argument("--placement-settle-seconds", type=float, default=3.0,
                        help="Seconds to wait after setting placement brightness before first read.")
    parser.add_argument("--placement-retry-seconds", type=float, default=2.0,
                        help="Seconds between placement-check reads.")
    parser.add_argument("--placement-timeout-seconds", type=float, default=0.0,
                        help="Abort placement check after this many seconds. 0 waits until user exits.")
    parser.add_argument("--placement-text", default=DEFAULT_PLACEMENT_TEXT,
                        help="Overlay shown while waiting for colorimeter placement.")
    parser.add_argument("--placement-success-text", default=DEFAULT_PLACEMENT_SUCCESS_TEXT,
                        help="Overlay shown when placement check passes.")
    parser.add_argument("--placement-failed-text", default=DEFAULT_PLACEMENT_FAILED_TEXT,
                        help="Overlay shown when placement check times out.")
    parser.add_argument("--progress-fontsize", type=int, default=32,
                        help="disp-tester metadata font size.")
    parser.add_argument("--require-colorimeter", action=argparse.BooleanOptionalAction,
                        default=True,
                        help="Require an i1 Display Pro USB colorimeter before starting the sweep.")
    parser.add_argument("--check-colorimeter-during-sweep", action=argparse.BooleanOptionalAction,
                        default=True,
                        help="Re-check the USB colorimeter before measurements and abort cleanly if disconnected.")
    parser.add_argument("--colorimeter-match", action="append",
                        default=list(DEFAULT_COLORIMETER_MATCH),
                        help="Case-insensitive USB manufacturer/product substring accepted as the colorimeter.")
    parser.add_argument("--colorimeter-usb-id", action="append",
                        default=list(DEFAULT_COLORIMETER_USB_IDS),
                        help="Accepted colorimeter USB VID:PID. Can be repeated.")
    parser.add_argument("--usb-sysfs-root", default="/sys/bus/usb/devices",
                        help="USB sysfs root used for colorimeter detection.")

    parser.add_argument("--temp-cmd",
                        help="Shell command that prints backlight temperature in degC. Overrides native I2C temp sampling.")
    parser.add_argument("--i2c-temp", action=argparse.BooleanOptionalAction,
                        default=True,
                        help="Sample backlight temperature from the display_manager I2C diagnostics registers.")
    parser.add_argument("--i2c-temp-bus", default=DEFAULT_I2C_TEMP_BUS,
                        help="Linux I2C device used for native backlight temperature sampling.")
    parser.add_argument("--i2c-temp-address", type=parse_int_auto,
                        default=DEFAULT_I2C_TEMP_ADDRESS,
                        help="7-bit I2C address for display_manager temperature diagnostics.")
    parser.add_argument("--i2c-temp-register", type=parse_int_auto,
                        default=DEFAULT_I2C_TEMP_REGISTER,
                        help="16-bit register containing signed temperature x10.")
    parser.add_argument("--label", default="",
                        help="Free-form label written into CSV header.")
    parser.add_argument("--output", default=default_output_path(),
                        help="Path to write CSV. Defaults to /tmp/als-dimmer-sweep-<timestamp>.csv.")
    parser.add_argument("--no-restore", action="store_true",
                        help="Do not restore original als-dimmer state on exit.")
    parser.add_argument("--install-calibration", action="store_true",
                        help="After a successful sweep, copy the CSV into the ALS calibration folder and restart als-dimmer.")
    parser.add_argument("--calibration-config", default=DEFAULT_ALS_CONFIG,
                        help="ALS config.json path used to infer the calibration target filename.")
    parser.add_argument("--calibration-dir", default=DEFAULT_CALIBRATION_DIR,
                        help="Directory that stores ALS calibration CSV files.")
    parser.add_argument("--calibration-target",
                        help="Override calibration target CSV path or filename.")
    parser.add_argument("--calibration-fallback", default=DEFAULT_CALIBRATION_FALLBACK,
                        help="Fallback calibration filename when config symlink is not recognized.")
    parser.add_argument("--restart-command", default=DEFAULT_RESTART_COMMAND,
                        help="Command used after installing calibration. Empty string skips restart.")
    hub = parser.add_argument_group("headless sweep (--display=hub, display-hub-web calibration-plan.md)")
    hub.add_argument("--display", choices=("disp-tester", "hub"), default="disp-tester",
                     help="disp-tester: white and progress on the Pi's HDMI (the touch flow); hub: white from the "
                          "deserializer's pattern generator through display-hub, progress to --status-file.")
    hub.add_argument("--hub-socket", default=DEFAULT_HUB_SOCKET, help="display-hub's socket (hub mode).")
    hub.add_argument("--status-file", default="", help="hub mode: the run's state as JSON for the gateway.")
    hub.add_argument("--restore-record", default="",
                     help="hub mode: written before the first change (mode, brightness, the hold's token), removed "
                          "after a clean restore; --restore-from-record undoes a run that left it.")
    hub.add_argument("--restore-from-record", default="",
                     help="Only restore from this record (mode, brightness, hold, white) and exit.")
    hub.add_argument("--points", choices=("full", "short"), default=None,
                     help="full: 100..0 in 1 %% steps (101 rows); short: 100..15 by 5, then 10..0 by 1 (29 rows). "
                          "Overrides --start/--end/--step.")
    hub.add_argument("--stabilise", action="store_true",
                     help="Before the sweep, wait until the luminance at the start brightness is stable "
                          "(and the backlight temperature, where there is one).")
    hub.add_argument("--stabilise-window-s", type=float, default=180.0)
    hub.add_argument("--stabilise-interval-s", type=float, default=20.0)
    hub.add_argument("--stabilise-max-slope", type=float, default=0.1, help="%% of the luminance per minute.")
    hub.add_argument("--stabilise-max-temp-delta", type=float, default=0.2, help="degC over the window.")
    hub.add_argument("--stabilise-max-s", type=float, default=1800.0)
    hub.add_argument("--plausibility-pct", type=float, default=10.0,
                     help="hub mode: re-measure a row further than this from what the rows before predict; fail if it "
                          "stays off. 0 = off.")
    hub.add_argument("--end-check", action=argparse.BooleanOptionalAction, default=True,
                     help="hub mode: measure the first step again after the last row and record the drift.")
    hub.add_argument("--install-helper", default="",
                     help="hub mode: install through this fixed root helper (sudo -n HELPER CSV) instead of cp.")
    hub.add_argument("--white-point-file", default=DEFAULT_WHITE_POINT_FILE)
    parser.add_argument("--no-calibration-sudo", action="store_true",
                        help="Do not use non-interactive sudo for calibration install/restart.")

    return parser.parse_args()


def plan_steps(args):
    if args.points == "short":
        steps = list(SHORT_STEPS)
    elif args.points == "full":
        steps = list(range(100, -1, -1))
    else:
        args.steps_list = None
        if args.ascending:
            return build_step_list(min(args.start, args.end), max(args.start, args.end), args.step)
        return build_step_list(max(args.start, args.end), min(args.start, args.end), args.step)
    if args.ascending:
        steps.reverse()
    args.steps_list = steps
    return steps


def hub_preflight(args, hub, client, status_data):
    """Hub mode, before anything is changed: refusals with a plain reason, and the state the
    table is valid for (calibration-plan.md §6.2), as header lines."""
    if (status_data.get("privacy_mode") or {}).get("enabled"):
        raise SweepAbort("the privacy film is on: turn it off, then start again")
    pat = hub_data(hub.call("serdes.get_pattern"), "the pattern generator could not be read")
    if pat.get("available") is False:
        raise SweepAbort("the serializer driver has no pattern generator control (diag/pattern)")
    if pat.get("on"):
        raise SweepAbort(f"a test pattern is on ({pat.get('owner') or 'no owner'}): turn it off first")
    if pat.get("src_video") is False:
        raise SweepAbort("no video from the source: the white needs it (switch the PC or the Pi output on)")
    info = hub_data(hub.call("hub.get_info"), "display-hub did not answer")
    fpga, ld_controls = ld_snapshot(hub)
    ld_status = client.call("get_ld_status")
    ld = (ld_status.get("data") or {}).get("ld") or {} if response_ok(ld_status) else {}
    ld_dynamic = ("not available" if ld.get("available") is False
                  else ld.get("dynamic_enabled") if "dynamic_enabled" in ld else None)
    privacy = status_data.get("privacy") or {}
    args.extra_header = [
        ("method", f"web-calibration points={args.points or 'list'} stabilise={'on' if args.stabilise else 'off'} "
                   f"generator=deserializer"),
        ("display_type", info.get("display_type") or "unknown"),
        ("fpga", fpga or "unknown"),
        ("hub_version", info.get("hub_version") or "unknown"),
        ("ld_state", " ".join(f"{k}={v}" for k, v in sorted(ld_controls.items())) or "none"),
        ("ld_dynamic", ld_dynamic if ld_dynamic is not None else "unknown"),
        ("privacy_film", "off"),
        ("privacy_level", privacy.get("level", "none") if isinstance(privacy, dict) else "none"),
        ("white_point", white_point_line(args.white_point_file)),
    ]
    return ld_controls


def main():
    global _reading_guard
    install_signal_handlers()
    args = parse_args()
    if args.restore_from_record:
        return restore_from_record(args)
    if not validate_args(args):
        return 2

    hub_mode = args.display == "hub"
    status = StatusFile(args.status_file) if hub_mode else None
    hub = HubClient(args.hub_socket) if hub_mode else None
    if hub_mode:
        display = HubDisplay(hub, status)
        args.disptool = ""          # no I2C outside the hub: no disptool chipid fallback
        args.i2c_temp = False       # the direct 0x66 path is the touch flow's only
        args.temp_cmd = None
    else:
        display = DispTesterClient(args.disp_host, args.disp_port, args.disp_timeout)
    steps = plan_steps(args)
    if hub_mode and not args.label:
        # get_calibration_info's "label": what the page and the HAL show for the table
        args.label = f"web {args.points or 'list'} {datetime.date.today().isoformat()}"
    if hub_mode:
        status.update(force=True, phase="colorimeter", points=args.points or "list", rows=len(steps), row=0,
                      stabilise=bool(args.stabilise), csv=args.output)

    if not check_colorimeter_or_report(display, args):
        if hub_mode:
            status.update(force=True, phase="failed", result="no_colorimeter",
                          reason="no colorimeter on the Pi's USB: plug it in, then start again")
        return 3

    client = None
    recorder = None
    original_mode = None
    original_brightness = None
    output_type = "unknown"
    aborted_reason = None
    calibration_status = "not requested"
    calibration_target = ""
    failed_rows = 0
    suppress_abort_overlay = False
    zero_nits_fallback_used = False
    started_change = False
    ld_start = None
    thermal_limit_min = None

    try:
        client = connect_als(args, HeldAlsClient if hub_mode else None)

        status_reply = client.call("get_status")
        if not response_ok(status_reply):
            raise RuntimeError(f"get_status failed: {status_reply}")
        original_mode = status_reply["data"]["mode"]
        original_brightness = status_reply["data"]["brightness"]

        config = client.call("get_config")
        if response_ok(config):
            output_type = config["data"].get("output_type", "unknown")
        info = client.call("get_calibration_info")
        if response_ok(info) and isinstance(info["data"].get("table_path"), str):
            args.als_table_path = info["data"]["table_path"]

        print(f"als-dimmer: output_type={output_type} original mode={original_mode} "
              f"brightness={original_brightness}%", file=sys.stderr)

        if hub_mode:
            ld_start = hub_preflight(args, hub, client, status_reply["data"])
            client.take_hold()
            write_restore_record(args.restore_record, {
                "mode": original_mode, "brightness": original_brightness, "hold_token": client.token,
                "pid": os.getpid(), "started_at": time.time()})
            _tick_hooks.extend([client.tick, display.tick, lambda: status.write()])

            def guard():
                tick_failure_check()
                display.check_white()
            _reading_guard = guard
        started_change = True

        if original_mode != "manual":
            response = client.call("set_mode", mode="manual")
            if not response_ok(response):
                raise RuntimeError(f"set_mode manual failed: {response}")

        setup_display(display, args)
        if hub_mode:
            status.update(phase="placement")
            interruptible_sleep(1.0)
            display.check_white()

        if not wait_for_colorimeter_placement(client, display, args):
            aborted_reason = "colorimeter placement check failed"
            suppress_abort_overlay = True
            raise RuntimeError(aborted_reason)

        if not validate_output_path(args.output):
            raise RuntimeError(f"cannot write output CSV {args.output}")

        temperature_sampler = hub_temperature_sampler(args, hub) if hub_mode else setup_temperature_sampler(args)

        stabilised = False
        if hub_mode and args.stabilise and steps:
            status.update(phase="stabilise", force=True)
            sinfo = wait_for_stability(client, display, args, status, temperature_sampler, steps[0])
            stabilised = True
            args.extra_header.append((
                "stabilise", f"on method={sinfo['method']} window_s={args.stabilise_window_s:g} "
                             f"slope_pct_per_min={sinfo['drift_pct_per_min']} waited_s={sinfo['waited_s']} "
                             f"stable={'yes' if sinfo['stable'] else 'no'}"))
        elif hub_mode:
            args.extra_header.append(("stabilise", f"off warmup_seconds={args.warmup_seconds:g}"))

        temp_start = temperature_sampler() if hub_mode else None
        if hub_mode:
            args.extra_header.append(("temp_start_c", "" if temp_start is None else f"{temp_start:.1f}"))
        recorder = CsvRecorder(args.output, args, output_type, len(steps))
        recorder.__enter__()

        if args.warmup_seconds > 0 and steps and not stop_requested() and not stabilised:
            response = client.call("set_brightness", brightness=int(steps[0]))
            if not response_ok(response):
                raise RuntimeError(f"warmup set_brightness failed: {response}")
            print(f"warmup: brightness {steps[0]}%, sleeping {args.warmup_seconds}s",
                  file=sys.stderr)
            interruptible_sleep(args.warmup_seconds)

        print(f"sweeping {len(steps)} steps -> {args.output}", file=sys.stderr)
        if hub_mode:
            status.update(phase="sweep", force=True)
        consecutive_failures = 0
        prev_good = None
        good_rows = []
        sweep_t0 = time.monotonic()

        for index, pct in enumerate(steps, start=1):
            if stop_requested():
                aborted_reason = f"signal {_stop_signal}"
                break
            if hub_mode:
                tick_failure_check()

            if not check_colorimeter_still_connected(display, args):
                aborted_reason = "i1 Display Pro USB colorimeter disconnected"
                suppress_abort_overlay = True
                break

            response = client.call("set_brightness", brightness=int(pct))
            if not response_ok(response):
                reason = response.get("message", "set_brightness failed")
                print(f"  [{index}/{len(steps)}] {pct}% FAIL: {reason}", file=sys.stderr)
                recorder.write_row(pct, None, "FAIL", None, 0)
                failed_rows += 1
                consecutive_failures += 1
                if consecutive_failures >= args.max_consecutive_failures:
                    aborted_reason = f"{consecutive_failures} consecutive brightness failures"
                    break
                continue

            update_progress(display, args, index, len(steps), int(pct))
            if hub_mode:
                done = index - 1
                eta = (time.monotonic() - sweep_t0) / done * (len(steps) - done) if done else None
                status.update(row=index, pct=int(pct), eta_s=None if eta is None else round(eta))

            if not interruptible_sleep(args.settle_seconds):
                aborted_reason = f"signal {_stop_signal}"
                break

            if not check_colorimeter_still_connected(display, args):
                aborted_reason = "i1 Display Pro USB colorimeter disconnected"
                suppress_abort_overlay = True
                break

            if hub_mode:
                reading_guard()
                # The thermal limiter cuts the output when hot: rows measured under it would not
                # describe the panel.
                st = client.call("get_status")
                limit = (st.get("data") or {}).get("thermal_limit_percent") if response_ok(st) else None
                if isinstance(limit, (int, float)):
                    thermal_limit_min = limit if thermal_limit_min is None else min(thermal_limit_min, limit)
                    if limit < 100:
                        raise SweepAbort(f"the thermal limiter cut the backlight to {limit} %: let the display cool "
                                         "down, then start again")
                _fpga, ld_now = ld_snapshot(hub)
                if ld_now != ld_start:
                    raise SweepAbort("LD / PC changed during the calibration: start again with the settings "
                                     "the display is used with")

            pct_int = int(pct)
            zero_fallback_row = pct_int == 0 and args.zero_nits_on_zero_fail
            measurement_max_retries = (
                args.zero_nits_max_retries if zero_fallback_row
                else args.max_retries
            )
            measurement_guard = None if zero_fallback_row else (
                lambda: require_colorimeter_still_connected(display, args)
            )

            nits, retries = measure_nits(
                measurement_max_retries,
                args.retry_sleep,
                args.spotread_timeout,
                before_attempt=measurement_guard,
            )

            if nits is None and zero_fallback_row:
                nits = 0.0
                zero_nits_fallback_used = True
                print("    zero-nits fallback: treating failed 0% spotread as 0.0 nits",
                      file=sys.stderr)

            if hub_mode and collapsed(prev_good, pct_int, nits):
                print(f"    {pct_int}% -> {nits:.3f} nits collapsed against {prev_good}: re-measuring", file=sys.stderr)
                reading_guard()      # the source dropped: that is the reason
                again, more = measure_nits(args.max_retries, args.retry_sleep, args.spotread_timeout,
                                           before_attempt=measurement_guard)
                retries += 1 + more
                if collapsed(prev_good, pct_int, again):
                    raise SweepAbort(f"the reading collapsed at {pct_int} % ({again if again is not None else 0:.2f} cd/m2 "
                                     f"after {prev_good[1]:.1f} at {prev_good[0]} %): the white went dark (the video "
                                     "source stopped?) or the probe moved")
                nits = again

            if hub_mode and implausible(good_rows, pct_int, nits, args.plausibility_pct):
                expected = predicted_nits(good_rows, pct_int)
                print(f"    {pct_int}% -> {nits:.3f} nits, {expected:.3f} predicted: re-measuring", file=sys.stderr)
                reading_guard()
                again, more = measure_nits(args.max_retries, args.retry_sleep, args.spotread_timeout,
                                           before_attempt=measurement_guard)
                retries += 1 + more
                if implausible(good_rows, pct_int, again, args.plausibility_pct):
                    raise SweepAbort(f"the reading at {pct_int} % stays off the curve ({again if again is not None else 0:.1f} "
                                     f"cd/m2, {expected:.1f} predicted): the white flickered, the source dropped or the "
                                     "probe moved")
                nits = again

            temp = temperature_sampler()
            row_status = "OK" if nits is not None else "FAIL"

            if nits is None:
                failed_rows += 1
                consecutive_failures += 1
            else:
                consecutive_failures = 0
                if pct_int > 0:
                    prev_good = (pct_int, nits)
                    good_rows.append((pct_int, nits))

            recorder.write_row(pct, nits, row_status, temp, retries)
            if hub_mode:
                status.data["readings"].append([pct_int, None if nits is None else round(nits, 4),
                                                None if temp is None else round(temp, 2)])
                status.update(force=True)
            nits_text = f"{nits:>9.4f}" if nits is not None else "       NA"
            temp_text = f" temp={temp:.1f}C" if temp is not None else ""
            print(f"  [{index:>3}/{len(steps)}] {pct:>3}% -> nits={nits_text} "
                  f"({row_status}, retries={retries}){temp_text}", file=sys.stderr)

            if consecutive_failures >= args.max_consecutive_failures:
                aborted_reason = f"{consecutive_failures} consecutive measurement failures"
                break

        # How far the panel moved during the sweep: the first step again (calibration-plan.md §5).
        if hub_mode and args.end_check and not aborted_reason and not stop_requested() and steps:
            first = next((r for r in status.data["readings"] if r[0] == int(steps[0]) and r[1]), None)
            response = client.call("set_brightness", brightness=int(steps[0]))
            if response_ok(response) and interruptible_sleep(args.settle_seconds) and first:
                reading_guard()
                again, _ = measure_nits(args.max_retries, args.retry_sleep, args.spotread_timeout)
                if again is not None:
                    drift = (again - first[1]) / first[1] * 100.0
                    args.end_check_line = f"pct={steps[0]} start={first[1]:.2f} end={again:.2f} drift_pct={drift:+.2f}"
                    status.update(end_check={"pct": int(steps[0]), "start": round(first[1], 2),
                                             "end": round(again, 2), "drift_pct": round(drift, 2)})
                    print(f"end check: {args.end_check_line}", file=sys.stderr)

    except ColorimeterDisconnectedError as e:
        aborted_reason = str(e)
        suppress_abort_overlay = True
    except InterruptedError:
        aborted_reason = f"signal {_stop_signal}"
    except Exception as e:
        aborted_reason = str(e)
        print(f"error: {e}", file=sys.stderr)
    finally:
        _tick_hooks.clear()
        _reading_guard = None
        rows_written = recorder.rows if recorder else 0
        if recorder:
            if aborted_reason:
                recorder.write_comment("aborted", aborted_reason)
            else:
                if zero_nits_fallback_used:
                    recorder.write_comment(
                        "zero_nits_fallback",
                        "spotread_failed_at_0_percent",
                    )
                if hub_mode:
                    recorder.write_comment("thermal_limit_percent_min",
                                           "none" if thermal_limit_min is None else thermal_limit_min)
                    temp_end = None
                    try:
                        temp_end = temperature_sampler()
                    except Exception:  # noqa: BLE001
                        pass
                    recorder.write_comment("temp_end_c", "" if temp_end is None else f"{temp_end:.1f}")
                    if getattr(args, "end_check_line", None):
                        recorder.write_comment("end_check", args.end_check_line)
                recorder.write_comment("completed", "true")
            recorder.__exit__(None, None, None)

        if hub_mode:
            display.stop_white()
        # Nothing to put back when the run stopped before its first change (a refusal).
        restored = restore_als(client, original_mode, original_brightness, args.no_restore) if started_change else True
        if hub_mode and client:
            client.release()
            if restored or not started_change:
                remove_restore_record(args.restore_record)
        if client:
            client.close()

        if not stop_requested():
            if not aborted_reason and args.install_calibration:
                if rows_written != len(steps):
                    calibration_status = f"skipped: only {rows_written}/{len(steps)} rows captured"
                    aborted_reason = calibration_status
                elif failed_rows:
                    calibration_status = f"skipped: {failed_rows} failed rows"
                    aborted_reason = calibration_status
                else:
                    csv_ok, csv_reason = validate_sweep_csv(args.output, steps, args)
                    if not csv_ok:
                        calibration_status = f"skipped: {csv_reason}"
                        aborted_reason = f"calibration sanity check failed: {csv_reason}"
                    else:
                        try:
                            if hub_mode:
                                status.update(phase="install", force=True)
                            if hub_mode and args.install_helper:
                                try:
                                    out = run_admin_command([args.install_helper, args.output], timeout=60,
                                                            use_sudo=not args.no_calibration_sudo)
                                    calibration_target = out.strip().splitlines()[-1] if out.strip() else ""
                                    ok, calibration_status = True, "installed"
                                except (subprocess.CalledProcessError, subprocess.TimeoutExpired, OSError) as e:
                                    ok, calibration_status = False, one_line(getattr(e, "output", None) or str(e), 160)
                            else:
                                ok, calibration_target, calibration_status = install_calibration(args)
                            if not ok:
                                aborted_reason = f"calibration install failed: {calibration_status}"
                        except InterruptedError:
                            aborted_reason = f"signal {_stop_signal}"

            if aborted_reason:
                if args.abort_text and not suppress_abort_overlay:
                    display.set_overlay_text(args.abort_text.format(
                        rows=rows_written,
                        total=len(steps),
                        reason=aborted_reason,
                        output=args.output,
                        calibration_target=calibration_target,
                        calibration_status=calibration_status,
                    ))
            elif args.install_calibration and args.calibration_success_text:
                display.set_overlay_text(args.calibration_success_text.format(
                    rows=rows_written,
                    total=len(steps),
                    output=args.output,
                    calibration_target=calibration_target,
                    calibration_status=calibration_status,
                ))
            elif args.complete_text:
                display.set_overlay_text(args.complete_text.format(
                    rows=rows_written,
                    total=len(steps),
                    output=args.output,
                    calibration_target=calibration_target,
                    calibration_status=calibration_status,
                ))

        if hub_mode:
            restored_text = "mode, brightness and the picture were put back" if restored else \
                "mode and brightness could not be put back (see the log)"
            if stop_requested():
                status.update(force=True, phase="cancelled", result="cancelled", eta_s=None,
                              reason=f"cancelled; {restored_text}; the table was not changed", rows_done=rows_written)
            elif aborted_reason:
                status.update(force=True, phase="failed", result="failed", eta_s=None,
                              reason=f"{aborted_reason}; {restored_text}; the table was not changed",
                              rows_done=rows_written)
            else:
                status.update(force=True, phase="done", eta_s=None,
                              result="installed" if args.install_calibration else "complete",
                              target=calibration_target, rows_done=rows_written, reason=None)
            if hub:
                hub.close()

    if stop_requested():
        print("stopped by signal; partial CSV preserved", file=sys.stderr)
        return signal_exit_code()

    if aborted_reason:
        print(f"sweep aborted: {aborted_reason}", file=sys.stderr)
        return 1

    print(f"sweep complete -> {args.output}", file=sys.stderr)
    return 0


if __name__ == "__main__":
    sys.exit(main())
