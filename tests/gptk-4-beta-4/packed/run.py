#!/usr/bin/env python3
"""Collect packed D3D11 readbacks. A failed dispatch or mismatch exits nonzero."""
import argparse
from collections import Counter
import importlib.util
import json
import os
from pathlib import Path
import re
import subprocess as sp
import sys

sys.dont_write_bytecode = True
HERE = Path(__file__).resolve().parent
SUITE = HERE.parent
sys.path.extend([str(SUITE), str(SUITE / 'atomic64')])
import hosts

spec = importlib.util.spec_from_file_location('phase5', SUITE / 'run-phase5-regression.py')
base = importlib.util.module_from_spec(spec)
spec.loader.exec_module(base)
ROOT = base.ROOT
STAGE = ROOT / 'build-phase5-staging/5c'
BETA = '4.0b4'
MODES = ('wrapped', 'direct', 'nohooks')
SHADERS = ('original', 'load', 'store', 'sample')


def cases():
    for order in ('4', '6', '5', '654'):
        yield 'original'+order, order, (), 3
        for op in ('load','store'):
            yield op+order, order, (op,), 3
    for order in ('456', '4645464'):
        yield 'order'+order, order, (), 1
        yield 'fresh'+order, order, ('fresh',), 1
    mixed = ('load', 'store', 'srv')
    for api in [(), ('device3',)]:
        for desc in [(), ('explicit',)]:
            variant = api + desc
            for usage in [(), ('srv',)]:
                opts = ('load','store') + usage + variant
                yield '-'.join(opts), '654', opts, 3 if not variant else 1
    yield 'fresh-mixed', '4645464', mixed+('fresh',), 1
    yield 'reused-mixed', '4645464', mixed, 1
    yield 'explicit-original', '654', ('explicit',), 1
    yield 'metal3-original', '654', ('metal3',), 1
    yield 'metal3-mixed', '654', mixed+('metal3',), 1
    yield 'local-original', '654', ('local',), 1
    yield 'local-mixed', '654', mixed+('local',), 1


def schedule(versions):
    for version in (BETA,'3.0','4.0b2','4.0b3'):
        for cpu in hosts.CPUS:
            if cpu not in versions[version]['slices']:
                continue
            for mode in MODES:
                for label, order, opts, reps in cases():
                    for trial in range(1, reps+1):
                        yield version, cpu, mode, label, order, opts, trial
    if 'x86_64' in versions['3.0']['slices']:
        for cpu in hosts.CPUS:
            for label, opts in [('original', ()), ('mixed', ('load','store','srv'))]:
                for trial in range(1, 4):
                    yield BETA, cpu, 'nohooks', 'older-'+label, '654', opts+('older',), trial


def command(folder, versions, version, cpu, mode, label, order, opts, trial):
    key = f'{version}-{cpu}-{mode}-{label}-{trial}'
    env = dict(hosts.environment(cpu, mode == 'nohooks'), DMN_LOG='info',
               D3DMETAL_FRAMEWORK_PATH=versions[version]['path'])
    if 'metal3' in opts:
        env['D3DM_MTL4'] = '0'
    args = [f'build-{cpu}/tests/packed-uav-test', '--diagnostic', order]
    if mode != 'wrapped':
        args.append('--direct')
    args.extend('--'+opt for opt in opts if opt not in ('metal3','local','older'))
    capture = folder / f'{version}-{cpu}-{mode}-compiler'
    if 'local' in opts:
        args.extend(['--capture', str(capture.relative_to(ROOT))])
    else:
        shaders = folder / '3.0-x86_64-nohooks-compiler' if 'older' in opts else HERE / 'dxbc'
        args.extend(['--shaders', str(shaders.relative_to(ROOT))])
    return dict(log=key+'.log', version=version, cpu=cpu, mode=mode, case=label, order=order,
                flags=list(opts), trial=trial, args=args, environment=env)


def collect(label):
    os.chdir(ROOT)
    base.require(base.digest(base.DMG) == base.SHA, 'unexpected evaluation image')
    volume = base.mounted_image()
    base.require(volume, 'expected original, read-only beta 4 mount')
    fw, info = base.framework(volume)
    versions = hosts.inventory()
    base.require(str(fw) == versions[BETA]['path'], 'framework mismatch')
    folder = STAGE / label
    folder.mkdir(parents=True, exist_ok=False)
    meta = dict(host=base.metadata(), versions=versions, beta4=info, dmg_sha256=base.SHA, builds={},
                sources={name:hosts.sha(HERE/name) for name in ('run.py','../atomic64/hosts.py')},
                fixtures={name:hosts.sha(HERE/'dxbc'/(name+'.cso')) for name in SHADERS})
    for cpu in hosts.CPUS:
        normal = ROOT/('build-'+cpu)
        test = normal/'tests/packed-uav-test'
        staged = hosts.STAGE/cpu
        build = json.loads((staged/'build.json').read_text())
        base.require(hosts.output('lipo','-archs',test) == cpu and
                     build['standard_sha256'] == hosts.sha(normal/hosts.LIB) and
                     build['disabled_sha256'] == hosts.sha(staged/hosts.LIB) and
                     build['source_sha256'] == hosts.sha(ROOT/'src/dmn_init.cpp'),
                     'unexpected architecture or stale host')
        meta['builds'][cpu] = dict(build, test_sha256=hosts.sha(test))
    base.save(folder/'meta.json', meta)
    exits = Counter()
    with (folder/'runs.jsonl').open('x') as output:
        for case in schedule(versions):
            row = command(folder, versions, *case)
            log = folder / row['log']
            args = row['args']
            if '--capture' in args:
                Path(args[-1]).mkdir(exist_ok=True)
            with log.open('x') as dest:
                try:
                    rc = sp.run(args, env=dict(base.ENV, **row['environment']), stdout=dest,
                                stderr=sp.STDOUT, timeout=60).returncode
                except sp.TimeoutExpired:
                    rc = 124
            exits[rc] += 1
            output.write(json.dumps(dict(row, exit=rc, sha256=hosts.sha(log)))+'\n')
            output.flush()
            if rc not in [0,1] or 'PACKED: removed=00000000' not in log.read_text():
                print('incomplete', row['log'], rc, flush=True)
            if sum(exits.values()) % 50 == 0:
                print(row['log'], dict(exits), flush=True)
    base.require(base.digest(base.DMG) == base.SHA, 'image changed')
    for cpu, build in meta['builds'].items():
        base.require(build['test_sha256'] == hosts.sha(ROOT/f'build-{cpu}/tests/packed-uav-test'),
                     'executable changed')
    base.save(folder/'complete.json', dict(dmg_sha256=base.SHA, exits=exits))
    print(folder, sum(exits.values()), dict(exits))
    return int(any(exits))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('label', type=lambda s: s if re.fullmatch(r'[A-Za-z0-9_-]+',s) else parser.error('invalid label'))
    sys.exit(collect(parser.parse_args().label))
