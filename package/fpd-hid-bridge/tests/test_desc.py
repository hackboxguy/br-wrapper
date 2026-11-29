"""The touch and control report descriptors parse, and declare exactly the reports the bridge
writes. Pins the 512-byte overflow of 2026-11-29: with 10 slots (the 12.3" himax) the 726-byte
touch descriptor ran past its buffer, the host saw garbage items at byte 512 and a 61-byte input
report, and every 64-byte touch report gave -75 (EOVERFLOW).
    BRIDGE=/path/to/fpd-hid-bridge python3 -m unittest discover -s tests -p test_desc.py
"""
import os
import subprocess
import unittest

BRIDGE = os.environ.get("BRIDGE")
GADGET_REPORT_LENGTH = 64   # fpd-usb-gadget.sh: report_length of both HID functions


def parse(desc):
    """A HID 1.11 short-item parser: report sizes in bits per (kind, report id), unknown main
    items, and the collection depth at the end."""
    sizes, unknown, depth, i = {}, [], 0, 0
    glob = {"size": 0, "count": 0, "id": 0}
    stack = []
    while i < len(desc):
        b = desc[i]
        if b == 0xFE:                       # long item: not used by the bridge
            raise AssertionError(f"long item at {i}")
        n = (0, 1, 2, 4)[b & 3]
        if i + 1 + n > len(desc):
            raise AssertionError(f"item at {i} runs past the end")
        v = int.from_bytes(desc[i + 1:i + 1 + n], "little")
        typ, tag = (b >> 2) & 3, b >> 4
        if typ == 0:
            if tag in (0x8, 0x9, 0xB):
                k = ({0x8: "input", 0x9: "output", 0xB: "feature"}[tag], glob["id"])
                sizes[k] = sizes.get(k, 0) + glob["size"] * glob["count"]
            elif tag == 0xA:
                depth += 1
            elif tag == 0xC:
                depth -= 1
                if depth < 0:
                    raise AssertionError(f"End Collection without a Collection at {i}")
            else:
                unknown.append(i)
        elif typ == 1:
            if tag == 0x7:
                glob["size"] = v
            elif tag == 0x9:
                glob["count"] = v
            elif tag == 0x8:
                glob["id"] = v
            elif tag == 0xA:
                stack.append(dict(glob))
            elif tag == 0xB:
                glob = stack.pop()
        elif typ == 3:
            raise AssertionError(f"reserved item type at {i}")
        i += 1 + n
    return sizes, unknown, depth


def report_bytes(sizes, kind, rid):
    bits = sizes[(kind, rid)]
    assert bits % 8 == 0, f"{kind} report {rid}: {bits} bits"
    return bits // 8 + (1 if rid else 0)


@unittest.skipUnless(BRIDGE and os.access(BRIDGE, os.X_OK), "set BRIDGE to the binary")
class Descriptors(unittest.TestCase):
    def bridge(self, *args, rc=0):
        p = subprocess.run([BRIDGE, *args], capture_output=True, timeout=10)
        self.assertEqual(p.returncode, rc, p.stderr)
        return p.stdout

    def test_touch_descriptor_declares_the_report_the_bridge_writes(self):
        # 1-, 2- and 4-byte logical maxima (the 4-byte one also gives the largest descriptor)
        for slots in range(1, 11):
            for mx, my in ((100, 50), (1919, 719), (40000, 33000)):
                with self.subTest(slots=slots, max=(mx, my)):
                    spec = f"--test-touch={slots},{mx},{my}"
                    desc = self.bridge("--print-touch-desc", spec)
                    length = int(self.bridge("--print-touch-len", spec))
                    sizes, unknown, depth = parse(desc)
                    self.assertEqual(unknown, [], "unknown main items")
                    self.assertEqual(depth, 0, "collections do not balance")
                    self.assertEqual(report_bytes(sizes, "input", 1), length)
                    self.assertEqual(length, 1 + 6 * slots + 3)
                    self.assertLessEqual(length, GADGET_REPORT_LENGTH)
                    self.assertEqual(report_bytes(sizes, "feature", 2), 2)
                    self.assertEqual(set(sizes), {("input", 1), ("feature", 2)})

    def test_ten_slots_at_the_12_3_range_is_726_bytes(self):
        desc = self.bridge("--print-touch-desc", "--test-touch=10,1919,719")
        self.assertEqual(len(desc), 726)
        # the overflow put the length (d6 02 00 00) here; Contact Identifier, Input belongs here
        self.assertEqual(desc[511:516].hex(), "0951810205")

    def test_more_slots_than_supported_are_clamped(self):
        self.assertEqual(self.bridge("--print-touch-desc", "--test-touch=16,1919,719"),
                         self.bridge("--print-touch-desc", "--test-touch=10,1919,719"))

    def test_test_touch_only_with_the_print_options(self):
        self.bridge("--test-touch=10,1919,719", "--no-touch", rc=2)
        self.bridge("--print-touch-desc", "--test-touch=x", rc=2)

    def test_control_descriptor(self):
        sizes, unknown, depth = parse(self.bridge("--print-ctrl-desc"))
        self.assertEqual((unknown, depth), ([], 0))
        self.assertEqual(sizes, {("input", 0): 8 * GADGET_REPORT_LENGTH,
                                 ("output", 0): 8 * GADGET_REPORT_LENGTH})


if __name__ == "__main__":
    unittest.main()
