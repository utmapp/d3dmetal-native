#!/usr/bin/env python3
"""Build the Phase 5D probes after compiling both tests-enabled Meson builds."""
import argparse
import json
from pathlib import Path
import re
import shlex
import subprocess as sp
import sys

sys.dont_write_bytecode = True
HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent / 'atomic64'))
from hosts import CPUS, INSTALL, LIB, ROOT, output, sha

STAGE = ROOT / 'build-phase5-staging/5d'
DISABLED = '    DMN_INFO("PHASE5D: Metal swizzles disabled");'
INSTRUMENT = ('dmn_fence_d3d.cpp', 'dmn_fence.cpp', 'dmn_com_hooks.cpp', 'dmn_share_metal.mm')
PROBES = (HERE / 'lifecycle.cpp', HERE / 'diagnostics.cpp')
CONTROLS = HERE / 'controls.cpp'


def build(cpu, folder):
    normal = ROOT / ('build-' + cpu)
    ninja = ROOT / 'build-tools/bin/ninja'
    commands = [shlex.split(line) for line in
                output(ninja, '-t', 'commands', LIB, cwd=normal).splitlines()]
    link, = [c for c in commands if LIB in c and '-shared' in c]
    compiles = {Path(c[-1]).name: c for c in commands
                if c[-2] == '-c' and c[-1].startswith('../src/')}
    if '-DDMN_BUILD_TESTS' not in compiles['dmn_init.cpp']:
        raise RuntimeError(f'expected tests-enabled build at {normal}')
    inputs = [ROOT / 'src' / name for name in compiles]
    inputs.extend([*PROBES, CONTROLS, Path(__file__).resolve(), ROOT / 'src/dmn_fence_diag.h',
                   ROOT / 'src/dmn_fence_d3d.h', ROOT / 'src/dmn_hook.h', ROOT / 'src/dmn_share.h'])
    inputs.extend(ROOT / 'tests/common' / (name + '.h')
                  for name in ('check', 'com', 'dx12', 'gpu', 'ipc', 'util'))
    sources = {str(p.relative_to(ROOT)): sha(p) for p in inputs}
    folder.mkdir()
    staged = folder / 'dmn_init.cpp'
    original = (ROOT / 'src/dmn_init.cpp').read_text()
    if original.count(INSTALL) != 1:
        raise RuntimeError('expected one Metal installation site')
    staged.write_text(original.replace(INSTALL, DISABLED))

    # Use the matching Meson C++ / Objective-C++ flags. Replace the whole
    # dependency and output suffix so Ninja's objects and depfiles stay intact.
    executed = []

    def compile_one(source, template):
        obj = str(folder / (source.name + '.o'))
        flags = template[:template.index('-MD')]
        cmd = [*flags, '-DDMN_FENCE_DIAGNOSTICS', '-I../tests',
               '-o', obj, '-c', str(source)]
        sp.run(cmd, check=True, cwd=normal)
        executed.append(cmd)
        return obj

    def normal_object(name):
        cmd = compiles[name]
        obj = cmd[cmd.index('-o') + 1]
        if link.count(obj) != 1:
            raise RuntimeError(f'expected one link input for {name}')
        return obj

    replaced = {normal_object(name): compile_one(ROOT / 'src' / name, compiles[name])
                for name in INSTRUMENT}
    extras = [compile_one(src, compiles['dmn_fence_d3d.cpp']) for src in PROBES]
    init = normal_object('dmn_init.cpp')
    direct = compile_one(staged, compiles['dmn_init.cpp'])
    for obj, expected in ((normal / init, True), (direct, False)):
        if ('_dmn_share_install_swizzles' in output('nm', '-u', obj)) != expected:
            raise RuntimeError(f'unexpected swizzle dependency in {obj}')

    # Link the host objects into each executable. Neither loads the wrapper
    # dylib, so private counters and drain functions need no public symbols.
    link.remove('-shared')
    i = link.index('-install_name')
    del link[i:i + 2]
    i = link.index(LIB) + 1
    link[i:i] = extras
    binaries = {}
    for name in ('lifecycle', 'lifecycle-direct'):
        exe = folder / name
        replaced[LIB] = str(exe)
        replaced[init] = direct if name == 'lifecycle-direct' else init
        cmd = [replaced.get(arg, arg) for arg in link]
        sp.run(cmd, check=True, cwd=normal)
        executed.append(cmd)
        if output('lipo', '-archs', exe) != cpu or LIB in output('otool', '-L', exe):
            raise RuntimeError(f'wrong architecture or dynamic wrapper in {exe}')
        binaries[name] = sha(exe)

    # The CPU controls include the private implementation directly to
    # exercise failure paths without a GPU or any test hooks in the library.
    control = folder / 'cpu-controls'
    replaced[LIB] = str(control)
    replaced[init] = init
    replaced[normal_object('dmn_fence_d3d.cpp')] = compile_one(CONTROLS, compiles['dmn_fence_d3d.cpp'])
    cmd = [replaced.get(arg, arg) for arg in link if arg != extras[0]]
    sp.run(cmd, check=True, cwd=normal)
    executed.append(cmd)
    with (folder / 'controls.log').open('x') as log:
        sp.run([control], check=True, stdout=log, stderr=sp.STDOUT, timeout=30)
    if any(sha(ROOT / path) != digest for path, digest in sources.items()):
        raise RuntimeError('source changed during compilation')
    info = dict(cpu=cpu, sources=sources, staged_init_sha256=sha(staged), binaries=binaries,
                control_sha256=sha(control), controls_log_sha256=sha(folder / 'controls.log'),
                cwd=str(normal), commands=executed, standard_sha256=sha(normal / LIB))
    (folder / 'build.json').write_text(json.dumps(info, indent=2) + '\n')
    print(folder, flush=True)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('label')
    label = parser.parse_args().label
    if not re.fullmatch(r'[a-zA-Z0-9_-]+', label):
        parser.error('invalid label')
    destination = STAGE / label
    destination.mkdir(parents=True, exist_ok=False)
    for arch in CPUS:
        build(arch, destination / arch)
