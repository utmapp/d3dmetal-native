#!/usr/bin/env python3
"""Run Phase 5B in isolated processes. A completed mismatch always exits nonzero."""
import argparse
from collections import Counter
import importlib.util
import json
import os
from pathlib import Path
import re
import subprocess as sp
import sys
import uuid

sys.dont_write_bytecode = True
import fixtures
import hosts

HERE = Path(__file__).resolve().parent
ROOT = hosts.ROOT
sys.path.insert(0, str(HERE.parent))
spec = importlib.util.spec_from_file_location('phase5', HERE.parent / 'run-phase5-regression.py')
base = importlib.util.module_from_spec(spec)
spec.loader.exec_module(base)
MODES = ('wrapped', 'direct', 'nohooks')
VERSION = '4.0b4'
ORDER = [12, 3, 4, 5, 6, 7, 8, 9, 10, 11, 1, 2]


def cases(suite, version):
    if suite == 'repro':
        for case in (5, 6):
            yield case, ('min',)
        return
    if suite in ('matrix', 'verify'):
        for case in ORDER:
            yield case, ()
        for case in (5, 6, 7):
            yield case, ('table',)
        if version == VERSION:
            for case in (6, 7, 9):
                yield case, ('max',)
            for case in (5, 6, 7, 8, 9, 10):
                yield case, ('metal3',)
        return
    for flags in (('min',), ('large',), ('table', 'min'), ('table', 'large'),
                  ('min', 'large'), ('min', 'metal3'), ('table', 'metal3'),
                  ('min', 'repeat'), ('min', 'validation')):
        for case in (5, 6):
            yield case, flags
    for case in (7, 8, 9, 10):
        yield case, ('validation',)
    for case in (7, 8, 9, 10):
        yield case, ('min',)


def execute(cpu, version, fw, mode, case, flags, folder, trial):
    key = '-'.join([version, cpu, mode, f'A{case:02}', *flags, str(trial)])
    binary = Path('build-' + cpu) / 'tests/d3d12-atomic64-test'
    args = [str(binary), '--diagnostic', f'A{case:02}']
    if mode != 'wrapped':
        args.append('--direct')
    if case == 1 or 3 <= case <= 10:
        name = f'A{case:02}' + ('-min' if 'min' in flags else '') + '.cso'
        path = HERE / name
        if 'max' in flags:
            path = HERE / 'reference' / f'A{case:02}-max.cso'
            args.append('--max-control')
        args.extend(['--shader', str(path.relative_to(ROOT))])
    args.extend('--' + f for f in flags if f in ('large', 'table', 'repeat'))
    controls = dict(hosts.environment(cpu, mode == 'nohooks'), DMN_LOG='info',
                    D3DMETAL_FRAMEWORK_PATH=fw['path'])
    if 'metal3' in flags:
        controls['D3DM_MTL4'] = '0'
    if 'validation' in flags:
        controls.update(MTL_DEBUG_LAYER='1', DMN_LOG='trace')
    if 'repeat' in flags:
        suffix = 'org.dmn.phase5b.' + uuid.uuid4().hex
        controls['DIRHELPER_USER_DIR_SUFFIX'] = suffix
        cache = Path(base.get('getconf', 'DARWIN_USER_CACHE_DIR')) / suffix
        base.require(not cache.exists(), 'cache already exists')
    log = folder / (key + '.log')
    with log.open('x') as output:
        try:
            rc = sp.run(args, env=dict(base.ENV, **controls), stdout=output, stderr=sp.STDOUT,
                        timeout=60).returncode
        except sp.TimeoutExpired:
            rc = 124
    row = dict(cpu=cpu, version=version, mode=mode, case=case, flags=flags, trial=trial,
               log=str(log.relative_to(ROOT)), sha256=hosts.sha(log), exit=rc,
               args=args, environment=controls)
    if 'repeat' in flags:
        row['cache'] = dict(path=str(cache), fresh=True,
                            files={str(p.relative_to(cache)):p.stat().st_size
                                   for p in cache.glob('d3dm/**/*') if p.is_file()})
    print(key, rc, flush=True)
    return row


def schedule(suite, inventory):
    for version in [VERSION] + (['3.0', '4.0b2', '4.0b3'] if suite in ('matrix','verify') else []):
        for cpu in hosts.CPUS:
            if cpu not in inventory[version]['slices']:
                continue
            for mode in MODES if suite != 'details' else ('nohooks',):
                for case, flags in cases(suite, version):
                    # A08 provokes a Metal compiler service error. The independent
                    # pipeline probe already repeats it three times per slice.
                    reps = 3 if (suite != 'verify' and (case in (5, 6) or
                                (not flags and case in (3,7,9,10,11,12)) or flags == ('table',))) else 1
                    for trial in range(1, reps+1):
                        yield version, cpu, mode, case, flags, trial


def collect(suite, label):
    os.chdir(ROOT)
    fixtures.verify(HERE)
    base.require(base.digest(base.DMG) == base.SHA, 'unexpected disk image')
    volume = base.mounted_image()
    base.require(volume, 'attach the original evaluation dmg read-only')
    framework, info = base.framework(volume)
    inventory = hosts.inventory()
    base.require(str(framework) == inventory[VERSION]['path'], 'wrong beta 4 image')
    manifest = json.loads((HERE/'manifest.json').read_text())
    base.require(inventory[VERSION]['resources_sha256']['libdxcompiler.dylib'] ==
                 manifest['compiler_sha256'], 'unexpected compiler')
    dest = ROOT/'build-phase5-staging/5b'/label
    dest.mkdir(parents=True, exist_ok=False)
    meta = dict(suite=suite, framework=info, versions=inventory, host=base.metadata(),
                dmg_sha256=base.SHA, builds={}, scripts={name:hosts.sha(HERE/name) for name in
                ['run.py','hosts.py','fixtures.py','manifest.json']})
    for cpu in hosts.CPUS:
        build = ROOT / ('build-' + cpu)
        exe = build/'tests/d3d12-atomic64-test'
        base.require(hosts.output('lipo','-archs',exe) == cpu, 'wrong test architecture')
        staged = hosts.STAGE/cpu
        entry = json.loads((staged/'build.json').read_text())
        base.require(entry['standard_sha256'] == hosts.sha(build/hosts.LIB) and
                     entry['disabled_sha256'] == hosts.sha(staged/hosts.LIB) and
                     entry['source_sha256'] == hosts.sha(ROOT/'src/dmn_init.cpp'),
                     'rebuild standard and diagnostic hosts')
        meta['builds'][cpu] = dict(entry, test_sha256=hosts.sha(exe))
    base.save(dest/'meta.json', meta)
    exits = Counter()
    with (dest/'runs.jsonl').open('x') as output:
        for version, cpu, mode, case, flags, trial in schedule(suite, inventory):
            row = execute(cpu, version, inventory[version], mode, case, flags, dest, trial)
            output.write(json.dumps(row)+'\n')
            output.flush()
            exits[row['exit']] += 1
    base.require(base.digest(base.DMG) == base.SHA, 'image changed')
    base.save(dest/'complete.json', dict(exits=exits, dmg_sha256=base.SHA))
    print('Recorded', sum(exits.values()), 'processes in', dest, dict(exits))
    return int(any(exits))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('suite', choices=['repro','matrix','details','verify'])
    parser.add_argument('label', type=lambda s: s if re.fullmatch(r'[A-Za-z0-9_-]+',s) else parser.error('invalid label'))
    a = parser.parse_args()
    sys.exit(collect(a.suite, a.label))
