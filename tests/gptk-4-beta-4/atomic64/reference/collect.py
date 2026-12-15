#!/usr/bin/env python3
"""Run the standalone compiler control in fresh processes, preserving rejection codes."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import plistlib
import re
import subprocess as sp
import sys

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[3]


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def collect(framework, folder):
    resources = framework.resolve() / 'Versions/A/Resources'
    library = resources / 'libmetalirconverter.dylib'
    version = plistlib.loads((resources / 'version.plist').read_bytes())
    slices = sp.check_output(['lipo', '-archs', library], text=True).split()
    sp.run([sys.executable, HERE.parent / 'fixtures.py'], check=True)
    folder.mkdir(parents=True, exist_ok=False)
    source = HERE / 'converter.cpp'
    # A01 is a separate CS 5.0 control. Only A03 through A10 have minimal pairs.
    inputs = sorted(HERE.parent / f'A{case:02}{suffix}.cso'
                    for case in range(3, 11) for suffix in ('', '-min'))
    if not all(p.is_file() for p in inputs):
        raise RuntimeError('expected 16 isolated fixture files')
    for name, header in [('A11', 'cs66b.h'), ('A12', 'cs66.h')]:
        text = (ROOT / 'tests/shaders/a64sh' / header).read_text().split('[] = {')[1]
        path = folder / (name + '.cso')
        path.write_bytes(bytes(int(x, 16) for x in re.findall(r'0x([0-9a-fA-F]{2})', text)))
        inputs.append(path)

    info = dict(framework=version, library=str(library), library_sha256=digest(library),
                probe_sha256=digest(source), collector_sha256=digest(Path(__file__)),
                inputs={p.name: digest(p) for p in inputs}, signatures={}, results={})
    env = {k:v for k,v in os.environ.items() if not k.startswith('DYLD_')}
    rejects = 0
    for cpu in ('x86_64', 'arm64'):
        if cpu not in slices:
            info['results'][cpu] = {'gap':'no converter slice'}
            continue
        binary = folder / ('converter-' + cpu)
        cmd = ['clang++', '-std=c++17', '-Wall', '-Werror', '-arch', cpu, str(source),
               '-L' + str(resources), '-lmetalirconverter', '-Wl,-rpath,' + str(resources),
               '-o', str(binary)]
        sp.run(cmd, check=True, env=env)
        arch = dict(build=cmd, binary_sha256=digest(binary), runs=[])
        info['results'][cpu] = arch
        for binding in ('linear', 'root', 'table'):
            targets = ['default', 'apple9'] if version['CFBundleVersion'] == '4.0b4' else ['default']
            for target in targets:
                for fixture in inputs:
                    args = [binary, fixture, binding] + ([] if target == 'default' else [target])
                    proc = sp.run(args, capture_output=True, text=True, timeout=15, env=env)
                    lines = proc.stdout.splitlines()
                    if proc.stderr or not lines or lines.pop(0) != 'converter=' + str(library):
                        raise RuntimeError(proc)
                    if binding != 'linear':
                        sig = json.loads(lines.pop(0))
                        if sig != info['signatures'].setdefault(binding, sig):
                            raise RuntimeError('inconsistent root signature')
                    if len(lines) != 1 or proc.returncode not in (0, 1):
                        raise RuntimeError(proc)
                    pattern = (r'IRCompilerAllocCompileAndLink error=\d+' if proc.returncode
                               else r'stage=8 metallib_bytes=[1-9]\d*')
                    if not re.fullmatch(pattern, lines[0]):
                        raise RuntimeError(proc)
                    arch['runs'].append(dict(file=fixture.name, binding=binding, target=target,
                                             exit=proc.returncode, output=lines[0]))
                    rejects += proc.returncode
    (folder / 'results.json').write_text(json.dumps(info, indent=2) + '\n')
    print(folder / 'results.json', 'compiler rejections', rejects)
    return int(rejects != 0)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('framework', type=Path)
    parser.add_argument('fresh_output', type=Path)
    args = parser.parse_args()
    sys.exit(collect(args.framework, args.fresh_output))
