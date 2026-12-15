"""Offline evidence controls. No Apple binaries, compiler, or GPU required."""
import json
from pathlib import Path
import sys
import tempfile
import unittest

sys.dont_write_bytecode = True
import run

IMAGE = '/test/D3DMetal'
INIT = (f'loading D3DMetal: {IMAGE}\ncalling GFXT_Initialize (host version=5)\n'
        'CreateAllocationInterface(requested=3, supplied=2)\n')


def fixture(case='F08', gate=False):
    roles = ['parent', 'child'] if case == 'F08' else ['parent']
    direct = case == 'F10'
    lines = [INIT * len(roles)]
    if direct:
        lines.append('PHASE5D: Metal swizzles disabled')
        lines.extend(f'FENCE-DIRECT {k} image={IMAGE}' for k in run.DIRECT)
    else:
        lines.extend(['share: swizzled 7 device selector(s) on Test', 'hooks: patched D3D12 device 0x1'])
    if gate:
        lines.append('FENCE-CONTROL gate')
    for role in roles:
        for stage, n, probes in [('warm', 8, 1), ('immediate', 108, 1), ('drained', 108, 2)]:
            sample = dict.fromkeys(run.COUNTERS, 0)
            sample.update(role=role, stage=stage, executing=0, fds=5, bytes=1024)
            if not direct:
                amounts = dict(jobs=n, mappings=n, owned_fds=n)
                if role == 'child':
                    amounts.update(imports=n, keepalives=n+probes)
                else:
                    markers = n * (17 if case == 'F07' else 1)
                    amounts.update(producers=n, queues=n, allocators=n*8, lists=n, drains=n,
                                   buffers=n, handles=n, backings=n, keepalives=markers+65*probes)
                    sample.update(submitted=markers, completed=markers, ring_busy=n if gate else 0)
                for k, v in amounts.items():
                    sample[k+'_created'] = sample[k+'_released'] = v
                if stage == 'immediate':
                    sample.update(jobs_released=107, executing=1)
            lines.append('FENCE-SAMPLE '+json.dumps(sample))
        lines.append(f'FENCE-PASS id={case} iterations=100 role={role}')
    return '\n'.join(lines)+'\n'


class EvidenceTests(unittest.TestCase):
    def test_cross_process(self):
        text = fixture()
        roles = run.verify(text, 'F08', 100, IMAGE)
        self.assertEqual(set(roles), {'parent', 'child'})
        self.assertEqual(roles['parent']['immediate']['executing'], 1)
        for altered in [text.replace('role=child', 'role=parent'), text.replace('child', 'parent'),
                        text.replace('immediate', 'warm'), text+text, text.replace('supplied=2', 'supplied=3'),
                        text.replace('"imports_created": 108', '"imports_created": 0'),
                        text.replace('"queues_created": 108', '"queues_created": 107')]:
            with self.assertRaises(RuntimeError):
                run.verify(altered, 'F08', 100, IMAGE)

    def test_unbalanced_or_invalid_evidence(self):
        for key, value in [('jobs_released', 107), ('keepalives_released', 109), ('errors', 1),
                           ('timeouts', 1), ('executing', 1), ('completed', 107), ('fds', 31),
                           ('backings_released', 107), ('bytes', 0), ('owned_fds_released', False)]:
            lines = fixture().splitlines()
            pos = next(i for i, line in enumerate(lines) if '"drained"' in line)
            sample = json.loads(lines[pos].removeprefix('FENCE-SAMPLE '))
            sample[key] = value
            lines[pos] = 'FENCE-SAMPLE '+json.dumps(sample)
            with self.subTest(key=key), self.assertRaises(RuntimeError):
                run.verify('\n'.join(lines), 'F08', 100, IMAGE)

    def test_direct_and_gate(self):
        direct = fixture('F10') + run.ANALYTICS + '\n'
        run.verify(direct, 'F10', 100, IMAGE)
        with self.assertRaises(RuntimeError):
            run.verify(direct.replace('Signal image=', 'Signal image=other'), 'F10', 100, IMAGE)
        gated = fixture('F07', gate=True)
        run.verify(gated, 'F07', 100, IMAGE, 'gate')
        with self.assertRaises(RuntimeError):
            run.verify(gated.replace('"ring_busy": 108', '"ring_busy": 8'), 'F07', 100, IMAGE, 'gate')

    def test_replay_preserves_failures_and_coverage(self):
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp)
            fw = dict(path='/test', version=dict(BuildVersion=2, CFBundleVersion='4.0b4'), read_only=True)
            build = dict(cpu='arm64', binaries={'lifecycle':'a', 'lifecycle-direct':'b'}, sources={'src':'c'})
            meta = dict(host=dict(directx_native=run.base.PIN), dmg_sha256=run.base.SHA, framework=fw,
                        builds=dict(arm64=build), control='', schedule=[['arm64', 'F10', 100]])
            run.base.save(folder/'meta.json', meta)
            run.base.save(folder/'complete.json', dict(dmg_after=run.base.SHA, mount_preserved=True))
            row = run.command('test', *meta['schedule'][0], '')
            log = folder / row['log']
            log.write_text(fixture('F10').replace(IMAGE, '/test/Versions/A/D3DMetal') +
                           (run.ANALYTICS+'\n')*2)
            ledger = folder/'runs.jsonl'
            for rc in (0, 77, 124, -9):
                ledger.write_text(json.dumps(dict(row, exit=rc, sha256=run.base.digest(log)))+'\n')
                report = run.analyze(folder, 'test')
                self.assertEqual(report['coreanalytics']['arm64'], 2)
                self.assertEqual(report['status'], 'partial' if rc == 0 else 'blocked')
            log.write_text('changed')
            with self.assertRaises(RuntimeError):
                run.analyze(folder, 'test')
            ledger.write_text('')
            with self.assertRaises(RuntimeError):
                run.analyze(folder, 'test')


if __name__ == '__main__':
    unittest.main()
