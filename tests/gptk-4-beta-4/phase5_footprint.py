"""Phase 5A evidence policy shared by the live runner and offline comparison."""

from collections import Counter
import re


# Keep this contract independent of the C++ registrations. In particular, the
# same two CreateSharedHandle names mean different workloads in each API.
RESIDENT = {
    "d3d11/CreateTexture2D (control)", "d3d11/CreateTexture2D SHARED",
    "d3d11/CreateTexture2D KEYEDMUTEX", "d3d12/CreateCommittedResource buf (ctl)",
    "d3d12/CreateCommittedResource buf SHARED", "d3d12/CreateHeap +placed buf (control)",
    "d3d12/CreateHeap +placed buf SHARED", "d3d12/CreateHeap1 +placed buf SHARED",
    "d3d12/CreatePlacedResource1 SHARED", "d3d12/CreatePlacedResource2 SHARED",
    "d3d12/placed x4 same offset (alias)", "d3d12/CreateSharedHandle x1",
    "d3d12/CreateSharedHandle x4", "d3d12/OpenSharedHandle x1",
    "d3d12/OpenSharedHandle x4", "import/heap_from_fd +placed buf",
}
UNTOUCHED = {
    "d3d11/CreateTexture2D1 SHARED", "d3d11/CreateBuffer (control)",
    "d3d11/CreateBuffer SHARED", "d3d11/CreateTexture3D (control)",
    "d3d11/GetSharedHandle x1", "d3d11/CreateSharedHandle x1", "d3d11/CreateSharedHandle x4",
    "d3d11/OpenSharedResource x1", "d3d11/OpenSharedResource x4", "d3d11/OpenSharedResource1 x1",
    "d3d12/CreateCommittedResource tex (ctl)", "d3d12/CreateCommittedResource tex SHARED",
    "d3d12/CreateCommittedResource1 SHARED", "d3d12/CreateCommittedResource2 SHARED",
    "d3d12/CreateCommittedResource3 SHARED", "d3d12/CreateHeap only (control)",
    "d3d12/CreateHeap only SHARED", "d3d12/CreateHeap +placed tex (control)",
    "d3d12/CreateHeap +placed tex SHARED", "xapi/d3d11 tex -> d3d12 open",
    "xapi/d3d12 tex -> d3d11 open", "import/heap_from_fd only",
    "fence/d3d12 CreateFence (control)", "fence/d3d12 CreateFence SHARED",
    "fence/d3d12 CreateFence SHARED +export", "fence/d3d11 CreateFence (control)",
    "fence/d3d11 CreateFence SHARED",
}
REJECTION = "d3d11/CreateTexture3D SHARED"
EXPECTED = RESIDENT | UNTOUCHED | {REJECTION}
REJECTION_ERROR = "hooks: CreateTexture3D with a SHARED misc flag: only 2D textures can be shared"
WORKLOAD = (16, 64, 1.75, 1.60)
_HELD_BYTES = WORKLOAD[0] * WORKLOAD[1] * (1 << 20)
_ROW = re.compile(
    r"^SHFP: +(\S+) +(.+?) +([+-]\d+) +([+-]\d+) +(-|-?\d+\.\d+) +(-|-?\d+\.\d+)"
    r" +(-?\d+) +(\S+)(?: +— (.*))?$", re.M)
_PRESSURE = re.compile(
    r"^SHFP: pressure stage=(\S+) used=(\d+) total=(\d+) percent=(\d+\.\d+) "
    r"group=(\S+) case=(.+)$", re.M)
_SAMPLING = re.compile(r"SHFP: sampling polls=([0-9]{1,2}) repeats=([0-9]{1,2}) stable=3")


def _check_sampling(log, owner, checks):
    """A sampling line belongs between its resident guard and its byte result."""
    markers = len(re.findall(r"SHFP:[ \t]*sampling", log))
    if not markers:
        return  # Historical logs predate the sampler diagnostics.
    # Framework diagnostics can interleave with the standalone child's output.
    lines = [s for s in log.splitlines() if s.startswith(("SHFP:", "RESIDENT_BYTES"))]
    results = 0
    for i, line in enumerate(lines):
        if not line.startswith(("SHFP: resident ", "RESIDENT_BYTES ")):
            continue
        results += 1
        guard = _PRESSURE.fullmatch(lines[i - 2]) if i >= 2 else None
        sample = _SAMPLING.fullmatch(lines[i - 1]) if i else None
        if not guard or guard[1] != "resident" or not sample:
            checks.append("Missing or malformed residency sampling evidence")
            continue
        key = guard[5] + "/" + guard[6]
        if owner == "-/-":
            matched = line.endswith(f" group={guard[5]} case={guard[6]}")
        else:
            matched = key == owner and line.startswith("RESIDENT_BYTES ")
        polls, repeats = map(int, sample.groups())
        if not matched or not 4 <= polls <= 32 or repeats > polls - 4:
            checks.append("Invalid residency sampling evidence for " + key)
    if markers != results:
        checks.append("Missing or duplicate residency sampling records")


def _conditions(log, out, owner):
    """Validate evidence common to a standalone process and a registered parent."""
    checks = out["checks"]
    _check_sampling(log, owner, checks)
    workload = re.findall(r"^SHFP: workload n=(\d+) payload_mib=(\d+) max=(\d+\.\d+) "
                          r"max_resident=(\d+\.\d+)$", log, re.M)
    scaled = "scaling N to " in log
    if len(workload) != 1 or log.count("SHFP: workload ") != 1:
        checks.append("Missing, malformed or duplicate workload")
    else:
        n, payload, maximum, resident = workload[0]
        values = int(n), int(payload), float(maximum), float(resident)
        out["workload"] = dict(zip(("n", "payload_mib", "max", "max_resident"), values))
        scaled |= values != WORKLOAD
    samples = out["pressure_samples"] = []
    stages = {}
    quiet = 0
    total = None
    for stage, used, ram, percent, group, name in _PRESSURE.findall(log):
        key = group + "/" + name
        used, ram = int(used), int(ram)
        if total is None:
            total = ram
        if not 0 < used <= ram or ram != total or abs(100 * used / ram - float(percent)) > .00501:
            checks.append("Invalid host memory counters")
        if stage == "preflight":
            if key != owner or stages:
                checks.append("Unexpected preflight identity or order")
            quiet = quiet + 1 if used * 100 <= ram * 55 else 0
        else:
            stages.setdefault(key, []).append(stage)
            if used * 100 > ram * 60 and out["exit_code"] == 0:
                checks.append("Hard memory guard exceeded")
        samples.append(dict(stage=stage, used=used, total=ram, percent=float(percent),
                            group=group, name=name))
    if not samples or len(samples) != log.count("SHFP: pressure "):
        checks.append("Missing or malformed pressure samples")
    if (stages or out["exit_code"] == 0) and quiet < 3:
        checks.append("Missing three consecutive preflight samples at or below 55%")
    return stages, scaled


_INIT = ["before-init", "after-init"]
_CHILD = _INIT + ["resident"]
_RESERVE = ["reserve-1", "reserve-2"]


def valid_resident_bytes(value):
    """Only a positive rise after GPU writes constitutes residency evidence."""
    return type(value) is int and 0 < value < 2**63


def resident_result(case, path, rc):
    """Do not accept a valid line alongside a second malformed result or a failed exit."""
    log = path.read_text()
    owner = "d3d12/" + case
    out = dict(exit_code=rc, evidence=str(path), checks=[], bytes=None)
    stages, scaled = _conditions(log, out, owner)
    checks = out["checks"]
    if case not in ("CreateSharedHandle x1", "CreateSharedHandle x4"):
        checks.append("Unexpected standalone export")
    if "d3dmetal-native:err:" in log:
        checks.append("Unexpected wrapper error")
    if rc in (2, 77) and "RESIDENT_BYTES" not in log:
        if rc == 77 and "SHFP: INCOMPLETE" not in log:
            checks.append("Missing deferral reason")
        if stages and (set(stages) != {owner} or stages[owner] != _CHILD[:len(stages[owner])]):
            checks.append("Invalid partial child pressure evidence")
        out["status"] = "failed" if checks else ("blocked" if rc == 2 else "incomplete")
        return out
    if stages != {owner: _CHILD}:
        checks.append("Invalid standalone pressure evidence or child identity")
    value = re.search(r"^RESIDENT_BYTES ([0-9]{1,19})\n", log, re.M)
    if not value or log.count("RESIDENT_BYTES") != 1 or not valid_resident_bytes(int(value[1])):
        checks.append("Expected one positive signed 64-bit resident byte count")
    if rc or "SHFP: INCOMPLETE" in log or "SHFP: FAIL" in log:
        checks.append(f"Resident child exit {rc}")
    out["status"] = "failed" if checks else ("incomplete" if scaled else "measured")
    if scaled:
        checks.append("Unexpected footprint workload or thresholds")
    if out["status"] == "measured":
        out["bytes"] = int(value[1])
    return out


def _records(log, label, pattern, allowed, checks):
    """One exact byte record per API and case. Never overwrite a duplicate."""
    entries = re.findall(r"^SHFP: " + label + " " + pattern + r" group=(\S+) case=(.+)$", log, re.M)
    if len(entries) != log.count("SHFP: " + label + " "):
        checks.append("Malformed footprint " + label)
    result = {}
    for *values, group, name in entries:
        key = group + "/" + name
        if key not in allowed or key in result:
            checks.append(f"Unexpected or duplicate {label} for {key}")
            continue
        numbers = [int(v) for v in values]
        if any(not -(2**63) <= x < 2**63 for x in numbers):
            checks.append(f"Invalid {label} byte count for {key}")
        result[key] = numbers
    return result


def _verify_bytes(key, reserved, resident, ratio, shm, objects, verdict, reservations, residents, checks):
    """Recompute the ratios from the exact byte records before trusting a verdict."""
    group, name = key.split("/", 1)
    shared = not name.endswith(("(control)", "(ctl)"))
    if not 0 <= int(objects) <= WORKLOAD[0] or (shared and int(objects) != WORKLOAD[0]):
        checks.append("Missing or duplicate shared backing " + key)
    if group == "fence" or key not in reservations or reserved == "-":
        return
    # Placed textures need a double-size heap; all touched cases use the
    # unpadded payload. Fences have constant payload and no slope.
    expected = _HELD_BYTES * (2 if name.startswith("CreateHeap +placed tex") else 1)
    if (shared and int(shm) <= 0) or int(shm) > (expected >> 20) + WORKLOAD[1] / 2:
        checks.append("Invalid shared backing size " + key)
    a, b = reservations[key]
    slope = (b - a) / expected
    if abs(slope - float(reserved)) > .00501:
        checks.append("Reservation bytes disagree with table " + key)
    if key in residents and ratio != "-":
        size = residents[key][0]
        if abs(size / (1 << 20) - int(resident)) > .5 or abs(size / expected - float(ratio)) > .00501:
            checks.append("Resident bytes disagree with table " + key)
        # Match the original corroboration rule. The 1.75 threshold reports a
        # reservation alone, while a 1.60 resident spike needs a 1.60 slope.
        if size / expected >= WORKLOAD[3]:
            expected_verdict = "pool" if not shared else ("RAM-DOUBLE" if slope >= WORKLOAD[3] else "noisy")
        else:
            expected_verdict = "reserve2x" if shared and slope >= WORKLOAD[2] else "ok"
        if verdict != expected_verdict:
            checks.append("Incorrect resident verdict " + key)


def footprint(log, out):
    """Check the table against independent per-case evidence, retaining Meson's result."""
    checks, rc = out["checks"], out["exit_code"]
    rows = out["footprint"] = []
    stages, scaled = _conditions(log, out, "-/-")
    reservations = _records(log, "reservation", r"bytes1=(-?[0-9]{1,19}) bytes2=(-?[0-9]{1,19})",
                            EXPECTED - {REJECTION}, checks)
    residents = _records(log, "resident", r"bytes=(-?[0-9]{1,19})", RESIDENT, checks)
    for key, (size,) in residents.items():
        if not valid_resident_bytes(size):
            checks.append(f"Invalid resident byte count for {key}: {size}")
    errors = re.findall(r"^d3dmetal-native:err: (.*)$", log, re.M)
    rejected = re.findall(r"^SHFP: rejection payload_mib=(\d+) hr=0x80070057 null=1$", log, re.M)
    payload = out.get("workload", {}).get("payload_mib", 64)
    if (rejected != [str(payload), str(2 * payload)][:len(rejected)] or
            len(rejected) != log.count("SHFP: rejection ") or
            errors != [REJECTION_ERROR] * len(rejected) or len(errors) != log.count("d3dmetal-native:err:")):
        checks.append("Invalid shared 3D rejection or wrapper diagnostic")
    out["rejection_payloads_mib"] = [int(v) for v in rejected]

    seen = set()
    for line in log.splitlines():
        if re.match(r"^SHFP: +(d3d11|d3d12|xapi|import|fence) +", line) and not _ROW.fullmatch(line):
            checks.append("Malformed footprint row")
    for group, name, resident, shm, reserved, ratio, objects, verdict, raw_note in _ROW.findall(log):
        key = group + "/" + name
        if key not in EXPECTED or key in seen:
            checks.append("Unexpected or duplicate footprint row " + key)
        seen.add(key)
        expected = key in RESIDENT
        # Preserve even an invalid raw delta when reviewing old logs, but do
        # not count it toward coverage. The displayed MiB and ratio are rounded.
        size = residents[key][0] if key in residents else None
        measured = valid_resident_bytes(size) and ratio != "-"
        note = ""
        if verdict in {"deferred", "blocked", "skip"}:
            note = ("host memory pressure" if verdict == "deferred" or "pressure" in raw_note
                    else "capability unavailable")
            out["skips"].append(f"{key} {verdict} ({note})")
        elif raw_note:
            note = "see local log"
        if verdict in {"deferred", "blocked"}:
            if key in residents or ratio != "-":
                checks.append("Unexpected resident result " + key)
        elif key == REJECTION:
            if (verdict != "expected-rejection" or len(rejected) != 2 or int(resident) or int(shm) or
                    reserved != "-" or ratio != "-" or int(objects) != 0):
                checks.append("Expected E_INVALIDARG and null at both texture sizes")
        elif verdict in {"MEASURE-FAIL", "COPIES", "UNSHARED", "RAM-DOUBLE", "skip"}:
            checks.append(f"{key} {verdict}")
        else:
            if key not in reservations or (reserved == "-" and group != "fence"):
                checks.append("Missing reservation evidence " + key)
            if expected:
                if verdict not in {"ok", "pool", "noisy", "reserve2x"} or not measured:
                    checks.append("Invalid or missing resident measurement " + key)
            elif verdict != "untouched" or ratio != "-" or int(resident):
                checks.append("Invalid untouched row " + key)
            if not scaled:
                _verify_bytes(key, reserved, resident, ratio, shm, objects, verdict, reservations,
                              residents, checks)
        required = _RESERVE + (["before-child"] + _CHILD if expected else [])
        if verdict not in {"deferred", "blocked", "MEASURE-FAIL", "skip"} and stages.get(key) != required:
            checks.append("Invalid pressure evidence " + key)
        rows.append(dict(group=group, name=name, verdict=verdict, note=note,
                         expects_resident=expected, measured=measured,
                         resident_bytes=size,
                         reservation_bytes=reservations.get(key),
                         resident_mib=int(resident) if measured else None,
                         shm_mib=int(shm), objects=int(objects),
                         reserved_ratio=None if reserved == "-" else float(reserved),
                         resident_ratio=float(ratio) if measured else None))

    counts = Counter(row["verdict"] for row in rows)
    count = sum(row["measured"] for row in rows)
    details = ", ".join(f"{k}={v}" for k, v in sorted(counts.items())) or "no case rows"
    out["diagnostics"].append(f"Footprint {count}/16 measured, {details}")
    # A preflight deferral never reaches the table. It is not evidence of
    # 44 skipped or failed creates. Preserve the absence of measurements.
    early = rc == 77 and not rows and "SHFP: INCOMPLETE" in log
    if early:
        if (set(stages) - {"-/-"} or stages.get("-/-", []) not in ([], _INIT[:1], _INIT) or
                reservations or residents or rejected):
            checks.append("Invalid evidence for early pressure deferral")
    else:
        if seen != EXPECTED or len(rows) != 44:
            checks.append(f"Footprint has {len(seen)}/44 unique rows, missing {sorted(EXPECTED - seen)}")
        if stages.get("-/-") != _INIT or set(stages) - EXPECTED - {"-/-"}:
            checks.append("Invalid footprint initialization or unexpected guard identity")
        summary = (f"SHFP: residency measured={count} deferred={counts['deferred']} "
                   f"failed={counts['MEASURE-FAIL']} blocked={counts['blocked']}")
        if log.count("SHFP: residency ") != 1 or summary not in log.splitlines():
            checks.append("Missing or inconsistent footprint summary")
        if rc == 0 and (count != 16 or set(residents) != RESIDENT):
            checks.append(f"Footprint has {count}/16 resident measurements")
    if rc == 0:
        if (out["status"] != "OK" or log.splitlines().count("SHFP: PASS") != 1 or
                "SHFP: INCOMPLETE" in log or "SHFP: FAIL" in log or counts["deferred"] or counts["blocked"]):
            checks.append("Invalid footprint pass")
    elif rc not in (2, 77) or "SHFP: PASS" in log:
        checks.append(f"Footprint exit {rc}")
    if checks:
        status = "failed"
    elif rc == 2 or counts["blocked"]:
        status = "blocked"
    elif rc == 77 or scaled:
        status = "incomplete"
    else:
        status = "passed"
    if scaled:
        checks.append("Unexpected footprint workload or thresholds")
    if status != "passed":
        checks.append("Footprint " + status)
    out["footprint_status"] = status
