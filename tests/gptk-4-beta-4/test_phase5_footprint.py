"""CPU-only Phase 5A controls. Run with python tests/gptk-4-beta-4/test_phase5_footprint.py."""

import json
from pathlib import Path
import tempfile
import unittest

from phase5_compare import _diagnostic_status, _resident_statuses
from phase5_footprint import EXPECTED, REJECTION, REJECTION_ERROR, RESIDENT, resident_result
from phase5_results import read_suite


WORKLOAD = "SHFP: workload n=16 payload_mib=64 max=1.75 max_resident=1.60\n"
ERROR = f"d3dmetal-native:err: {REJECTION_ERROR}\n"
DEFER = "SHFP: INCOMPLETE — host memory in use above 60% of RAM\n"
INIT = ("before-init", "after-init")
X1 = "d3d12/CreateSharedHandle x1"


def identity(key):
    group, case = key.split("/")
    return f"group={group} case={case}"


def pressure(*stages, key="-/-", used=55):
    return "".join(f"SHFP: pressure stage={s} used={used} total=100 percent={used}.00 "
                   f"{identity(key)}\n" for s in stages)


def start(key="-/-"):
    return WORKLOAD + pressure(*(["preflight"] * 3), *INIT, key=key)


def standalone(key=X1):
    return start(key) + pressure("resident", key=key) + "RESIDENT_BYTES 1073741824\n"


def registered():
    evidence = start()
    table = ""
    for key in sorted(EXPECTED):
        group, case = key.split("/")
        evidence += pressure("reserve-1", "reserve-2", key=key)
        row = f"SHFP: {group}    {case}   "
        if key == REJECTION:
            for payload in (64, 128):
                evidence += f"SHFP: rejection payload_mib={payload} hr=0x80070057 null=1\n"
            table += row + "+0 +0 - - 0 expected-rejection\n"
            continue
        size = 1 << (31 if case.startswith("CreateHeap +placed tex") else 30)
        evidence += f"SHFP: reservation bytes1={size} bytes2={size * 2} {identity(key)}\n"
        shm = "0" if case.endswith(("(control)", "(ctl)")) else "16"
        if key in RESIDENT:
            evidence += pressure("before-child", *INIT, "resident", key=key)
            evidence += f"SHFP: resident bytes=1073741824 {identity(key)}\n"
            table += row + f"+1024 +1024 1.00 1.00 {shm} ok\n"
        else:
            slope = "-" if group == "fence" else "1.00"
            table += row + f"+0 +1024 {slope} - {shm} untouched\n"
    return evidence + table + "SHFP: residency measured=16 deferred=0 failed=0 blocked=0\nSHFP: PASS\n"


class FootprintTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.path = Path(temp.name) / "evidence"

    def registered_result(self, log, rc=0, errors=ERROR * 2):
        status = {0: "OK", 77: "SKIP"}.get(rc, "FAIL")
        record = dict(name="native:shared-footprint", stdout=log, stderr=errors,
                      result=status, returncode=rc, duration=1)
        self.path.write_text(json.dumps(record) + "\n")
        return read_suite(self.path)["shared-footprint"]

    def child(self, output, rc=0):
        self.path.write_text(output)
        return resident_result("CreateSharedHandle x1", self.path, rc)

    def test_complete(self):
        result = self.registered_result(registered())
        self.assertEqual(result["checks"], [])
        self.assertEqual(result["footprint_status"], "passed")
        self.assertEqual(len(result["footprint"]), 44)
        self.assertEqual(sum(row["measured"] for row in result["footprint"]), 16)
        self.assertEqual(result["rejection_payloads_mib"], [64, 128])
        self.assertEqual(self.child(standalone())["status"], "measured")

    def test_rows_and_measurements(self):
        log = registered()
        for extra in ("SHFP: d3d11    CreateSharedHandle x1  truncated\n",
                      "SHFP: xapi     unregistered   +0 +0 1.00 - 16 untouched\n"):
            self.assertEqual(self.registered_result(log + extra)["footprint_status"], "failed")
        for prefix in ("SHFP: d3d12    CreateSharedHandle x1", "SHFP: resident bytes=",
                       "SHFP: reservation bytes1=", "SHFP: residency measured=",
                       "SHFP: pressure stage=before-child", "SHFP: PASS"):
            line = next(line for line in log.splitlines(True) if line.startswith(prefix))
            for replacement in ("", line * 2):
                with self.subTest(prefix=prefix, replacement=replacement):
                    out = self.registered_result(log.replace(line, replacement, 1))
                    self.assertEqual(out["footprint_status"], "failed")
        for old, new in (("d3d12    CreateSharedHandle x1", "xapi    CreateSharedHandle x1"),
                         ("1.00 1.00 16 ok", "1.00 - 16 untouched"),
                         ("1.00 - 16 untouched", "- - 16 untouched"),
                         ("16 untouched", "0 untouched"), ("16 ok", "17 ok"),
                         ("+1024 1.00 1.00 16 ok", "+2048 1.00 1.00 16 ok"),
                         ("+1024 1.00 1.00 16 ok", "+0 1.00 1.00 16 ok"),
                         ("16 ok", "16 COPIES"), ("16 ok", "16 RAM-DOUBLE"),
                         ("16 ok", "16 UNSHARED"), ("16 ok", "16 MEASURE-FAIL"),
                         ("resident bytes=1073741824", "resident bytes=-1"),
                         ("resident bytes=1073741824", "resident bytes=0"),
                         ("reservation bytes1=1073741824", "reservation bytes1=0"),
                         ("expected-rejection", "skip"), ("null=1", "null=0"),
                         ("0x80070057", "0x00000000"), ("0x80070057", "0x80004005"),
                         ("128 hr=", "64 hr="), ("used=55", "used=0")):
            with self.subTest(old=old, new=new):
                changed = log.replace(old, new, 1)
                self.assertNotEqual(log, changed)
                self.assertEqual(self.registered_result(changed)["footprint_status"], "failed")
        for errors in ("", ERROR, ERROR * 3, ERROR * 2 + "d3dmetal-native:err: unrelated\n"):
            self.assertEqual(self.registered_result(log, errors=errors)["footprint_status"], "failed")

    def test_preflight_and_init(self):
        for init in ((), ("before-init",)):
            log = WORKLOAD + pressure(*(["preflight"] * 3), *init)
            log += pressure(INIT[len(init)], used=61) + DEFER
            out = self.registered_result(log, 77, "")
            self.assertEqual((out["status"], out["footprint_status"]), ("SKIP", "incomplete"))
            self.assertEqual(out["footprint"], [])
        timeout = WORKLOAD + pressure("preflight", used=59) + DEFER
        self.assertEqual(self.registered_result(timeout, 77, "")["footprint_status"], "incomplete")
        self.assertEqual(self.child(timeout.replace(identity("-/-"), identity(X1)), 77)["status"],
                         "incomplete")
        noisy = registered().replace(pressure("preflight"), pressure("preflight", used=56), 1)
        self.assertEqual(self.registered_result(noisy)["footprint_status"], "failed")
        high = registered().replace(pressure("after-init"), pressure("after-init", used=61))
        self.assertEqual(self.registered_result(high)["footprint_status"], "failed")

    def test_classification(self):
        for change in ("n=4", "n=8", "n=32"):
            self.assertEqual(self.registered_result(registered().replace("n=16", change))
                             ["footprint_status"], "incomplete")
        for verdict, rc, status in (("blocked", 2, "blocked"), ("deferred", 77, "incomplete"),
                                    ("MEASURE-FAIL", 1, "failed")):
            log = registered().replace("untouched", verdict, 1).replace("SHFP: PASS", "")
            counter = "failed" if rc == 1 else verdict
            log = log.replace(counter + "=0", counter + "=1")
            self.assertEqual(self.registered_result(log, rc)["footprint_status"], status)
        self.assertEqual(_diagnostic_status(["incomplete"])[1], 77)
        self.assertEqual(_diagnostic_status(["incomplete", "blocked"])[1], 2)
        self.assertEqual(_diagnostic_status(["incomplete", "failed"])[1], 1)

    def test_matching_ratios(self):
        log = registered()
        row = "SHFP: d3d12    CreateSharedHandle x1   "
        log = log.replace(f"bytes2=2147483648 {identity(X1)}", f"bytes2=3221225472 {identity(X1)}")
        log = log.replace(row + "+1024 +1024 1.00 1.00 16 ok", row + "+1024 +1024 2.00 1.00 16 reserve2x")
        self.assertEqual(self.registered_result(log)["footprint_status"], "passed")
        log = log.replace(f"bytes=1073741824 {identity(X1)}", f"bytes=2147483648 {identity(X1)}")
        log = log.replace(row + "+1024 +1024 2.00 1.00 16 reserve2x", row + "+2048 +1024 2.00 2.00 16 ok")
        self.assertEqual(self.registered_result(log)["footprint_status"], "failed")

    def test_residency_requires_a_positive_delta(self):
        # A zero-byte result in the old logs was internally consistent, with
        # +0 MiB, a 0.00 ratio and a successful verdict. Change all three.
        log = registered()
        for key in sorted(RESIDENT):
            group, case = key.split("/")
            row = f"SHFP: {group}    {case}   "
            matching = log.replace(row + "+1024 +1024 1.00 1.00", row + "+0 +1024 1.00 0.00")
            for size in (0, -1, 16384):
                with self.subTest(key=key, size=size):
                    changed = matching.replace(f"resident bytes=1073741824 {identity(key)}\n",
                                               f"resident bytes={size} {identity(key)}\n")
                    out = self.registered_result(changed)
                    item = next(r for r in out["footprint"] if r["group"] == group and r["name"] == case)
                    self.assertEqual(item["resident_bytes"], size)
                    self.assertEqual(item["measured"], size > 0)
                    self.assertEqual(out["footprint_status"], "passed" if size > 0 else "failed")

    def test_standalone_protocol(self):
        valid = standalone()
        marker = "RESIDENT_BYTES 1073741824\n"
        for replacement in ("", marker * 2, marker + "RESIDENT_BYTES ?\n", "RESIDENT_BYTES 34",
                            "RESIDENT_BYTES 0\n", "RESIDENT_BYTES 000\n", "RESIDENT_BYTES -1\n",
                            "RESIDENT_BYTES 9223372036854775808\n"):
            self.assertEqual(self.child(valid.replace(marker, replacement))["status"], "failed")
        for rc in (1, -9, 2, 77):
            self.assertEqual(self.child(valid, rc)["status"], "failed")
        self.assertEqual(self.child(DEFER + valid)["status"], "failed")
        for key in ("d3d11/CreateSharedHandle x1", "d3d12/CreateSharedHandle x4"):
            self.assertEqual(self.child(standalone(key))["status"], "failed")

    def test_sampling_evidence(self):
        marker = "SHFP: sampling polls=4 repeats=0 stable=3\n"
        full = registered().replace("SHFP: resident ", marker + "SHFP: resident ")
        child = standalone().replace("RESIDENT_BYTES ", "framework warning\n" + marker + "RESIDENT_BYTES ")
        for good in (marker, "SHFP: sampling polls=32 repeats=28 stable=3\n"):
            self.assertEqual(self.registered_result(full.replace(marker, good)),
                             self.registered_result(registered()))
            self.assertEqual(self.child(child.replace(marker, good)), self.child(standalone()))
        for bad in (marker * 2, "SHFP: sampling\n", marker.replace("stable=3", "stable=0"),
                    marker.replace("polls=4", "polls=3"), marker.replace("polls=4", "polls=33"),
                    marker.replace("repeats=0", "repeats=1"), marker.replace("repeats=0", "repeats=-1"),
                    marker.replace("stable=3", "stable=3 trailing")):
            with self.subTest(bad=bad):
                self.assertEqual(self.registered_result(full.replace(marker, bad, 1))
                                 ["footprint_status"], "failed")
                self.assertEqual(self.child(child.replace(marker, bad))["status"], "failed")
        self.assertEqual(self.registered_result(full.replace(marker, "", 1))["footprint_status"], "failed")
        self.assertEqual(self.child(standalone() + marker)["status"], "failed")
        # Keep all counts intact but swap the two export records after their guards.
        x1 = f"SHFP: resident bytes=1073741824 {identity(X1)}"
        x4 = x1.replace("x1", "x4")
        swapped = full.replace(x1, "TEMP").replace(x4, x1).replace("TEMP", x4)
        self.assertEqual(self.registered_result(swapped)["footprint_status"], "failed")

    def test_raw_standalone_replay(self):
        records = {}
        build = {"resident_handles": records}
        def path(suffix):
            return self.path.with_name("run" + suffix)
        def replay():
            return _resident_statuses({"resident_handles_requested": True}, build, path)
        for n in (1, 4):
            case = f"CreateSharedHandle x{n}"
            raw = path(f"-resident-x{n}.txt")
            raw.write_text(standalone("d3d12/" + case))
            records[case] = resident_result(case, raw, 0)
        self.assertEqual(list(replay().values()), ["measured", "measured"])
        # Even when a cached "measured" result agrees with the raw bytes,
        # reject a nonpositive delta during both modern and historical replay.
        for case, record in records.items():
            raw = Path(record["evidence"])
            valid = raw.read_text()
            for size in (0, -1):
                with self.subTest(case=case, size=size):
                    raw.write_text(valid.replace("RESIDENT_BYTES 1073741824", f"RESIDENT_BYTES {size}"))
                    record["bytes"] = size
                    self.assertEqual(resident_result(case, raw, 0)["status"], "failed")
                    self.assertEqual(replay()[case], "failed")
                    self.assertEqual(_resident_statuses({}, build, path)[case], "failed")
            record["bytes"] = 1073741824
            raw.write_text(valid)
        path("-resident-x4.txt").write_text(standalone())
        self.assertIn("failed", replay().values())
        del records["CreateSharedHandle x4"]
        self.assertIn("failed", replay().values())


if __name__ == "__main__":
    unittest.main()
