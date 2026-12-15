#!/usr/bin/env python3
"""Collect or replay the isolated Phase 5D fence lifecycle matrix. Python 3.9+."""
import argparse
from collections import Counter
import importlib.util
from itertools import product
import json
import os
from pathlib import Path
import re
import sys

sys.dont_write_bytecode = True
HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
spec = importlib.util.spec_from_file_location('phase5', HERE.parent / 'run-phase5-regression.py')
base = importlib.util.module_from_spec(spec)
spec.loader.exec_module(base)
require = base.require
STAGE = base.ROOT / 'build-phase5-staging/5d'
CASES = tuple(f'F{i:02}' for i in range(1, 11))
ITERATIONS = (100, 500, 1000)
FULL = list(product(base.ARCHES, CASES, ITERATIONS))
STAGES = ('warm', 'immediate', 'drained')
KINDS = ('producers', 'imports', 'buffers', 'queues', 'allocators', 'lists', 'drains',
         'keepalives', 'mappings', 'backings', 'owned_fds', 'handles', 'jobs')
COUNTERS = tuple(f'{k}_{action}' for k in KINDS for action in ('created', 'released')) + (
    'submitted', 'completed', 'ring_busy', 'timeouts', 'errors')
ANALYTICS = 'Context leak detected, CoreAnalytics returned false'
DIRECT = ('D3D12CreateDevice', 'CreateCommandQueue', 'Release', 'Signal')


def check_role(rows, case, count, role, control):
    rounds = 12 if control == 'series' else 1
    require(tuple(r['stage'] for r in rows) == ('warm',) + STAGES[1:] * rounds,
            f'{role} checkpoints')
    for i, row in enumerate(rows):
        require(all(type(row[k]) is int and row[k] >= 0
                    for k in COUNTERS + ('executing', 'fds', 'bytes')), 'invalid counters')
        require(row['bytes'] and row['fds'] and not row['errors'] and not row['timeouts'],
                'missing process counter or fence error')
        require(row['executing'] <= 1 and row['completed'] <= row['submitted'], 'invalid progress')
        if i:
            require(all(row[k] >= rows[i-1][k] for k in COUNTERS), 'counter regressed')

        # Fresh process, eight warmup iterations. Liveness probes submit one
        # unshared queue Signal per round after taking the immediate sample.
        n = 8 + count * ((i+1)//2)
        producers = n if role == 'parent' and case not in ('F01', 'F10') else 0
        imports = n if role == 'child' else 0
        helpers = producers if case in ('F05', 'F06', 'F07', 'F08') else 0
        submitted = helpers * (17 if case == 'F07' else 1)
        buffers = producers if case != 'F09' else 0
        handles = producers if case in ('F03', 'F07', 'F08', 'F09') else 0
        keep = submitted + imports + (n if case == 'F09' else 0)
        if case not in ('F09', 'F10'):
            # GPU producers also run 64 unshared copy submissions per
            # checkpoint to retire deferred Metal references.
            keep += (65 if helpers else 1) * (1 + i//2)
        expected = dict(producers=producers, imports=imports, buffers=buffers, backings=buffers,
                        lists=helpers, queues=helpers, drains=helpers, allocators=8*helpers,
                        handles=handles, owned_fds=producers+imports, mappings=producers+imports,
                        keepalives=keep)
        require(row['submitted'] == submitted and row['ring_busy'] <= submitted-helpers,
                'wrong helper submission or busy allocator count')
        for k, value in expected.items():
            actual = row[k+'_created']
            require(actual == value, f"{role} {row['stage']} expected {value} {k}, got {actual}")
        if row['stage'] != 'immediate':
            require(row['jobs_created'] == producers+imports and not row['executing'] and
                    row['completed'] == submitted, 'undrained work')
            for k in KINDS:
                require(row[k+'_created'] == row[k+'_released'], f'outstanding {k}')
    warm, immediate, drained = rows[0], rows[-2], rows[-1]
    if control == 'gate':
        require(drained['ring_busy'] > warm['ring_busy'], 'gate did not exercise an in-flight slot')
    growth = {k: drained[k]-warm[k] for k in ('fds', 'bytes')}
    if 'F02' <= case <= 'F08' and count >= 100:
        require(growth['fds']*100 <= 25*count, 'D3D12 shared-fence descriptor budget exceeded')
    data = dict(warm=warm, immediate=immediate, drained=drained, growth=growth)
    if rounds > 1:
        data['series'] = rows
    return data


def verify(text, case, count, image, control=''):
    roles = ['parent', 'child'] if case == 'F08' else ['parent']
    for prefix, value in [('loading D3DMetal: ', image), ('calling GFXT_Initialize ', '(host version=5)'),
                          ('CreateAllocationInterface(', 'requested=3, supplied=2)')]:
        require(re.findall(re.escape(prefix)+r'(.*)$', text, re.M) == [value]*len(roles),
                'wrong or missing '+prefix)
    require('d3dmetal-native:err:' not in text and 'd3dmetal-native:warn: fence:' not in text,
            'wrapper diagnostic requires review')
    direct = case == 'F10'
    require(('PHASE5D: Metal swizzles disabled' in text) == direct and
            (' device selector(s) on ' in text) != direct and
            ('hooks: patched D3D' in text) != direct, 'unexpected hook state')
    owners = re.findall(r'^FENCE-DIRECT (\w+) image=(.*)$', text, re.M)
    require(Counter(owners) == Counter((m, image) for m in DIRECT if direct), 'direct providers')
    require(re.findall(r'^FENCE-CONTROL (.*)$', text, re.M) == ([control] if control else []),
            'control mismatch')
    passes = re.findall(r'^FENCE-PASS (.*)$', text, re.M)
    require(Counter(passes) == Counter(f'id={case} iterations={count} role={r}' for r in roles),
            'missing or incorrect PASS evidence')
    samples = [json.loads(s) for s in re.findall(r'^FENCE-SAMPLE (.*)$', text, re.M)]
    require(len(samples) == text.count('FENCE-SAMPLE') and
            {s['role'] for s in samples} == set(roles), 'sample count or unexpected role')
    return {r: check_role([s for s in samples if s['role'] == r], case, count, r, control)
            for r in roles}


def command(label, cpu, case, count, control):
    exe = 'lifecycle-direct' if case == 'F10' else 'lifecycle'
    args = [str((STAGE / label / cpu / exe).relative_to(base.ROOT)), case, str(count)]
    if control:
        args.append('--'+control)
    return dict(cpu=cpu, case=case, iterations=count, args=args, log=f'{cpu}-{case}-{count}.log')


def collect(folder, label, schedule, control):
    volume = base.mounted_image()
    require(volume and base.digest(base.DMG) == base.SHA, 'expected mounted original beta 4 image')
    fw, identity = base.framework(volume)
    builds = {}
    for cpu in dict.fromkeys(job[0] for job in schedule):
        root = STAGE / label / cpu
        build = builds[cpu] = json.loads((root/'build.json').read_text())
        for name in ('lifecycle', 'lifecycle-direct'):
            require(base.get('lipo', '-archs', root/name) == cpu and
                    base.digest(root/name) == build['binaries'][name], 'wrong binary '+str(root/name))
        require(base.digest(root/'cpu-controls') == build['control_sha256'] and
                base.digest(root/'controls.log') == build['controls_log_sha256'] and
                'FENCE-CONTROLS: PASS' in (root/'controls.log').read_text(),
                'missing CPU controls for '+cpu)
        for name, digest in build['sources'].items():
            require(base.digest(Path(name)) == digest, 'stale build: '+name)
    overrides = dict(DMN_LOG='info', D3DMETAL_FRAMEWORK_PATH=str(fw))
    meta = dict(host=base.metadata(), framework=identity, builds=builds, control=control, env=overrides,
                schedule=schedule, dmg_sha256=base.SHA, runner_sha256=base.digest(Path(__file__)))
    folder.mkdir()
    base.save(folder/'meta.json', meta)
    env = dict(base.ENV, **overrides)
    with (folder/'runs.jsonl').open('x') as output:
        for job in schedule:
            row = command(label, *job, control)
            log = folder / row['log']
            rc = base.record(row['args'], log, env, timeout=600)
            output.write(json.dumps(dict(row, exit=rc, sha256=base.digest(log)))+'\n')
            output.flush()
    require(base.mounted_image() == volume and base.digest(base.DMG) == base.SHA, 'image drift')
    for cpu, build in builds.items():
        for name, digest in build['binaries'].items():
            require(base.digest(STAGE / label / cpu / name) == digest, 'binary drift')
    base.save(folder/'complete.json', dict(dmg_after=base.SHA, mount_preserved=True))


def analyze(folder, label):
    meta = json.loads((folder/'meta.json').read_text())
    complete = json.loads((folder/'complete.json').read_text())
    require(meta['dmg_sha256'] == complete['dmg_after'] == base.SHA and complete['mount_preserved']
            and meta['host']['directx_native'] == base.PIN, 'wrong image or dependency')
    framework = meta['framework']
    version = framework['version']
    require(framework['read_only'] and str(version['BuildVersion']) == '2' and
            version['CFBundleVersion'] == '4.0b4', 'wrong framework')
    image = framework['path']+'/Versions/A/D3DMetal'
    schedule = [tuple(job) for job in meta['schedule']]
    require(schedule and len(schedule) == len(set(schedule)), 'empty or duplicate schedule')
    allowed = set(product(base.ARCHES, CASES, (1, *ITERATIONS)))
    require(set(schedule) <= allowed and set(meta['builds']) == {job[0] for job in schedule},
            'invalid matrix identities')
    for cpu, build in meta['builds'].items():
        require(build['cpu'] == cpu and set(build['binaries']) == {'lifecycle', 'lifecycle-direct'}
                and build['sources'], 'unexpected build metadata')
    records = [json.loads(s) for s in (folder/'runs.jsonl').read_text().splitlines()]
    require(len(records) == len(schedule), 'incomplete collection')
    totals = Counter()
    errors = []
    for row, job in zip(records, schedule):
        cmd = command(label, *job, meta['control'])
        require(all(row[k] == v for k, v in cmd.items()), 'mismatched command or log')
        log = folder / row['log']
        require(base.digest(log) == row['sha256'], 'changed log '+str(log))
        text = log.read_text(errors='replace')
        row['coreanalytics'] = text.count(ANALYTICS)
        totals[row['cpu']] += row['coreanalytics']
        try:
            require(row['exit'] == 0, f"exit {row['exit']}")
            row['roles'] = verify(text, row['case'], row['iterations'], image, meta['control'])
        except (ValueError, RuntimeError, KeyError, TypeError) as exc:
            errors.append(row['log']+': '+str(exc))
    full = set(schedule) == set(FULL) and not meta['control']
    status = 'blocked' if errors else 'pass' if full else 'partial'
    return dict(status=status, errors=errors, coreanalytics=totals, runs=records,
                metadata=meta, **complete)


def main():
    os.chdir(base.ROOT)
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('label', type=base.label, help='build label')
    p.add_argument('--capture', type=base.label, default='matrix', help='fresh directory under label')
    p.add_argument('--analyze', action='store_true', help='recheck saved logs offline')
    p.add_argument('--cpus', choices=base.ARCHES, nargs='+', default=base.ARCHES)
    p.add_argument('--cases', choices=CASES, nargs='+', default=CASES)
    p.add_argument('--iterations', type=int, choices=(1, *ITERATIONS), nargs='+', default=ITERATIONS)
    controls = p.add_mutually_exclusive_group()
    for mode in ('gate', 'submit', 'batch', 'series'):
        controls.add_argument('--'+mode, dest='control', action='store_const', const=mode, default='')
    args = p.parse_args()
    folder = STAGE / args.label / args.capture
    if not args.analyze:
        allowed = {'gate': {'F07'}, 'submit': {'F10'}, 'batch': {'F10'}, 'series': {'F05', 'F06'}}
        if args.control and not set(args.cases) <= allowed[args.control]:
            p.error('use --gate with F07, --submit/--batch with F10 or --series with F05/F06')
        schedule = list(product(args.cpus, args.cases, args.iterations))
        if len(set(schedule)) != len(schedule):
            p.error('duplicate runs')
        collect(folder, args.label, schedule, args.control)
    report = analyze(folder, args.label)
    if not args.analyze:
        base.save(folder/'summary.json', report)
    print(report['status'], folder, len(report['runs']), 'runs, CoreAnalytics', dict(report['coreanalytics']))
    for error in report['errors']:
        print(error)
    return int(bool(report['errors']))


if __name__ == '__main__':
    sys.exit(main())
