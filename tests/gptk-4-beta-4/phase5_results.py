"""Extract a local Phase 5 evidence summary from Meson's JSON Lines test log.

Keep the Meson outcome separate from coverage. Only return known labels, test
data and counts. Meson includes the entire environment and commands in its log.
"""

import hashlib
import json
import re
import struct
from pathlib import Path

from phase5_footprint import REJECTION_ERROR, footprint as _footprint


_TRACE = {
    "smoke", "smoke-retry", "device", "device-combined", "d3d12-heap-address",
    "d3d12-aggregate-direct", "d3d12-aggregate-wrapped",
}
_FLAGS = "device flags: EnableWriteBufferImmediate=present, UseInternalHeaps=present"
_ALLOCATION = "CreateAllocationInterface(requested=3, supplied=2)"
_ALLOC_WARN = "CreateAllocationInterface requested version 3 is newer than supplied version 2"
_SWAP_WARN = "CreateSwapchainInterface requested version 4 is newer than supplied version 3"
_NO_HANDSHAKE_LOG = {"abi-check", "dxil-container-bounds", "shadow-heap-forward",
                     "event-api", "shared-footprint"}  # footprint logs errors only
_TWO_PROCESSES = {"shared-compute-triangle", "shared-texture", "fence-xapi-d11d12",
                  "fence-xapi-d12d11", "fence-gpuwait", "keyed-mutex"}
_SPARSE = (
    "budget-caps-chunks", "spread-by-footprint", "budget-grows", "cap-is-hard",
    "pool-tightens-bound", "density-tightens-bound", "aliasing-drops-pool",
    "reuse-freed-space", "outsized-resource", "heals-chunk-size",
)
# The sizing parent re-execs each case. A case header alone does not show
# that the child reached all the assertions.
_SIZING_CHECKS = (9, 6, 9, 6, 5, 4, 5, 5, 5, 4)

# Expected errors belong only to the tests exercising those negative paths.
# Keep messages out of the summary, since they can include paths and handles.
_EXPECTED_ERRORS = {
    "shared-footprint": (REJECTION_ERROR,),
    "smoke-retry": ("framework_path '/dev/null/D3DMetal'", "D3DMetal.framework not found"),
    "shared-contract": ("share: MTLPixelFormat ", "share: import geometry out of range",
                        "share: import stride ", "share: import needs ",
                        "hooks: CreateTexture2D MISC_SHARED",
                        "hooks: CreateTexture3D with a SHARED misc flag",
                        "hooks: D3D11 texture import did not route"),
    "error-paths": ("share: import geometry out of range", "share: import needs ",
                    "hooks: D3D11 texture import did not route"),
    "heap-import": ("hooks: heap import ", "hooks: non-buffer placed on an imported heap",
                    "hooks: placed buffer [65536, +1048576) exceeds heap size"),
    "heap-placed": ("hooks: CreateSharedHandle on a SHARED 1D/3D resource",
                    "hooks: UpdateTileMappings with a SHARED/imported heap"),
    "sparse-sizing": ("sparse: UpdateTileMappings REUSE_SINGLE_TILE",
                      "sparse: a SINGLE 4096x4096 reserved resource"),
}


_PACKED = {
    # DXGI format number, input word, expected RGBA, expected stores
    "B5G6R5": ("85", "0xf800", "1 0 0 1", "0xf800 0x001f"),
    "B5G5R5A1": ("86", "0x7c00", "1 0 0 0", "0xfc00 0x001f"),
    "B4G4R4A4": ("115", "0x0f00", "1 0 0 0", "0xff00 0x000f"),
}
_ATOMIC = {"typed add": "0x4000000040", "typed max": "0x8000000000",
           "groupshared": "0x4000000040", "raw": "0x4000000040"}


def _atomic(log, out):
    caps = re.findall(r"^A64: host AtomicInt64OnTypedResource=([01]) OnGroupShared=([01])$", log, re.M)
    if len(caps) == 1:
        out["atomic_capabilities"] = dict(typed=caps[0][0] == "1", groupshared=caps[0][1] == "1")
    else:
        out["checks"].append("Missing or duplicate OPTIONS9 capability report")
    lines = re.findall(r"^A64: typed add=.*$", log, re.M)
    values = re.findall(r"(typed add|typed max|groupshared|raw)=(0x[0-9a-f]+)", "\n".join(lines))
    out["readbacks"] = dict(values)
    out["expected_readbacks"] = _ATOMIC
    if len(lines) != 1 or values != list(_ATOMIC.items()):
        out["checks"].append("Expected four correct Atomic64 words")
    # The original prints one shared expectation for groupshared and raw.
    targets = [_ATOMIC[key] for key in ("typed add", "typed max", "raw")]
    if re.findall(r"\(want (0x[0-9a-f]+)\)", "\n".join(lines)) != targets:
        out["checks"].append("Missing or changed original Atomic64 expectations")
    out["completed"] = (re.findall(r"^A64: fence=.*$", log, re.M) ==
                        ["A64: fence=1 completed=1 removed=0x00000000"] and
                        log.count("CreateComputePipelineState(int64 atomics cs_6_6): OK") == 1)


def _packed(log, out):
    advertised = re.findall(
        r"^PACKEDUAV: (B[0-9GRA]+) +advertised UAV=([01]) load=([01]) store=([01])$", log, re.M)
    out["typed_uav"] = {
        fmt: dict(uav=u == "1", load=l == "1", store=s == "1") for fmt, u, l, s in advertised
    }
    if [row[0] for row in advertised] != list(_PACKED):
        out["checks"].append("Missing, duplicate or reordered packed capability reports")
    out["completed"] = re.findall(r"^PACKED: removed=.*$", log, re.M) == ["PACKED: removed=00000000"]
    # Only keep the printed numeric values and verdicts, including mismatches.
    pattern = re.compile(
        r"^PACKEDUAV: (B[0-9GRA]+) +load (0x[0-9a-f]+) -> \(([0-9.e+ naif-]+)\), "
        r"store -> (0x[0-9a-f]+ 0x[0-9a-f]+) \(want (0x[0-9a-f]+ 0x[0-9a-f]+)\) (OK|MISMATCH)$",
        re.M)
    rows = list(pattern.finditer(log))
    out["readbacks"] = [row[0] for row in rows]
    if [row[1] for row in rows] != list(_PACKED):
        out["checks"].append("Expected exactly one readback per original packed format")
    for row in rows:
        fmt, source, load, store, want, verdict = row.groups()
        if fmt not in _PACKED:
            continue
        _, word, rgba, words = _PACKED[fmt]
        if (source, load, store, want, verdict) != (word, rgba, words, words, "OK"):
            out["checks"].append(fmt + " packed input, load, stores or verdict incorrect")
        if verdict == "MISMATCH":
            out["diagnostics"].append(fmt + " load or store mismatch")


def _format_capabilities(name, log, out):
    # These independent reports postdate the original confirmation log.
    if name == "format-caps":
        support = re.findall(r"^FORMAT_SUPPORT2: R32_UINT=(0x[0-9a-f]+) BC3_UNORM=(0x[0-9a-f]+)$",
                             log, re.M)
        if len(support) == 1:
            out["format_support2"] = dict(R32_UINT=support[0][0], BC3_UNORM=support[0][1])
        else:
            out["checks"].append("Missing or duplicate FORMAT_SUPPORT2")
        rows = re.findall(r"^PACKEDCAPS: format=(\d+) direct=([0-9a-f]{8}) "
                          r"support=([0-9a-f]{8}) support2=([0-9a-f]{8})$", log, re.M)
        if [r[0] for r in rows] != [v[0] for v in _PACKED.values()] or log.count("PACKEDCAPS:") != 3:
            return
        masks = [row[1:] for row in rows]
    else:
        masks = re.findall(r"^PACKED: caps=00000000/([0-9a-f]{8}),00000000/([0-9a-f]{8}),"
                           r"00000000/([0-9a-f]{8})$", log, re.M)
        if len(masks) != 3 or log.count("PACKED: caps=") != 3:
            return
    out["format_capabilities"] = {
        fmt: dict(direct=a, support=b, support2=c) for fmt, (a, b, c) in zip(_PACKED, masks)
    }
    for fmt, (direct, feature, extra) in zip(_PACKED, masks):
        first, second = int(direct, 16), int(extra, 16)
        bits = dict(uav=bool(first & 0x02000000), load=bool(second & 0x40), store=bool(second & 0x80))
        b5 = fmt != "B4G4R4A4"
        if (direct != feature or not first & 0x200 or bool(first & 0x4000) != b5 or
                any(value != b5 for value in bits.values()) or
                (name == "packed-uav" and out["typed_uav"].get(fmt) != bits)):
            out["checks"].append(fmt + " inconsistent sampling, render or typed UAV support")


def check_remediation(tests):
    """Require new evidence on each full candidate, independently of its Meson outcome."""
    here = Path(__file__).parent
    atomic = tests["d3d12-atomic64"]
    packed = tests["packed-uav"]
    caps = tests["format-caps"]
    churn = tests["lifecycle-churn"]
    original = json.loads((here / "atomic64/reference/inputs.json").read_text())["inputs"]["A12.cso"]
    dxbc = hashlib.sha256((here / "packed/dxbc/original.cso").read_bytes()).hexdigest()
    for result, digest in ((atomic, original), (packed, dxbc)):
        if result.get("shader_sha256") != digest:
            result["checks"].append("Original shader digest missing or changed")
        if not result.get("completed"):
            result["checks"].append("Missing successful completion or device status")
    if not caps.get("format_capabilities"):
        caps["checks"].append("Missing complete packed format queries")
    if (not packed.get("format_capabilities") or
            packed["format_capabilities"] != caps.get("format_capabilities")):
        packed["checks"].append("Packed capability reports missing or inconsistent between tests")
    if not churn.get("fd_growth_by_kind"):
        churn["checks"].append("Missing required per-kind lifecycle breakdown")


def _lifecycle(log, checks, shared):
    data = {}
    patterns = {
        "baseline": r"CHURN: baseline fds=(\d+) footprint=(\d+) MiB",
        "after": r"CHURN: after 200 D3D11 \+ 100 D3D12 iterations: fds=(\d+) footprint=(\d+) MiB",
        "growth": r"CHURN-GROWTH fds=(-?\d+) mem_mib=(-?\d+)",
    }
    if shared:
        patterns["control_growth"] = r"CHURN: control growth fds=(-?\d+) mem=(-?\d+) MiB"
        data["queues_alive"] = log.count("CHURN: GPU queues still executing after the churn: OK") == 1
        if not data["queues_alive"]:
            checks.append("Missing post-churn queue liveness")
    for key, pattern in patterns.items():
        matches = re.findall("^" + pattern + "$", log, re.M)
        if len(matches) != 1:
            checks.append("Missing or duplicate lifecycle " + key)
            continue
        fds, mem = map(int, matches[0])
        data[key] = dict(fds=fds, mem_mib=mem)
        if key in ("baseline", "after") and (fds == 0 or mem == 0):
            checks.append("Unavailable lifecycle counters")
    if patterns.keys() <= data.keys():
        data["iterations"] = dict(d3d11=200, d3d12=100)
        growth = data["growth"]
        if any(data["after"][k] - data["baseline"][k] != growth[k] for k in growth):
            checks.append("Inconsistent lifecycle growth")
        if shared:
            limits = data["limits"] = dict(fds=32, mem_mib=data["control_growth"]["mem_mib"] + 128)
            if any(growth[k] > limits[k] for k in limits):
                checks.append("Lifecycle growth exceeds aggregate budget")
    return data


def _breakdown(log, out):
    expected = {"D3D11 shared texture": 200, "D3D11 shared buffer": 200, "D3D11 shared fence": 200,
                "D3D12 shared texture": 100, "D3D12 shared fence": 100}
    rows = re.findall(r"^CHURN-KIND (D3D1[12] shared \w+) +(\d+) iterations: fds ([+-]\d+) "
                      r"\(-?\d+\.\d+/iter, budget (\d+)\) (ok|OVER)$", log, re.M)
    out["fd_growth_by_kind"] = {k: int(v) for k, _, v, _, _ in rows}
    if (len(rows) != len(expected) or log.count("CHURN-KIND ") != len(expected) or
            {k: int(n) for k, n, *_ in rows} != expected or
            any(int(b) != int(n) // 4 or int(v) > int(b) or status != "ok"
                for _, n, v, b, status in rows)):
        out["checks"].append("Expected all five lifecycle cases within original descriptor budgets")


def _standalone(name, log, exit_code):
    out = dict(exit_code=exit_code, diagnostics=[], checks=[], skips=[],
               status="OK" if exit_code == 0 else "FAIL")
    _diagnostics(name, log, out)
    _evidence(name, log, out)
    if exit_code != 0:
        out["checks"].append(f"{name} exited {exit_code}")
    return out


def atomic_control(log, exit_code):
    """Replay the wrapped A05 32-bit atomic control and its extended D3D12 queries."""
    out = _standalone("atomic-control", log, exit_code)
    checks = out["checks"]

    def one(pattern):
        values = re.findall("^A64: " + pattern + "$", log, re.M)
        if len(values) != 1:
            checks.append("Missing or duplicate A05 " + pattern.split()[0])
            return None
        return values[0]

    caps = out["atomic_capabilities"] = {}
    caps["shader_model"] = one(r"SHADER_MODEL request=0x6a hr=0x00000000 highest=(0x[0-9a-f]+)")
    for key, pattern in (("Int64ShaderOps", r"OPTIONS1 hr=0x00000000 Int64ShaderOps=([01])"),
                         ("heap", r"OPTIONS11 hr=0x00000000 heap=([01])")):
        value = one(pattern)
        if value is not None:
            caps[key] = value == "1"
    options = one(r"OPTIONS9 hr=0x00000000 typed=([01]) group=([01])")
    if options:
        caps.update(typed=options[0] == "1", groupshared=options[1] == "1")
    if caps != dict(shader_model="0x68", Int64ShaderOps=True, typed=False, groupshared=False, heap=False):
        checks.append("A05 capability reports differ from the verified beta 4 configuration")
    extra = one(r"OPTIONS9 meshStats=(\d+) fullRange=(\d+) derivatives=(\d+) waveMMA=(\d+)")
    if extra:
        out["other_options9"] = dict(zip(("meshStats", "fullRange", "derivatives", "waveMMA"), map(int, extra)))
        if extra != ("1", "1", "0", "0"):
            checks.append("Unrelated OPTIONS9 fields changed")
    keys = ("EnableWriteBufferImmediate", "UseInternalHeaps", "Support64BitAtomics", "Metal4Supported")
    flags = one(" ".join(k + r"=(-?\d+)" for k in keys) + r" \(-1 absent\)")
    if flags:
        out["device_flags"] = dict(zip(keys, map(int, flags)))
        if flags != ("1", "0", "1", "1"):
            checks.append("Unexpected A05 device flags")
    for method in ("D3D12CreateDevice", "CheckFeatureSupport", "CreateComputePipelineState"):
        one(method + r" image=.+/libd3dmetal-native\.dylib")
    one(r"Dispatch image=.+/D3DMetal\.framework/Versions/A/D3DMetal")
    one("A05 profile=cs_6_6 mode=wrapper u0=table u1,u2=root size=minimal")
    one("pipeline=1 hr=0x00000000 object=1")
    one("fence=1 completed=1 removed=0x00000000")
    one("markers=0x12345678,0x9abcdef0")
    one("PASS")
    if log.count(_ALLOCATION) != 1 or log.count("GFXT_Initialize (host version=5)") != 1:
        checks.append("Missing A05 host or allocation negotiation")
    seeds = (0x100, 0x200, 0x300, 0x400)
    expected = (0x100, 0x200, 0x9abcdef012345678, 0x400 + 64)
    out["shader_sha256"] = one(r"shader bytes=3240 sha256=([0-9a-f]{64})")
    out["input_sha256"] = one(r"input bytes=32 sha256=([0-9a-f]{64})")
    shader = Path(__file__).parent / "atomic64/A05.cso"
    if (out["shader_sha256"] != hashlib.sha256(shader.read_bytes()).hexdigest() or
            out["input_sha256"] != hashlib.sha256(struct.pack("<4Q", *seeds)).hexdigest()):
        checks.append("Changed A05 shader or input")
    words = re.findall(r"^A64: word=(\d+) seed=(0x[0-9a-f]+) want=(0x[0-9a-f]+) actual=(0x[0-9a-f]+)$",
                       log, re.M)
    out["readbacks"] = [row[3] for row in words]
    out["expected_readbacks"] = list(map(hex, expected))
    if words != [(str(i), hex(seeds[i]), hex(w), hex(w)) for i, w in enumerate(expected)]:
        checks.append("Expected four correct A05 control words")
    return out


def unshared_churn(log, exit_code):
    """Replay the separate unshared process. It has no PASS line or per-kind loop."""
    out = _standalone("unshared-churn", log, exit_code)
    out.update(_lifecycle(log, out["checks"], shared=False))
    if (log.count("CHURN: control mode — no SHARED flags") != 1 or
            "CHURN-KIND" in log or "CHURN: control growth" in log):
        out["checks"].append("Expected successful unshared control only")
    return out


def _diagnostics(name, log, out):
    diag, checks, skips = out["diagnostics"], out["checks"], out["skips"]
    counts = out["diagnostic_counts"] = {}
    for label, token in (
        ("Allocation requested 3 supplied 2", _ALLOC_WARN),
        ("Swapchain requested 4 supplied 3", _SWAP_WARN),
        ("Apple Neural Engine code 26", "com.apple.appleneuralengine Code=26"),
        ("CoreAnalytics context leak diagnostic", "Context leak detected, CoreAnalytics returned false"),
        ("Executable memory requests", "trace: makeExecutable("),
        ("Host Present callbacks", "trace: Present("),
        ("Drawable requests", "trace: GetDrawableForHWND("),
        ("Both private flags present", _FLAGS),
        ("WriteBufferImmediate forced on", "forced D3DMetal EnableWriteBufferImmediate on"),
        ("Producer buffer substitutions", "share: substituted producer buffer"),
        ("Consumer buffer substitutions", "share: substituted consumer buffer"),
        ("Consumer buffer cache hits", "share: consumer buffer reuses cached impostor"),
        ("Producer texture substitutions", "share: substituted producer texture"),
        ("Consumer texture substitutions", "share: substituted consumer texture"),
        ("Armed create missed every hooked Metal selector", "armed create reached NONE"),
        ("Metal substitution bypassed", "did not route through the Metal swizzle"),
        ("Framework shared-buffer warning", "Unsupported: D3D12_HEAP_FLAG_SHARED on a buffer"),
        ("Framework D3D11 shared-buffer warning", "Unsupported: Shared buffer, creating it unshared"),
        ("Framework initial-data texture warning", "Unsupported: Shared texture with initial data"),
        ("Framework shared-fence warning", "Unsupported: D3D12_FENCE_FLAG_SHARED"),
        ("Metal compute-function assertion", "computeFunction must not be nil"),
        ("Atomic64 incorrect values", "64-bit atomics produced wrong values"),
        ("D3D11 imported buffer read zero", "read 0x00000000 via imported handle -> MISMATCH"),
        ("Readback mismatch", "MISMATCH"),
        ("Wrapper warnings", "d3dmetal-native:warn:"),
        ("Wrapper errors", "d3dmetal-native:err:"),
    ):
        count = log.count(token)
        if count:
            counts[label] = count
            diag.append(f"{label} ×{count}")
    # Negative tests intentionally provoke loader, import and validation errors.
    if name == "smoke-retry" and "framework_path '/dev/null/D3DMetal'" in log:
        diag.append("Expected missing-path rejection")
    if name == "dxil-container-probe" and "H verdict: matching is NAME-based" in log:
        diag.append("Wrong-name negative control produced a no-op pipeline")
    if name == "heap-import" and "validation refusals ok" in log:
        diag.append("Expected invalid heap imports rejected")
    if name == "heap-placed" and "3D placement created unshared, export refused" in log:
        diag.append("Expected 3D export rejection")
    if name == "heap-placed" and "the mappings are DROPPED" in log:
        diag.append("Synthetic heap tile pool unsupported, mappings dropped")
    if name == "sparse-sizing" and "REUSE_SINGLE_TILE" in log:
        diag.append("Sparse aliasing and oversize controls exercised")
    if name in ("packed-uav", "d3d12-atomic64"):
        tag = "A64: shader" if name == "d3d12-atomic64" else "PACKED: original"
        hashes = re.findall("^" + tag + r" bytes=\d+ sha256=([0-9a-f]{64})$", log, re.M)
        if len(hashes) == 1:
            out["shader_sha256"] = hashes[0]
    if name == "d3d12-atomic64":
        _atomic(log, out)
    if name == "packed-uav":
        _packed(log, out)
    if name in ("packed-uav", "format-caps"):
        _format_capabilities(name, log, out)
    if name == "packed-sample":
        out["readbacks"] = re.findall(
            r"^PACKEDSAMPLE: B[0-9GRA]+ +texel 0x[0-9a-f]+ -> rgba [0-9a-f ]+"
            r"\(want [0-9a-f ]+\) (?:OK|MISMATCH)$", log, re.M)
    if name == "packed-rt":
        out["readbacks"] = re.findall(r"^PACKEDRT: B[0-9GRA]+ +pixel=0x[0-9a-f]+", log, re.M)
    if name == "rgb9e5-uav":
        support = re.findall(r"^RGB9E5UAV: support (0x[0-9a-f]+) \(want 0x[0-9a-f]+\) "
                             r"support2 (0x[0-9a-f]+) \(want 0x[0-9a-f]+\) OK$", log, re.M)
        if len(support) == 1:
            out["format_capabilities"] = dict(support=support[0][0], support2=support[0][1])
        else:
            checks.append("Missing successful RGB9E5 capability report")
        out["readbacks"] = re.findall(r"^RGB9E5UAV: (?:texture|buffer) +(?:load|store) -> "
                                      r"[0-9a-fx(). -]+ (?:OK|MISMATCH)$", log, re.M)
    if name == "d3d12-heap-address":
        sizes = re.findall(r"HEAPADDR: GetDesc .*?expected=(\d+) actual=(\d+)", log)
        out["heap_sizes_bytes"] = [int(s) for _, s in sizes]
        if sizes != [(s, s) for s in ("65536", "196608", "65536")]:
            checks.append("Expected exact 64, 192, 64 KiB heap descriptions")
        diag.append("Heap sizes in bytes " + ", ".join(s for _, s in sizes))
    if name == "sparse-uav" and "is fully backed (committed)" in log:
        diag.append("Expected committed backing for reserved UAV")
    if name == "error-paths" and "rejected none of them" in log:
        diag.append("Framework accepted every multi-fence wait, rejection path untested")
    if name == "lifecycle-churn":
        out["lifecycle"] = _lifecycle(log, checks, shared=True)
        if "CHURN-KIND " in log:
            _breakdown(log, out)
        if "per-kind breakdown not run" in log:
            diag.append("Optional per-kind breakdown disabled")
    for token in ("mprotect failed", "nextDrawable returned nil", "DEVICE REMOVED",
                  "has no D3DMetal binary", "EnableWriteBufferImmediate=absent",
                  "UseInternalHeaps=absent", "DMN_FP_REPORT set"):
        if token in log:
            checks.append(token.strip())
    for interface, expected in (("Allocation", ("3", "2")), ("Swapchain", ("4", "3"))):
        versions = re.findall(rf"Create{interface}Interface\(requested=(\d+), supplied=(\d+)[,)]", log)
        versions += re.findall(rf"Create{interface}Interface requested version (\d+) is newer than supplied version (\d+)", log)
        for req, supplied in sorted(set(versions) - {expected}):
            checks.append(f"Unexpected {interface.lower()} versions {req}/{supplied}")
    if out["status"] == "SKIP" or out["exit_code"] == 77:
        skips.append("Meson test skipped")
    if name == "shared-footprint":
        return
    for line in log.splitlines():
        if not re.search(r"\bskip(?:ped)?\b", line, re.I):
            continue
        if name == "dxil-container-probe" and line.startswith("C bare-part CS: skipped"):
            skips.append("expected: bare-part CS is opt-in")
        elif name == "dxil-container-probe" and line.startswith("F fake-ISG1 GFX: skipped (E passed)"):
            skips.append("expected: fake-ISG1 fallback unnecessary")
        elif name == "packed-rt" and re.fullmatch(
                r"PACKEDRT: B4G4R4A4\s+not advertised as a render target; skipped", line):
            skips.append("expected: B4G4R4A4 not advertised as a render target")
        elif re.match(r"^[A-Z][A-Z0-9-]*:", line):
            # Keep only the test prefix and known subcase labels.
            tag = line.split(":", 1)[0]
            detail = next((s for s in ("B5G6R5", "B4G4R4A4", "B5G5R5A1", "B8G8R8A8",
                           "D3DCompile", "phase 4", "ray tracing", "D3D11 shared",
                           "D3D11 plain", "multi-wait", "CCR1") if s in line), "subcase")
            skips.append(f"{tag} {detail} skipped")
    if any(not line.startswith("expected:") for line in skips):
        checks.append("Review skipped subcases")


def _evidence(name, log, out):
    """Check independent markers where a zero process exit can hide lost coverage."""
    checks, diag = out["checks"], out["diagnostics"]

    def require(*tokens):
        for token in tokens:
            if token not in log:
                checks.append("Missing " + token)

    def expect_count(token, expected):
        actual = log.count(token)
        if actual != expected:
            checks.append(f"Expected {expected} occurrences of {token}, got {actual}")

    # Some tests deliberately log framework errors. An unrelated error or
    # a fatal diagnostic in a successful process still deserves investigation.
    errors = re.findall(r"d3dmetal-native:err: ([^\n]*)", log)
    unknown = sum(not line.startswith(_EXPECTED_ERRORS.get(name, ())) for line in errors)
    if unknown:
        checks.append(f"Review {unknown} unexpected wrapper error(s)")
    for marker in ("computeFunction must not be nil", "MISMATCH", "64-bit atomics produced wrong values"):
        if marker in log:
            checks.append("Unexpected " + marker)
    if name not in _NO_HANDSHAKE_LOG:
        expected = len(_SPARSE) if name == "sparse-sizing" else (2 if name in _TWO_PROCESSES else 1)
        expect_count(_ALLOC_WARN, expected)
    if name in _TRACE:
        require(_FLAGS, _ALLOCATION)
    if name == "abi-check":
        require("17/17 slot checks passed", "ABI: PASS")
    elif name == "com-contract":
        require("identity canonical through DXGI views: OK",
                "identity resolution reference-neutral over 64 resolutions: OK",
                "legacy export agrees through either view: OK",
                "no stale registration answered for a later plain texture", "COM-CONTRACT: PASS")
        for resource in ("D3D11 shared buffer", "D3D12 shared buffer", "D3D12 shared fence"):
            if not re.search(rf"COM-CONTRACT: {resource} destroyed on the app's last Release, "
                             r"its -?\d+ fd\(s\) reclaimed: OK", log):
                checks.append("Missing release and fd reclamation for " + resource)
    elif name == "evict-contract":
        require("D3D11 buffer release-on-destroy ok", "D3D12 fence release-on-destroy ok",
                "EVICT-CONTRACT: PASS")
    elif name in {"smoke", "smoke-retry"}:
        require("SMOKE: GFXT_Initialize image:", "exact match, version 5",
                "repeated initialization preserved the image and host", "SMOKE: PASS",
                "preloaded libdxcompiler.dylib", "preloaded libdxilconv.dylib")
        if name == "smoke-retry":
            require("missing explicit path rejected, retrying")
    elif name in {"exe-identity", "exe-identity-default"}:
        require("EXE-IDENTITY: PASS", "override bf1.exe -> adapter vendor 0x106b"
                if name == "exe-identity" else "override (none) -> adapter vendor 0x1002")
    elif name in {"device", "device-combined"}:
        require("OpenSharedResource slot=28", "Present x10: OK", "DEVICE: PASS",
                "CreateSwapchainInterface(requested=4, supplied=3,", _SWAP_WARN,
                "feature level: 0xb000", "backbuffer: 640x480 fmt=87 bind=0x28",
                "trace: GetDrawableForHWND(")
        expect_count("trace: Present(", 10)
        if name == "device":
            require("DEVICE: D3DCompile: OK", "readback pixel: ff 00 00 ff (OK)")
        else:
            require("D3D11CreateDeviceAndSwapChain: OK")
    elif name == "format-caps":
        require("FORMAT_SUPPORT2: R32_UINT=", "format-caps: OK")
    elif name == "dxil-container-probe":
        require("A full-container CS: dispatch verified", "B minimal-container CS: dispatch verified",
                "G draw minimal: center=0xff00ff00", "DXILPROBE: A=1 B=1 C=0 D=1 E=1 F=1 G=1",
                "DXILPROBE: PASS")
    elif name == "blend-state1":
        require("GetDesc1 round-trip: OK", "OMSetBlendState round-trip: OK",
                "desc dedupe: OK", "BS1: PASS")
    elif name == "d3d12-minprec":
        require("MINPREC: center=0xFF00FF00 corner=0xFF00FF00", "MINPREC: PASS")
    elif name == "d3d12-dxconv-subroutine":
        expect_count("want (255,255,0,0)", 3)
        require("cs label calls: 0/64 wrong", "DXCONV: PASS")
    elif name == "dxil-container-bounds":
        require("part offset wraps the header check -> 0", "part size wraps the part check -> 0",
                "DXILBOUNDS: PASS")
    elif name == "d3d12-bary":
        require("BARY: center=", "BARY: PASS")
    elif name == "d3d12-native16":
        require("N16: 0 of 64 threads wrong", "N16: PASS")
    elif name == "d3d12-atomic64":
        require("A64: PASS")
    elif name.startswith("d3d12-aggregate-"):
        require("mode=" + name.rsplit("-", 1)[1], "GetResourceAllocationInfo slot=25",
                "width=69632 allocation=131072 alignment=65536", "GetDesc width=69632",
                "D3D12-AGGREGATE: PASS")
    elif name == "d3d12-heap-address":
        require("HEAPADDR: PASS")
    elif name == "d3d11-sharedbuf":
        require("SHAREDBUF11: 1024/1024 words matched",
                "SHAREDBUF11: GPU wrote 0x11beef11, read 0x11beef11 via imported handle -> OK",
                "consumer buffer reuses cached impostor (off=0 len=4096)", "SHAREDBUF11: PASS")
    elif name == "d3d12-sharedbuf":
        require("export+import round trip ok (4096-byte buffer)", "producer bytes intact across an open",
                "GPU write via import lands in its own object only", "SHAREDBUF: PASS")
    elif name == "shadow-heap-forward":
        require("SHADOWFWD: PASS")
    elif name == "d3d12-lumen-shapes":
        if re.findall(r"^LUMEN: ([A-G]) .+?\s+PASS\b", log, re.M) != list("AAABCDEFG"):
            checks.append("Expected three A shapes and phases B through G to pass")
        require("LUMEN: PASS (0 failing phase(s))")
    elif name == "d3d12-mesh":
        require("MESH12: mesh PSO created", "MESH12: PASS")
    elif name == "heap-placed":
        require("placed round trip ok", "placed buffers alias at offset 65536",
                "heap handle round trip ok (opened placement aliases)",
                "GPU write via placement reaches its own object only",
                "placed texture at offset 1048576 round trip ok",
                "residency + tile-mapping calls with the synthetic heap ok",
                "CreateCommittedResource1 shared create ok", "HEAP: PASS")
    elif name == "heap-import":
        require("CPU->GPU alias ok", "GPU->CPU alias ok, windows independent",
                "UAV placement on a CPU-typed import ok",
                "placed buffer survives heap release", "validation refusals ok", "HEAPIMP: PASS")
    elif name == "shared-contract":
        require("exported texture geometry describes the texture",
                "exported buffer geometry describes the buffer", "CONTRACT: PASS")
        expect_count("CONTRACT: import rejected ", 5)
    elif name == "shared-flags":
        require("FLAGS: D3D12 export: bind_flags", "FLAGS: D3D11 open: BindFlags",
                "OpenSharedHandle(D3D11 export): Flags 0x4",
                "OpenSharedHandle(D3D12 export): Flags 0x4", "FLAGS: PASS")
    elif name == "shared-open-preserve":
        require("producer fill present in the shared backing: OK",
                "contents survived the consumer's render pass: OK", "OPENPRES: PASS")
    elif name.startswith("shared-srv-sample"):
        require("blit  readback BGRA=c2407fff", "shader sample BGRA=c2407fff", "SRVSAMPLE: PASS",
                "per-command-buffer useResources for every impostor" if name.endswith("-no-residency-set")
                else "residency set for non-sparse impostors")
    elif name == "shared-reexport":
        require("REEXPORT: D3D11 OK", "REEXPORT: D3D12 OK",
                "NT handle outlived its resource", "REEXPORT: PASS")
    elif name == "error-paths":
        require("refused handle closes: 100 rejections left nothing behind",
                "rejected imports: 100 rejections left nothing behind", "multi-fence waits:",
                "ERRPATH: PASS")
    elif name == "shared-compute-triangle":
        require("VERIFY: PASS (shared texture cycles color, fence-gated)", "distinct=2")
    elif name == "shared-texture":
        require("SHARED: producer done", "SHARED: PASS")
        ticks = re.findall(r"SHARED: consumer tick (\d+) center BGR=[0-9a-f]{6} want [0-9a-f]{6} OK", log)
        signals = re.findall(r"SHARED: producer signaled tick (\d+) \(value=(\d+)\)", log)
        if ticks != [str(i) for i in range(12)] or signals != [(str(i), str(i + 1)) for i in range(12)]:
            checks.append("Expected 12 ordered shared-texture signals and matching readbacks")
    elif name == "d3d12-fence":
        require("FENCE12: exported fence via CreateSharedHandle", "FENCE12: PASS")
        for i in range(1, 5):
            require(f"FENCE12: signal {i} -> vended completed={i} OK")
    elif name.startswith("fence-xapi-"):
        target = "D3D12" if name.endswith("d11d12") else "D3D11"
        require("XFENCE: direction " + name.rsplit("-", 1)[1],
                f"XFENCE: {target} consumer opened fence", "XFENCE: PASS")
        if re.findall(rf"XFENCE: {target} consumer saw value (\d+)", log) != ["1", "2", "3", "4"]:
            checks.append("Expected cross-API consumer values 1 to 4 in order")
    elif name == "fence-gpuwait":
        require("GPUWAIT: producer signaled target 7", "GPUWAIT: PASS")
    elif name == "keyed-mutex":
        require("KMUTEX: producer done", "KMUTEX: PASS")
    elif name == "fence-release-race":
        require("FENCERACE: PASS")
        for api in ("D3D11", "D3D12"):
            for kind in ("plain", "shared"):
                require(f"{api} {kind} fence signal-then-drop x32 x3 rounds: queue alive, nothing accumulating: OK")
    elif name == "event-api":
        require("EVENTS: PASS")
        for case in ("auto-reset", "initial state", "manual-reset", "cross-thread auto-reset wake-one",
                     "dup_fd transition tracking", "dup_fd auto-reset consumption", "dup_fd survives close",
                     "auto-reset peek/dup_fd priming", "duplicate", "non-event handle rejection"):
            require(f"EVENTS: {case} ok")
    elif name == "fence-events":
        require("event waits ok (value 1)", "CPU signal visibility ok (value 3)",
                "multi-fence waits ok (value 5)", "cross-API import event ok (value 6)",
                "pollable event fd ok (value 7)", "pollable fd via multi-fence ok",
                "event closed right after completion, 100 rounds ok", "FEVENTS: PASS")
    elif name == "lifecycle-churn":
        require("CHURN: PASS")
        diag.extend(re.findall(r"CHURN(?:-GROWTH fds=-?\d+ mem_mib=-?\d+|: control growth fds=-?\d+ mem=-?\d+ MiB)", log))
    elif name == "mt-stress":
        require("phase 1: 4 concurrent device creations per API", "phase 2: D3D11 same-device churn",
                "phase 3: D3D12 same-device churn", "phase 4: shared-fence churn", "MT-STRESS: PASS")
        expect_count("4 threads x 24", 3)
    elif name == "present-copy":
        require("copy native->substituted 1280x720 verified", "PRESENTCOPY: PASS")
    elif name == "packed-rt":
        require("PACKEDRT: PASS")
        if re.findall(r"PACKEDRT: (\w+)\s+pixel=0x\w+ matches the clear colour", log) != [
                "B8G8R8A8", "B5G6R5", "B5G5R5A1"]:
            checks.append("Expected the three advertised packed render targets")
        require("PACKEDRT: B4G4R4A4")
    elif name in {"packed-sample", "packed-uav"}:
        tag = "PACKEDSAMPLE" if name == "packed-sample" else "PACKEDUAV"
        passed = re.findall(rf"{tag}: (B\w+)\s+(?:texel|load) [^\n]+ OK$", log, re.M)
        if sorted(passed) != ["B4G4R4A4", "B5G5R5A1", "B5G6R5"]:
            checks.append("Expected all three packed-format readbacks")
    elif name == "rgb9e5-uav":
        if len(re.findall(r"RGB9E5UAV: (?:texture|buffer)\s+(?:load|store) -> [^\n]+ OK$", log, re.M)) != 4:
            checks.append("Expected texture and buffer load/store readbacks")
    elif name == "d3d11-variants":
        require("VARIANTS: PASS")
    elif name == "sparse-sizing":
        require("SPARSE-SIZING PASS")
        cases = re.split(r"^== ", log, flags=re.M)[1:]
        actual = [(c.split("\n", 1)[0], len(re.findall(r"^ok: ", c, re.M))) for c in cases]
        if actual != list(zip(_SPARSE, _SIZING_CHECKS)):
            checks.append("Expected 58 sparse-sizing checks across 10 distinct child cases")
        diag.append(f"Sparse sizing {len(cases)} cases, {sum(n for _, n in actual)} successful checks")
    elif name == "sparse-tiled":
        require("ok: mapped region reads back the pattern", "ok: unmapped region reads zero",
                "ok: CopyTiles buffer->tiles lands each tile linearly (0 wrong pixels",
                "ok: CopyTiles tiles->buffer round-trips the tile layout (0 wrong texels)",
                "ok: after unmap the region reads zero", "ok: re-mapped region holds the pattern",
                "ok: NULL-region NULL-range UpdateTileMappings clears the whole resource",
                "ok: BC7 map (2 tiles + packed tail): device intact",
                "ok: BC7 mip 4 (256x256) UNMAPPED reads zero", "SPARSE-TILED PASS")
        mips = re.findall(r"ok: BC7 mip (\d+) .*?written via CopyTextureRegion reads back:", log)
        if mips != ["0", "5", "6", "7", "8", "9", "10"]:
            checks.append("Missing BC7 base or packed-tail mip readbacks")
    elif name == "sparse-uav":
        for variant in ("committed (control)", "reserved"):
            for action in ("stores land", "InterlockedMax lands"):
                require(f"ok: {variant}: UAV {action} (0/65536 wrong")
        require("ok: device not removed (0x00000000)", "SPARSE-UAV: PASS")
    elif name == "d3d12-placed-notzeroed":
        require("NOTZEROED: PASS")
        if not re.search(r"2000 creates \(0 failed\), [1-9]\d* checker scans, 0 zero-word sightings", log):
            checks.append("Expected 2000 successful placed creates and an active zero-word checker")
    elif name == "import-zerofill":
        require("IMPORTZF: 0 of 16384 words wrong through the import", "IMPORTZF: PASS")
    elif name == "import-shims":
        require("swizzle: 1296 combinations", "IMPORT-SHIMS: unpatched D3DMetal:",
                "image D3DMetal:", "image D3DMetal+64:", "image libmetalirconverter:",
                "image executable:", "IMPORT-SHIMS: PASS")


def read_suite(path: Path) -> dict:
    """Return results indexed by Meson test name, with no project prefix."""
    results = {}
    with Path(path).open(encoding="utf-8") as stream:
        for line in stream:
            if not line.strip():
                continue
            entry = json.loads(line)
            name = entry["name"].rsplit(":", 1)[-1]
            if name in results:
                raise ValueError(f"Duplicate Meson result for {name}")
            out = dict(status=entry["result"], exit_code=entry["returncode"],
                       duration=entry["duration"], diagnostics=[], skips=[], checks=[])
            log = "\n".join(entry.get(key) or "" for key in ("stdout", "stderr"))
            _diagnostics(name, log, out)
            if out["status"] == "OK" and out["exit_code"] == 0:
                _evidence(name, log, out)
            if name == "shared-footprint":
                _footprint(log, out)
            if out["status"] != "OK" or out["exit_code"] != 0:
                out["checks"].append(f"Meson {out['status']} (exit {out['exit_code']})")
            results[name] = out
    return results
