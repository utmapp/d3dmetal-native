"""Compare saved Phase 5 runs offline. Never copy Meson's env or argv into the report."""

from collections import Counter
from datetime import datetime
import hashlib
import json
from pathlib import Path
import re

from phase5_footprint import resident_result, valid_resident_bytes
from phase5_results import atomic_control, check_remediation, read_suite, unshared_churn

_SUBSTITUTIONS = {
    'd3d11-sharedbuf': [4096]*2,
    'd3d12-sharedbuf': [4096]*2 + [1048576]*4,
    'heap-import': [131072]*3,
}

_GROUPS = {
    'abi_init_com': 'abi-check com-contract evict-contract smoke smoke-retry exe-identity '
                    'exe-identity-default device device-combined',
    'formats_shaders_pipelines': 'format-caps dxil-container-probe blend-state1 d3d12-minprec '
        'd3d12-dxconv-subroutine dxil-container-bounds d3d12-bary d3d12-native16 '
        'd3d12-atomic64 d3d12-mesh packed-rt packed-sample packed-uav rgb9e5-uav',
    'heap_import_aggregate': 'd3d12-aggregate-direct d3d12-aggregate-wrapped d3d12-heap-address '
        'shadow-heap-forward heap-placed heap-import d3d12-placed-notzeroed import-zerofill import-shims',
    'sharing': 'shared-compute-triangle d3d12-sharedbuf d3d12-lumen-shapes d3d11-sharedbuf '
        'shared-texture shared-contract shared-flags shared-open-preserve shared-srv-sample '
        'shared-srv-sample-no-residency-set shared-reexport present-copy d3d11-variants',
    'synchronization': 'd3d12-fence fence-xapi-d11d12 fence-xapi-d12d11 fence-release-race '
        'fence-gpuwait keyed-mutex event-api fence-events',
    'sparse': 'sparse-tiled sparse-uav sparse-sizing',
    'errors_footprint_stress': 'error-paths shared-footprint lifecycle-churn mt-stress',
}

# Digest of the normalized Phase 5 confirmation manifest, including registration
# overrides, command arguments and timeouts. No local baseline files are needed.
_MANIFEST = '2f14b28d574a3c6925a46faacbdd71c7d202c6b34485058a4c2cefbcaf7b2794'
_IMAGES = {'D3DMetal', 'libmetalirconverter.dylib', 'libdxccontainer.dylib',
           'libdxcompiler.dylib', 'libdxilconv.dylib'}


def verify_manifest(manifest):
    digest = hashlib.sha256(json.dumps(manifest, sort_keys=True).encode()).hexdigest()
    if (digest != _MANIFEST or len({t['cmd'][0] for t in manifest}) != 54 or
            Counter(t['name'] for t in manifest) != Counter(' '.join(_GROUPS.values()).split())):
        raise ValueError('Registration or normalized command/timeout drift from Phase 5')
    return digest


def phase4_exports(tag):
    path = Path(__file__).with_name('phase4'+tag+'-exports.txt')
    return sorted(path.read_text().splitlines())


def _read(path):
    return json.loads(path.read_text())


def _tests(path, expected):
    tests = read_suite(path)
    if Counter(tests.keys()) != Counter(expected):
        raise ValueError(f'{path}: missing or extra results: {set(tests) ^ set(expected)}')
    for i, result in enumerate(tests.values(), 1):
        result['evidence'] = f'{path}#L{i}'
    return tests


def _hooks(path, stage):
    tests = _tests(path, _SUBSTITUTIONS.keys())
    for line in path.read_text().splitlines():
        r = json.loads(line)
        name = r['name'].split(':')[-1]
        log = '\n'.join(r.get(k) or '' for k in ('stdout', 'stderr'))
        test = tests[name]
        sizes = [int(v) for v in re.findall(r'alloc: +\w+ +SUBST (\d+) bytes', log)]
        test['substitutions_bytes'] = sizes
        test['reused_bytes'] = [int(v) for v in re.findall(
            r'consumer buffer reuses cached impostor \(off=\d+ len=(\d+)\)', log)]
        if sorted(sizes) != _SUBSTITUTIONS[name]:
            test['checks'].append('Unexpected allocation substitutions')
        if name == 'd3d11-sharedbuf' and stage == 'final':
            if 4096 not in test['reused_bytes'] or '1024/1024 words matched' not in log:
                test['checks'].append('Missing full 4 KiB alias readback or cache reuse')
    return tests


def _coverage(test):
    samples = [s['percent'] for s in test.get('pressure_samples', [])]
    return dict(cases={r['group']+'/'+r['name']:r['measured'] for r in test['footprint']},
                pressure=dict(samples=len(samples), minimum=min(samples, default=None),
                              maximum=max(samples, default=None)))


def _diff(before, after):
    result = {}
    for name in sorted(before.keys() | after.keys()):
        a, b = before.get(name, {}), after.get(name, {})
        fields = ('status', 'exit_code', 'footprint_status', 'coverage', 'workload',
                  'skips', 'checks', 'readbacks', 'shader_sha256', 'atomic_capabilities',
                  'typed_uav', 'format_capabilities', 'format_support2', 'heap_sizes_bytes',
                  'lifecycle', 'fd_growth_by_kind', 'diagnostic_counts')
        changes = {k: [a.get(k), b.get(k)] for k in fields
                   if a.get(k) != b.get(k)}
        if changes:
            result[name] = changes
    return result


def _resident_statuses(meta, build, path):
    """Cross-check requested exports against their raw logs, not just cached statuses."""
    records = build.get('resident_handles', {})
    statuses = {name: item['status'] for name, item in records.items()}
    for name, item in records.items():
        if item['status'] == 'measured' and not valid_resident_bytes(item.get('bytes')):
            statuses[name] = 'failed'
    if not meta.get('resident_handles_requested'):
        return statuses  # Historical collections predate the standalone protocol.
    if set(records) != {'CreateSharedHandle x1', 'CreateSharedHandle x4'}:
        statuses['export identities'] = 'failed'
    for n in (1, 4):
        name = 'CreateSharedHandle x' + str(n)
        item = records.get(name)
        raw = path(f'-resident-x{n}.txt')
        if (not item or not raw.is_file() or
                (meta.get('phase5e') and item['status'] == 'measured'
                 and raw.read_text().count('SHFP: sampling ') != 1) or
                resident_result(name, raw, item['exit_code']) != item):
            statuses[name] = 'failed'
    return statuses


def _diagnostic_status(issues):
    """Preserve pressure and unsupported exits unless a harder failure occurred."""
    if not issues:
        return 'diagnostic', 0
    if set(issues) == {'incomplete'}:
        return 'incomplete', 77
    if set(issues) <= {'incomplete', 'blocked'}:
        return 'blocked', 2
    return 'blocked', 1


def _candidate_checks(meta, cpu, data, path):
    """Replay the Phase 5E-only evidence. No access to the mounted image is needed."""
    faults = data['requires_attention']
    fw = meta['framework']
    version = fw['version']
    if ([str(version[k]) for k in ('CFBundleVersion','BuildVersion','SourceVersion')] !=
            ['4.0b4','2','44005000000000'] or not fw['read_only'] or
            set(fw['slices']) != _IMAGES or set(fw.get('sha256', {})) != _IMAGES or
            any(sorted(v) != ['arm64','x86_64'] for v in fw['slices'].values()) or
            any(not re.fullmatch('[0-9a-f]{64}', h) for h in fw['sha256'].values())):
        faults.append('framework')
    if not meta.get('sources_unchanged') or not re.fullmatch('[0-9a-f]{64}',meta.get('source_sha256','')):
        faults.append('source drift')
    if set(meta.get('shader_decisions', {})) != {'5B', '5C'}:
        faults.append('missing shader decisions')
    if not meta.get('resident_handles_requested') or not meta.get('per_kind'):
        faults.append('missing supplemental controls')

    build = meta['builds'][cpu]
    outputs = path('-binaries.txt').read_text().splitlines()
    if (build['outputs'] != 65 or len(outputs) != len(set(outputs)) or len(outputs) != 65 or
            any(not s.endswith(' '+cpu) for s in outputs)):
        faults.append('build outputs')
    binary = fw['path']+'/Versions/A/D3DMetal'
    for suffix, marker in [('-abi.json',cpu+', 17/17 slot checks passed'),
                           ('-strict.json','GFXT_Initialize image: '+binary)]:
        for line in path(suffix).read_text().splitlines():
            row = json.loads(line)
            if marker not in (row['stdout']+'\n'+row.get('stderr','')):
                faults.append('preflight/'+row['name'])
    data['groups'] = {group:dict(Counter(data['tests'][n]['status'] for n in names.split()))
                      for group,names in _GROUPS.items()}
    for name, suffix, key, parse in (
            ('unshared_churn', '-unshared.txt', 'unshared_churn_rc', unshared_churn),
            ('atomic_control', '-a05.txt', 'atomic_control_rc', atomic_control)):
        raw = path(suffix)
        item = data[name] = parse(raw.read_text() if raw.is_file() else '',build.get(key))
        item['evidence'] = str(raw)
        if name == 'atomic_control':
            registered = data['tests']['d3d12-atomic64'].get('atomic_capabilities', {})
            if any(item.get('atomic_capabilities', {}).get(k) != v for k,v in registered.items()):
                item['checks'].append('Control and registered OPTIONS9 reports differ')
        if item['checks'] or build.get(key) != 0:
            faults.append(name)


def _acceptance(runs):
    """Both new full runs must qualify independently and use matching inputs."""
    candidates = {base:r for base,r in runs.items() if r['metadata'].get('phase5e')}
    if not candidates:
        return None
    reasons = []
    if len(candidates) != 2:
        reasons.append('Exactly two Phase 5E collections required')
    first = next(iter(candidates.values()))['metadata']
    fields = ('revision','directx_native','source_sha256','changed_file_sha256','framework',
              'shader_decisions','os','host','chip','ram','clang','sdk','meson','ninja','python')
    drift = [k for k in fields if any(r['metadata'][k] != first[k] for r in candidates.values())]
    if drift:
        reasons.append('Different inputs: '+', '.join(drift))
    results = {base:r['status'] for base,r in candidates.items()}
    intermittent = {}
    for base, run in candidates.items():
        if run['status'] != 'checks_passed':
            reasons.append(base+' failed independent checks')
    if len(candidates) == 2:
        one, two = candidates.values()
        if datetime.fromisoformat(one['metadata']['end']) > datetime.fromisoformat(two['metadata']['start']):
            reasons.append('Overlapping or out-of-order collections')
        for cpu, data in one['architectures'].items():
            other = two['architectures'][cpu]
            differences = _diff(data['tests'], other['tests'])
            changed = [name for name, keys in differences.items()
                       if keys.keys() & {'status', 'exit_code', 'skips', 'checks', 'readbacks',
                                         'atomic_capabilities', 'format_capabilities', 'typed_uav'}]
            changed.extend(sorted(set(data['requires_attention']) ^ set(other['requires_attention'])))
            if changed:
                intermittent[cpu] = sorted(set(changed))
        if intermittent:
            reasons.append('Investigate inconsistent outcomes')
    if not next(reversed(candidates.values()))['metadata']['detached']:
        reasons.append('Evaluation image still mounted')
    return dict(status='blocked' if reasons else 'passed', passes=results, reasons=reasons,
                different_inputs=drift, inconsistent_outcomes=intermittent,
                historical=[name for name in runs if name not in candidates],
                executions=sum(sum(a['counts'].values()) for run in candidates.values()
                               for a in run['architectures'].values()))


def compare(args, arches, logs, sha, pin):
    runs, changes = {}, []
    reference = None
    for base in args.runs:
        if base in runs:
            raise ValueError('Duplicate run ' + base)
        per_cpu, issues = {}, []
        meta = _read(logs(arches[0]) / (base+'-run.json'))
        candidate = meta.get('phase5e')
        if candidate and (meta['stage'] != 'final' or meta['tests']):
            raise ValueError(base+' is not a full final collection')
        if meta.get('reused_mount'):
            mount_ok = (not meta.get('detached') and meta.get('mount_preserved') and
                        meta['framework']['read_only'])
        else:
            mount_ok = meta.get('detached') and not meta.get('mount_preserved')
        if (meta['base'] != base or meta['allocation'] != 2 or not meta.get('end') or
                meta['directx_native'] != pin or not mount_ok or
                meta['dmg_sha256'] != sha or meta['dmg_after'] != sha):
            raise ValueError(base+' incomplete run or preflight mismatch')
        for cpu in arches:
            def path(suffix):
                return logs(cpu)/(base+suffix)
            manifest = _read(path('-manifest.json'))
            if reference is None:
                reference = manifest
            if manifest != reference or meta != _read(path('-run.json')):
                raise ValueError(base+' inconsistent manifests or metadata')
            build = meta['builds'][cpu]
            names = meta['tests'] or [t['name'] for t in manifest]
            tests = _tests(path('.json'), names)
            if 'shared-footprint' in tests:
                fp = tests['shared-footprint']
                fp['coverage'] = _coverage(fp)
            if candidate:
                verify_manifest(manifest)
                check_remediation(tests)
                if (fp['footprint_status'] == 'passed' and
                        path('.json').read_text().count('SHFP: sampling ') != 16):
                    fp['checks'].append('Expected sampling evidence for all 16 residents')
            gates = _tests(path('-abi.json'), ['abi-check'])
            gates.update(_tests(path('-strict.json'), ['smoke', 'smoke-retry']))
            faults = [name for name, item in tests.items() if item['checks']]
            faults.extend('preflight/'+n for n, item in gates.items() if item['checks'])
            if not candidate and build.get('unshared_churn_rc'):
                faults.append('unshared-churn')
            statuses = {'resident/'+n: s for n, s in _resident_statuses(meta, build, path).items()}
            faults.extend(n for n, status in statuses.items() if status != 'measured')
            statuses['shared-footprint'] = tests.get('shared-footprint', {}).get('footprint_status')
            if build['suite_rc'] and not faults:
                faults.append('meson')
            issues.extend(statuses.get(n, 'failed') for n in faults)
            data = per_cpu[cpu] = dict(counts=dict(Counter(t['status'] for t in tests.values())),
                requires_attention=faults, preflight=gates, tests=tests,
                artifacts={k:str(path(s)) for k,s in (
                    ('manifest','-manifest.json'), ('options','-options.json'),
                    ('binaries','-binaries.txt'), ('console','.console'), ('log','.txt'),
                    ('metadata','-run.json'))})
            if meta['stage'] != 'diagnostic':
                out = path('-defbuf.txt').read_text()
                ok = (build['defbuf_pass'] and build['defbuf_rc']==0 and 'DEFBUF: PASS' in out
                      and 'shm[0]=0x00001F40 shm[1]=0x00001F41' in out)
                data['default_buffer'] = dict(passed=ok, exit_code=build['defbuf_rc'],
                                              evidence=str(path('-defbuf.txt')))
                if not ok:
                    faults.append('d3d12-defbuf')
                hooks = data['allocation_trace'] = _hooks(path('-hooks.json'),meta['stage'])
                faults.extend('trace/'+n for n,item in hooks.items() if item['checks'])
                if build['hooks_rc'] and not any(t['checks'] for t in hooks.values()):
                    faults.append('trace/meson')
            if meta['stage'] == 'final':
                exported = data['public_exports'] = {}
                for tag,count in [('',80),('-no-tests',79)]:
                    current = path(tag+'-exports.txt')
                    symbols = sorted(current.read_text().splitlines())
                    data['artifacts']['exports'+tag] = str(current)
                    exported['disabled' if tag else 'enabled'] = symbols
                    if len(symbols)!=count or symbols!=phase4_exports(tag):
                        faults.append('exports'+tag)
                if set(exported['enabled']) ^ set(exported['disabled']) != {'_dmn_test_gfxt_host_version'}:
                    faults.append('test-only exports')
            if candidate:
                _candidate_checks(meta, cpu, data, path)
            data['status'] = 'blocked' if faults else 'checks_passed'
            print(base, cpu, data['counts'], 'review', ', '.join(faults) or 'none')
        if runs:
            prior = next(reversed(runs))
            previous = runs[prior]['architectures']
            def supplemental(data):
                return {k:data[k] for k in ('atomic_control', 'unshared_churn') if k in data}
            changes.append(dict(before=prior, after=base,
                differences={c:_diff(previous[c]['tests'], per_cpu[c]['tests']) for c in arches},
                supplemental={c:_diff(supplemental(previous[c]), supplemental(per_cpu[c])) for c in arches}))
        if meta['stage'] == 'diagnostic':
            status, rc = _diagnostic_status(issues)
        else:
            rc = int(any(v['requires_attention'] for v in per_cpu.values()))
            status = 'blocked' if rc else 'checks_passed'
        runs[base] = dict(metadata=meta, architectures=per_cpu, status=status,
            architecture_differences=_diff(*(per_cpu[c]['tests'] for c in arches)))
    acceptance = _acceptance(runs)
    if acceptance and len(runs) > 1:
        status = acceptance['status']
        rc = int(status != 'passed')
        print('Phase 5E',status,acceptance['executions'],'registered executions',
              ', '.join(acceptance['reasons']))
    output = dict(schema=2, allocation=2, baseline=base, status=status, acceptance=acceptance,
                  manifest_sha256=hashlib.sha256(json.dumps(reference, sort_keys=True).encode()).hexdigest(),
                  architecture_order=arches, registered=len(reference), runs=runs, changes=changes)
    if args.output:
        with args.output.open('x') as stream:
            stream.write(json.dumps(output, indent=2, ensure_ascii=False)+'\n')
    return rc
