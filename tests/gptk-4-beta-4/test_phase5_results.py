"""CPU-only Phase 5E evidence checks. The successful readbacks below are synthetic."""

import json
from pathlib import Path
import tempfile
import unittest

from phase5_results import atomic_control, check_remediation, read_suite, unshared_churn


WARNING = "d3dmetal-native:warn: CreateAllocationInterface requested version 3 is newer than supplied version 2\n"
ATOMIC = WARNING + """A64: host AtomicInt64OnTypedResource=0 OnGroupShared=0
A64: shader bytes=4068 sha256=9654307eb588dcb36b548da46762e905d3e46794a673c6b2ee0f45f1eca03a82
A64: CreateComputePipelineState(int64 atomics cs_6_6): OK
A64: fence=1 completed=1 removed=0x00000000
A64: typed add=0x4000000040 (want 0x4000000040) typed max=0x8000000000 (want 0x8000000000) groupshared=0x4000000040 raw=0x4000000040 (want 0x4000000040)
A64: PASS
"""
A05 = WARNING + """GFXT_Initialize (host version=5)
CreateAllocationInterface(requested=3, supplied=2)
A64: D3D12CreateDevice image=/build/libd3dmetal-native.dylib
A64: CheckFeatureSupport image=/build/libd3dmetal-native.dylib
A64: CreateComputePipelineState image=/build/libd3dmetal-native.dylib
A64: Dispatch image=/volume/D3DMetal.framework/Versions/A/D3DMetal
A64: EnableWriteBufferImmediate=1 UseInternalHeaps=0 Support64BitAtomics=1 Metal4Supported=1 (-1 absent)
A64: SHADER_MODEL request=0x6a hr=0x00000000 highest=0x68
A64: OPTIONS1 hr=0x00000000 Int64ShaderOps=1
A64: OPTIONS9 hr=0x00000000 typed=0 group=0
A64: OPTIONS9 meshStats=1 fullRange=1 derivatives=0 waveMMA=0
A64: OPTIONS11 hr=0x00000000 heap=0
A64: A05 profile=cs_6_6 mode=wrapper u0=table u1,u2=root size=minimal
A64: shader bytes=3240 sha256=3fb2089aeafdbcf7584ff53a1ad0b3d729dfe581a5c1c9fb8a23f89dffffe88d
A64: pipeline=1 hr=0x00000000 object=1
A64: input bytes=32 sha256=92f5ea0f88e0fb26655d168f0bf706bb47436589737984cadf94a69c527413df
A64: fence=1 completed=1 removed=0x00000000
A64: markers=0x12345678,0x9abcdef0
A64: word=0 seed=0x100 want=0x100 actual=0x100
A64: word=1 seed=0x200 want=0x200 actual=0x200
A64: word=2 seed=0x300 want=0x9abcdef012345678 actual=0x9abcdef012345678
A64: word=3 seed=0x400 want=0x440 actual=0x440
A64: PASS
"""
PACKED = WARNING + """PACKED: original bytes=3404 sha256=cfec815d2e54b1577de96158b7192ab3582deac239e2722294a73b55bf205187
PACKED: caps=00000000/02e6f3f1,00000000/02e6f3f1,00000000/000002c0
PACKEDUAV: B5G6R5    advertised UAV=1 load=1 store=1
PACKEDUAV: B5G6R5    load 0xf800 -> (1 0 0 1), store -> 0xf800 0x001f (want 0xf800 0x001f) OK
PACKED: caps=00000000/02e6f3f1,00000000/02e6f3f1,00000000/000002c0
PACKEDUAV: B5G5R5A1  advertised UAV=1 load=1 store=1
PACKEDUAV: B5G5R5A1  load 0x7c00 -> (1 0 0 0), store -> 0xfc00 0x001f (want 0xfc00 0x001f) OK
PACKED: caps=00000000/00c233f1,00000000/00c233f1,00000000/00000200
PACKEDUAV: B4G4R4A4  advertised UAV=0 load=0 store=0
PACKEDUAV: B4G4R4A4  load 0x0f00 -> (1 0 0 0), store -> 0xff00 0x000f (want 0xff00 0x000f) OK
PACKED: removed=00000000
"""
FORMATS = WARNING + """PACKEDCAPS: format=85 direct=02e6f3f1 support=02e6f3f1 support2=000002c0
PACKEDCAPS: format=86 direct=02e6f3f1 support=02e6f3f1 support2=000002c0
PACKEDCAPS: format=115 direct=00c233f1 support=00c233f1 support2=00000200
FORMAT_SUPPORT2: R32_UINT=0x000006ff BC3_UNORM=0x00000200
format-caps: OK
"""
METRICS = """CHURN: baseline fds=17 footprint=329 MiB
CHURN: after 200 D3D11 + 100 D3D12 iterations: fds=17 footprint=335 MiB
CHURN-GROWTH fds=0 mem_mib=6
"""
CHURN = WARNING + "CHURN: control growth fds=0 mem=-30 MiB\n" + METRICS + """\
CHURN-KIND D3D11 shared texture    200 iterations: fds +0 (0.00/iter, budget 50) ok
CHURN-KIND D3D11 shared buffer     200 iterations: fds +0 (0.00/iter, budget 50) ok
CHURN-KIND D3D11 shared fence      200 iterations: fds +0 (0.00/iter, budget 50) ok
CHURN-KIND D3D12 shared texture    100 iterations: fds +0 (0.00/iter, budget 25) ok
CHURN-KIND D3D12 shared fence      100 iterations: fds +0 (0.00/iter, budget 25) ok
Context leak detected, CoreAnalytics returned false
CHURN: GPU queues still executing after the churn: OK
CHURN: PASS
"""


class ResultsTests(unittest.TestCase):
    def results(self, atomic=ATOMIC, packed=PACKED, formats=FORMATS, churn=CHURN, failed=None):
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / "results.json"
            with path.open("w") as stream:
                for name, log in (("d3d12-atomic64", atomic), ("packed-uav", packed),
                                  ("format-caps", formats), ("lifecycle-churn", churn)):
                    status, rc = ("FAIL", 1) if name == failed else ("OK", 0)
                    print(json.dumps(dict(name=name, result=status, returncode=rc, duration=1,
                                          stdout=log)), file=stream)
            results = read_suite(path)
        check_remediation(results)
        return results

    def test_complete(self):
        results = self.results()
        for result in results.values():
            self.assertEqual(result["checks"], [])
        self.assertFalse(results["d3d12-atomic64"]["atomic_capabilities"]["typed"])
        self.assertFalse(results["packed-uav"]["typed_uav"]["B4G4R4A4"]["load"])
        churn = results["lifecycle-churn"]
        self.assertEqual(churn["lifecycle"]["limits"], dict(fds=32, mem_mib=98))
        self.assertEqual(churn["diagnostic_counts"]["CoreAnalytics context leak diagnostic"], 1)

    def test_atomic(self):
        bad = ATOMIC.replace("add=0x4000000040", "add=0x0")
        result = self.results(atomic=bad, failed="d3d12-atomic64")["d3d12-atomic64"]
        self.assertEqual((result["status"], result["exit_code"]), ("FAIL", 1))
        self.assertEqual(result["readbacks"]["typed add"], "0x0")
        for log in (bad, ATOMIC.replace("OnGroupShared", "missing"),
                    ATOMIC.replace("sha256=9", "sha256=1"), ATOMIC.replace("completed=1", "completed=0"),
                    ATOMIC + ATOMIC.splitlines()[-2]):
            self.assertTrue(self.results(atomic=log)["d3d12-atomic64"]["checks"])

    def test_atomic_control(self):
        result = atomic_control(A05, 0)
        self.assertEqual(result["checks"], [])
        self.assertEqual(result["atomic_capabilities"],
                         dict(shader_model="0x68", Int64ShaderOps=True, typed=False, groupshared=False, heap=False))
        self.assertTrue(atomic_control(A05, 1)["checks"])
        for change in ("heap=0", "typed=0", "Int64ShaderOps=1", "Support64BitAtomics=1",
                       "highest=0x68", "completed=1", "actual=0x440", "mode=wrapper",
                       "sha256=3", "sha256=9", "CheckFeatureSupport"):
            self.assertTrue(atomic_control(A05.replace(change, "missing"), 0)["checks"])

    def test_packed(self):
        bad = PACKED.replace("0x0f00 -> (1 0", "0x0f00 -> (0 1")
        result = self.results(packed=bad, failed="packed-uav")["packed-uav"]
        self.assertEqual((result["status"], result["exit_code"]), ("FAIL", 1))
        self.assertIn("(0 1 0 0)", result["readbacks"][-1])
        for log in (bad, PACKED.replace("store -> 0xff00", "store -> 0xf00f"),
                    PACKED.replace("load=0", "load=1"), PACKED.replace("caps=", "missing="),
                    PACKED.replace("sha256=c", "sha256=1"), PACKED + PACKED.splitlines()[-2]):
            self.assertTrue(self.results(packed=log)["packed-uav"]["checks"])
        different = FORMATS.replace("00000200", "00000300", 1)
        self.assertTrue(self.results(formats=different)["packed-uav"]["checks"])

    def test_lifecycle(self):
        for log in (CHURN.replace("mem=-30", "mem=-123"),
                    CHURN.replace("fds=17 footprint=335", "fds=50 footprint=335").replace(
                        "GROWTH fds=0", "GROWTH fds=33"),
                    CHURN.replace("mem_mib=6", "mem_mib=0"), CHURN.replace("queues", "missing"),
                    CHURN.replace("D3D12 shared fence", "D3D12 shared texture"),
                    CHURN.replace("100 iterations: fds +0", "100 iterations: fds +26"),
                    CHURN.replace("CHURN-KIND", "missing"), CHURN + METRICS):
            self.assertTrue(self.results(churn=log)["lifecycle-churn"]["checks"])

    def test_unshared_control(self):
        control = WARNING + "CHURN: control mode — no SHARED flags\n" + METRICS
        self.assertEqual(unshared_churn(control, 0)["checks"], [])
        for log, rc in ((control, None), (control, 77), (control + METRICS, 0), (CHURN, 0), (WARNING, 0)):
            self.assertTrue(unshared_churn(log, rc)["checks"])


if __name__ == "__main__":
    unittest.main()
