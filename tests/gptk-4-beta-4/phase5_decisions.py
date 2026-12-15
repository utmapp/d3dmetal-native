"""Historical shader isolation evidence. Candidate outcomes come from Meson."""

import hashlib
from pathlib import Path


_ROOT = Path(__file__).resolve().parents[2]
_SUITE = 'tests/gptk-4-beta-4'
_STAGE = 'build-phase5-staging'
_REPORT = 'daniel-plan/gptk-4-beta-4-phase'
_ARCHES = ('x86_64', 'arm64')


def _references(*paths):
    """Keep the links usable even in a checkout without local research captures."""
    records = []
    for path in paths:
        source = _ROOT / path
        digest = hashlib.sha256(source.read_bytes()).hexdigest() if source.is_file() else None
        records.append(dict(path=path, sha256=digest))
    return records


def shader_decisions():
    scope = 'December 14, 2026, GPTK 4.0 beta 4 build 2, Apple M5, macOS 27.3, both slices'
    gaps = 'No 3.0 ARM64, 4.0 beta 2 or beta 3 comparison or fresh Windows reference.'
    return {
        '5B': dict(
            test='d3d12-atomic64', scope=scope,
            decision='Keep optional typed and heap atomics disabled on this build and '
                     'group-shared atomics disabled on the tested M5 and OS. Required '
                     'root adds still fail under the reported SM 6.8 and Int64ShaderOps.',
            findings={
                'resource_add': 'The standalone Apple converter returned error 7 for raw '
                                'A06, structured A07 and typed A09. The 32-bit A05 and '
                                'unsigned maximum controls worked.',
                'groupshared_add': 'A08 converted. Native Metal pipeline creation failed '
                                   '6/6 times with AGXMetalG17G code 2.',
                'typed_max': 'A10 returned 0x8000000000 in isolation.',
                'combined': 'A11 and A12 failed conversion. Both dispatches read four zeros.',
            },
            uncertainties=['The A08 failure could originate in converter output or downstream compilation.',
                           'The x86_64 3.0 converter also rejected the adds. No version regression established.',
                           gaps],
            reproducers=_references(
                'daniel-plan/atomic64/README.md', 'daniel-plan/atomic64/reference/README.md',
                *(f'{_SUITE}/atomic64/{name}' for name in (
                    'run.py', 'A05-min.cso', 'A06-min.cso', 'manifest.json',
                    'reference/inputs.json', 'reference/collect.py', 'reference/pipeline.py'))),
            reports=_references(
                'daniel-plan/atomic64/decisions.md', 'daniel-plan/atomic64/reference/results.json',
                'daniel-plan/atomic64/reference/pipeline.json',
                *(f'{_REPORT}-5b-{name}.json' for name in ('isolation', 'postfilter', 'validation'))),
            control_logs=_references(
                *(f'build-{cpu}/meson-logs/phase5b-validation-controls.console' for cpu in _ARCHES),
                *(f'{_STAGE}/5b/minimal/4.0b4-{cpu}-nohooks-{case}-min-1.log'
                  for cpu in _ARCHES for case in ('A05', 'A06')))),
        '5C': dict(
            test='packed-uav', scope=scope,
            decision='Keep D3D11 B4 typed loads and stores disabled. Preserve B4 sampling '
                     'and both B5 typed formats. Retain the separate D3D12 restrictions.',
            findings={
                'typed_load': 'Forced B4 loads returned A,R,G,B. Red 0x0f00 read as green.',
                'typed_store': 'D3DMetal used identity ABGR4 views. Stores rotated left '
                               'four bits, giving 0xf00f and 0x00f0 for 0xff00 and 0x000f.',
                'controls': 'B4 sampling and B5G6R5 and B5G5R5A1 typed access worked. '
                            'The same forced B4 access worked on x86_64 GPTK 3.0.',
            },
            uncertainties=['The first affected release is unknown.',
                           'Metal validation rejected writes to the swizzled child view. '
                           'No supported correction has been demonstrated.', gaps],
            reproducers=_references(
                'daniel-plan/packed/README.md', 'daniel-plan/packed/metal/README.md',
                *(f'{_SUITE}/packed/{name}' for name in (
                    'run.py', 'dxbc/original.cso', 'dxbc/load.cso', 'dxbc/store.cso',
                    'dxbc/sample.cso', 'd12/run.py', 'metal/collect.py'))),
            reports=_references(
                f'{_REPORT}-5c-isolation.json', f'{_REPORT}-5c-validation.json',
                'daniel-plan/packed/d12/runs/matrix/results.json',
                'daniel-plan/packed/metal/matched/manifest.json'),
            control_logs=_references(
                *(f'build-{cpu}/meson-logs/phase5c-validation-1.console' for cpu in _ARCHES),
                *(f'{_STAGE}/5c/matrix/{version_cpu}-nohooks-load-store-srv-1.log'
                  for version_cpu in ('4.0b4-x86_64', '4.0b4-arm64', '3.0-x86_64')),
                *(f'daniel-plan/packed/metal/child-validation/{cpu}-1.log' for cpu in _ARCHES))),
    }
