#!/usr/bin/env python3
"""Compile the Phase 5B fixtures once with the native DXC in the mounted framework."""
import argparse
import ctypes as C
import hashlib
import json
import platform
import plistlib
import re
import struct
from pathlib import Path
from uuid import UUID


HERE = Path(__file__).resolve().parent
PROFILE = "cs_6_6"
ARGS = ["-T", PROFILE, "-E", "CSMain", "-O3", "-WX"]
PROBE = b'RWByteAddressBuffer x; [numthreads(1,1,1)] void CSMain() { x.Store(0, 7); }'

# Darwin calls use native wchar_t and the normal platform ABI, including all
# methods after the three IUnknown slots. See microsoft/DirectXShaderCompiler
# include/dxc/dxcapi.h and the same ABI used in src/dmn_dxil_reflect.cpp.
P, U32, I32 = C.c_void_p, C.c_uint32, C.c_int32
OUT = C.POINTER(P)
RESULT_IID = UUID("58346CDA-DDE7-4497-9461-6F87AF5E0659").bytes_le


class DxcBuffer(C.Structure):
    _fields_ = [("ptr", C.c_char_p), ("size", C.c_size_t), ("encoding", U32)]


def method(obj, slot, ret, *argtypes):
    entry = C.cast(obj, C.POINTER(C.POINTER(P)))[0][slot]
    return C.CFUNCTYPE(ret, P, *argtypes)(entry)


def check(hr, stage):
    if hr < 0:
        raise RuntimeError(f"{stage} failed with HRESULT 0x{hr & 0xffffffff:08x}")


def release(obj):
    if obj:
        method(obj, 2, U32)(obj)


def read_blob(obj):
    ptr = method(obj, 3, P)(obj)
    size = method(obj, 4, C.c_size_t)(obj)
    return C.string_at(ptr, size)


def output(result, stage):
    status = I32()
    blob = P()
    try:
        check(method(result, 3, I32, C.POINTER(I32))(result, C.byref(status)), "GetStatus")
        if status.value < 0:
            check(method(result, 5, I32, OUT)(result, C.byref(blob)), "GetErrorBuffer")
            error = read_blob(blob).decode(errors="replace") if blob else ""
            check(status.value, f"{stage} {error}")
        check(method(result, 4, I32, OUT)(result, C.byref(blob)), "GetResult")
        if not blob:
            raise RuntimeError(f"{stage} returned an empty result")
        return blob
    except Exception:
        release(blob)
        raise
    finally:
        release(result)


class Dxc:
    def __init__(self, path):
        self.lib = C.CDLL(str(path))
        create = self.lib.DxcCreateInstance
        create.argtypes, create.restype = (P, P, OUT), I32
        self.compiler, self.validator, self.utils = P(), P(), P()
        check(create(UUID("73E22D93-E6CE-47F3-B5BF-F0664F39C1B0").bytes_le,
                     UUID("228B4687-5A6A-4730-900C-9702B2203F54").bytes_le,
                     C.byref(self.compiler)), "create IDxcCompiler3")
        check(create(UUID("8CA3E215-F728-4CF3-8CDD-88AF917587A1").bytes_le,
                     UUID("A6E82BD2-1FD7-4826-9811-2857E797F49A").bytes_le,
                     C.byref(self.validator)), "create IDxcValidator")
        check(create(UUID("6245D6AF-66E0-48FD-80B4-4D271796748C").bytes_le,
                     UUID("4605C4CB-2019-492A-ADA4-65F20BB7D67F").bytes_le,
                     C.byref(self.utils)), "create IDxcUtils")

    def close(self):
        release(self.utils)
        release(self.validator)
        release(self.compiler)

    def compile(self, source, args):
        buf, result = DxcBuffer(source, len(source), 65001), P()
        argv = (C.c_wchar_p * len(args))(*args)
        compile_ = method(self.compiler, 3, I32, P, P, U32, P, P, OUT)
        check(compile_(self.compiler, C.byref(buf), argv, len(args), None,
                       RESULT_IID, C.byref(result)), "Compile")
        blob = output(result, "Compile")
        try:
            return self.validate(read_blob(blob))
        finally:
            release(blob)

    def validate(self, data):
        blob, result = P(), P()
        check(method(self.utils, 4, I32, P, U32, U32, OUT)(
            self.utils, data, len(data), 0, C.byref(blob)), "CreateBlobFromPinned")
        try:
            check(method(self.validator, 3, I32, P, U32, OUT)(
                self.validator, blob, 0, C.byref(result)), "Validate")
            verified = output(result, "Validate")
            try:
                return read_blob(verified)
            finally:
                release(verified)
        finally:
            release(blob)

    def disassemble(self, container):
        buf, result = DxcBuffer(container, len(container), 0), P()
        disassemble = method(self.compiler, 4, I32, P, P, OUT)
        check(disassemble(self.compiler, C.byref(buf), RESULT_IID, C.byref(result)), "Disassemble")
        blob = output(result, "Disassemble")
        try:
            return read_blob(blob).decode("utf8").rstrip("\0")
        finally:
            release(blob)


def require(ok, message):
    if not ok:
        raise ValueError(message)


def parts(data):
    magic, digest, version, size, count = struct.unpack_from("<4s16sIII", data)
    require((magic, version, size) == (b"DXBC", 1, len(data)) and any(digest),
            "invalid DXBC header or missing validator digest")
    result = {}
    cursor = 32 + 4 * count
    for i in range(count):
        offset, = struct.unpack_from("<I", data, 32 + 4*i)
        tag, length = struct.unpack_from("<4sI", data, offset)
        require(offset == cursor and tag not in result, "invalid DXBC directory")
        cursor += 8 + length
        result[tag] = data[offset+8:cursor]
    require(cursor == len(data), "invalid DXBC length")
    profile, words, marker, dxil_version = struct.unpack_from("<II4sI", result[b"DXIL"])
    require((profile, words * 4, marker, dxil_version) ==
            (0x50066, len(result[b"DXIL"]), b"DXIL", 0x106), "expected CS 6.6 / DXIL 1.6")
    return result


def minimal(dxc, full):
    # These five parts are required by IDxcValidator, including the two empty
    # signatures. Let the validator supply a fresh digest after stripping.
    required = [b"SFI0", b"ISG1", b"OSG1", b"PSV0", b"DXIL"]
    original = parts(full)
    payload = bytearray()
    offsets = []
    for tag in required:
        offsets.append(32 + 4 * len(required) + len(payload))
        payload.extend(struct.pack("<4sI", tag, len(original[tag])))
        payload.extend(original[tag])
    size = offsets[0] + len(payload)
    data = struct.pack("<4s16sIII5I", b"DXBC", b"", 1, size, len(required), *offsets) + payload
    result = dxc.validate(data)
    require(parts(result) == {tag: original[tag] for tag in required},
            "validator unexpectedly modified a retained part")
    return result


def inspect_ir(case, asm):
    """Check the selected instruction and the two lane-zero marker stores."""
    require('!"cs", i32 6, i32 6' in asm and "NumThreads=(64,1,1)" in asm, "wrong profile")
    body = asm.split("define void @CSMain() {")[1].split("\n}")[0]
    markers = [line for line in body.splitlines() if "rawBufferStore.i32" in line]
    require(len(markers) == (3 if case == 3 else 2)
            and "i32 0, i32 undef, i32 305419896" in markers[0]
            and "i32 4, i32 undef, i32 -1698898192" in markers[-1], "incorrect marker stores")
    op = body.split(markers[0])[1].split(markers[-1])[0]
    atomic = r"atomicBinOp\.i(?:32|64)|atomicrmw"
    require(len(re.findall(atomic, body)) == int(case >= 5), "unexpected atomic count")
    needle = {
        3: r"rawBufferStore\.i32.*1432778632, i32 287454020",
        4: r"rawBufferLoad\.i64.*add i64 %\d+, 274877905984.*rawBufferStore\.i64",
        5: r"atomicBinOp\.i32\(i32 78, %dx.types.Handle %\d+, i32 0, i32 0,.*i32 1\)",
        8: r"atomicrmw add i64 addrspace\(3\).*4294967297",
        10: r"atomicBinOp\.i64\(i32 78, %dx.types.Handle %\d+, i32 7, i32 1,",
    }.get(case, r"atomicBinOp\.i64\(i32 78, %dx.types.Handle %\d+, i32 0, i32 0,.*i64 4294967297")
    require(re.search(needle, op, re.S), "target instruction missing or outside markers")
    binding = (r"T\s+UAV\s+u32\s+buf\s+U\d+\s+u0" if case >= 9 else
               r"B\s+UAV\s+" + ("struct" if case == 7 else "byte") + r"\s+r/w\s+U\d+\s+u2")
    require(re.search(binding, asm), "incorrect target binding")


def digest(data):
    return hashlib.sha256(data).hexdigest()


def describe(data):
    chunks = parts(data)
    return dict(bytes=len(data), sha256=digest(data), parts=[k.decode() for k in chunks],
                dxil_sha256=digest(chunks[b"DXIL"]))


def inventory(folder):
    files = {}
    for case in range(3, 11):
        name = f"A{case:02}"
        assembly = (folder / f"{name}.ll").read_bytes()
        inspect_ir(case, assembly.decode())
        files[f"{name}.ll"] = dict(bytes=len(assembly), sha256=digest(assembly))
        full = (folder / f"{name}.cso").read_bytes()
        stripped = (folder / f"{name}-min.cso").read_bytes()
        files[f"{name}.cso"] = describe(full)
        files[f"{name}-min.cso"] = describe(stripped)
        require(parts(stripped) == {k: v for k, v in parts(full).items()
                                    if k not in (b"STAT", b"HASH")}, "mismatched parts")
    return files


def build(framework, folder):
    resources = framework.resolve() / "Versions/A/Resources"
    version = plistlib.loads((resources / "version.plist").read_bytes())
    require((version["CFBundleVersion"], version["BuildVersion"], version["SourceVersion"])
            == ("4.0b4", "2", "44005000000000"), "expected GPTK 4.0b4 build 2")
    path = resources / "libdxcompiler.dylib"
    source = (HERE / "isolated.hlsl").read_bytes()
    dxc = Dxc(path)
    try:
        probe = dxc.compile(PROBE, ARGS)
        ir = dxc.disassemble(probe)
        require('!"cs", i32 6, i32 6' in ir and "rawBufferStore.i32" in ir, "probe failed")
        metadata = dict(framework=version, compiler=str(path), compiler_sha256=digest(path.read_bytes()),
                        compiler_id=re.search(r'!"(dxc[^"]+)"', ir)[1], architecture=platform.machine(),
                        abi="Darwin IDxcCompiler3", validation="IDxcValidator::Validate(flags=0)",
                        source_sha256=digest(source), arguments=ARGS + ["-D", "CASE=<decimal ID>"],
                        probe=describe(probe))
        print("Validated CS 6.6 probe", metadata["probe"]["sha256"])
        folder.mkdir(parents=True, exist_ok=False)
        for case in range(3, 11):
            name = f"A{case:02}"
            full = dxc.compile(source, ARGS + ["-D", f"CASE={case}"])
            assembly = dxc.disassemble(full)
            inspect_ir(case, assembly)
            stripped = minimal(dxc, full)
            (folder / f"{name}.cso").write_bytes(full)
            (folder / f"{name}-min.cso").write_bytes(stripped)
            (folder / f"{name}.ll").write_text(assembly)
        metadata["files"] = inventory(folder)
        (folder / "manifest.json").write_text(json.dumps(metadata, indent=2) + "\n")
    finally:
        dxc.close()


def verify(folder):
    manifest = json.loads((folder / "manifest.json").read_text())
    require(manifest["source_sha256"] == digest((HERE / "isolated.hlsl").read_bytes()),
            "HLSL changed since compilation")
    require(manifest["files"] == inventory(folder), "fixture hash mismatch")
    print("Verified 8 instruction traces and 16 CS 6.6 containers with matching DXIL pairs")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build", type=Path, metavar="FRAMEWORK",
                        help="compile a new set into a fresh --output directory")
    parser.add_argument("--output", type=Path, default=HERE, help="fixture directory to verify or create")
    options = parser.parse_args()
    if options.build:
        build(options.build, options.output)
    verify(options.output)
