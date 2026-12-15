#!/usr/bin/env python3
"""Build and collect a standalone D3D12 Phase 5C matrix in a new local directory."""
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
SUITE = HERE.parents[1]
sys.path[:0] = [str(SUITE / 'atomic64'), str(SUITE)]
import hosts

spec = importlib.util.spec_from_file_location('phase5', SUITE / 'run-phase5-regression.py')
base = importlib.util.module_from_spec(spec)
spec.loader.exec_module(base)
ROOT = base.ROOT
RUNS = ROOT / 'build-phase5-staging/5c/d12'
FORMATS = ('B4G4R4A4', 'B5G6R5', 'B5G5R5A1')
STAGES = ('SampleCS', 'LoadCS', 'StoreCS')
VERSION = '4.0b4'
MODES = ('wrapped', 'direct', 'nohooks')


def build(cpu, dest):
    standard = ROOT / ('build-' + cpu) / hosts.LIB
    staged = hosts.STAGE / cpu
    b = json.loads((staged / 'build.json').read_text())
    base.require(hosts.sha(standard) == b['standard_sha256'] and
                 hosts.sha(staged / hosts.LIB) == b['disabled_sha256'] and
                 hosts.sha(ROOT / 'src/dmn_init.cpp') == b['source_sha256'], 'stale 5B host')
    exe = dest / ('probe-' + cpu)
    cmd = ['clang++', '-arch', cpu, '-Itests', '-Iinclude', '-Iinclude/native/windows',
           '-isystem', 'include/native/directx', '-Isrc', '-Isubprojects/directx-native/include',
           '-std=c++17', '-Wall', '-Wextra', '-O2', '-DWIDL_EXPLICIT_AGGREGATE_RETURNS=1',
           str(HERE / 'probe.cpp'), str(standard), '-o', str(exe)]
    if cpu == 'x86_64':
        cmd.insert(3, '-mmacosx-version-min=14.0')
    sp.run(cmd, check=True, env=base.ENV)
    base.require(base.get('lipo', '-archs', exe) == cpu, 'incorrect architecture')
    return dict(build=cmd, exe_sha256=hosts.sha(exe), standard_sha256=b['standard_sha256'],
                disabled_sha256=b['disabled_sha256'])


def record(folder, name, cpu, args, settings):
    cmd = ['./probe-' + cpu, *args]
    log = folder / (name + '.log')
    with log.open('x') as out:
        try:
            rc = sp.run(cmd, cwd=folder, env=dict(base.ENV, **settings), stdout=out,
                        stderr=sp.STDOUT, timeout=45).returncode
        except sp.TimeoutExpired:
            rc = 124
    print(name, rc, flush=True)
    return dict(command=cmd, env=settings, log=log.name, sha256=hosts.sha(log), exit=rc)


def main(label):
    os.chdir(ROOT)
    base.require(base.digest(base.DMG) == base.SHA, 'unexpected image')
    volume = base.mounted_image()
    base.require(volume, 'expected mounted beta 4 image')
    framework, info = base.framework(volume)
    versions = hosts.inventory()
    base.require(str(framework) == versions[VERSION]['path'], 'framework mismatch')
    folder = RUNS / label
    folder.mkdir(parents=True, exist_ok=False)
    metadata = dict(host=base.metadata(), image=info, sha256=base.SHA, versions=versions,
                    sources={n: hosts.sha(HERE / n) for n in ('probe.cpp', 'probe.hlsl', 'run.py')},
                    builds={cpu: build(cpu, folder) for cpu in hosts.CPUS})
    env = dict(hosts.environment('arm64', False), DMN_LOG='info', D3DMETAL_FRAMEWORK_PATH=str(framework))
    metadata['compile'] = record(folder, 'compile', 'arm64', ['--compile', str(HERE / 'probe.hlsl')], env)
    base.require(metadata['compile']['exit'] == 0, 'failed compile')
    metadata['shaders'] = {n: hosts.sha(folder / (n + '.cso')) for n in STAGES}
    base.save(folder / 'meta.json', metadata)
    exits = Counter()
    with (folder / 'runs.jsonl').open('x') as rows:
        for version in (VERSION, '3.0', '4.0b2', '4.0b3'):
            for cpu in hosts.CPUS:
                if cpu not in versions[version]['slices']:
                    continue
                for mode in MODES:
                    env = dict(hosts.environment(cpu, mode == 'nohooks'), DMN_LOG='info',
                               D3DMETAL_FRAMEWORK_PATH=versions[version]['path'])
                    for fmt in FORMATS:
                        for trial in range(1, 4):
                            key = f'{version}-{cpu}-{mode}-{fmt}-{trial}'
                            args = ['wrapped' if mode == 'wrapped' else 'direct', fmt]
                            row = record(folder, key, cpu, args, env)
                            row.update(cpu=cpu, version=version, mode=mode, fmt=fmt, trial=trial)
                            rows.write(json.dumps(row) + '\n')
                            rows.flush()
                            exits[row['exit']] += 1
    base.require(base.digest(base.DMG) == base.SHA, 'image changed')
    base.save(folder / 'complete.json', dict(exits=exits, sha256=base.SHA))
    print('Process exits', exits)
    return int(any(exits))


if __name__ == '__main__':
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('label')
    label = ap.parse_args().label
    if not re.fullmatch(r'[a-zA-Z0-9_-]+', label):
        ap.error('invalid label')
    sys.exit(main(label))
