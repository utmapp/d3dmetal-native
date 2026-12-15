"""CPU controls for independent Phase 5E acceptance and evidence comparison."""

import unittest

from phase5_compare import _acceptance, _diff


def collection(hour):
    meta = dict(phase5e=True, revision='r', directx_native='pin', source_sha256='a'*64,
                changed_file_sha256={'test': 'a'*64}, framework={'version': '4.0b4'},
                shader_decisions={'5B': {}, '5C': {}}, os='macOS', chip='M5', host='arm64',
                ram=32, clang='21', sdk='27.2', meson='1', ninja='1', python='3', detached=True,
                start=f'2026-12-14T{hour}:00:00', end=f'2026-12-14T{hour}:30:00')
    arches = {}
    for cpu in ('x86_64', 'arm64'):
        test = dict(status='OK', exit_code=0, readbacks=['correct'], checks=[])
        arches[cpu] = dict(tests={'packed-uav': test}, counts={'OK': 60}, requires_attention=[])
    return dict(metadata=meta, architectures=arches, status='checks_passed')


class AcceptanceTests(unittest.TestCase):
    def setUp(self):
        self.runs = dict(history=dict(metadata={}, status='blocked'),
                         first=collection(10), second=collection(11))

    def test_history_is_not_a_candidate(self):
        result = _acceptance(self.runs)
        self.assertEqual(result['status'], 'passed')
        self.assertEqual(result['executions'], 240)
        self.assertEqual(result['historical'], ['history'])
        self.runs.pop('first')
        self.assertEqual(_acceptance(self.runs)['status'], 'blocked')

    def test_either_failure_blocks(self):
        for name in ('first', 'second'):
            run = self.runs[name]
            run['status'] = 'blocked'
            result = _acceptance(self.runs)
            self.assertEqual(result['passes'][name], 'blocked')
            self.assertEqual(result['status'], 'blocked')
            run['status'] = 'checks_passed'

    def test_drift_cleanup_and_overlap(self):
        meta = self.runs['second']['metadata']
        for key in ('source_sha256', 'changed_file_sha256', 'framework', 'directx_native',
                    'shader_decisions', 'revision', 'detached', 'start'):
            with self.subTest(key=key):
                old = meta[key]
                meta[key] = '2026-12-14T10:15:00' if key == 'start' else False
                self.assertEqual(_acceptance(self.runs)['status'], 'blocked')
                meta[key] = old

    def test_measurement_noise_and_inconsistent_readbacks(self):
        one, two = (self.runs[k]['architectures']['arm64']['tests'] for k in ('first','second'))
        two['packed-uav']['diagnostic_counts'] = {'CoreAnalytics': 3}
        self.assertIn('diagnostic_counts', _diff(one, two)['packed-uav'])
        self.assertEqual(_acceptance(self.runs)['status'], 'passed')
        two['packed-uav']['readbacks'] = ['rotated']
        result = _acceptance(self.runs)
        self.assertEqual(result['status'], 'blocked')
        self.assertEqual(result['inconsistent_outcomes'], {'arm64': ['packed-uav']})


if __name__ == '__main__':
    unittest.main()
