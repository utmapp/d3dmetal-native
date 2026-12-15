"""Phase 5B local controls. Run after compiling both normal Meson builds.

Only the staged copy of dmn_init.cpp omits Metal interception. No in-tree
host or Apple binary is edited. Select the staged host per fresh process.
"""
import hashlib
import json
import os
from pathlib import Path
import plistlib
import shlex
import subprocess as sp

ROOT = Path(__file__).resolve().parents[3]
STAGE = ROOT / 'build-phase5-staging/5b/hosts'
LIB = 'libd3dmetal-native.dylib'
CPUS = ('x86_64', 'arm64')
INSTALL = '    dmn_share_install_swizzles();'
DISABLED = '    DMN_INFO("PHASE5B: Metal swizzles disabled");'


def output(*cmd, **kwargs):
    return sp.check_output(cmd, text=True, **kwargs).strip()


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def exports(lib):
    return sorted(line.split()[-1] for line in output('nm', '-gU', lib).splitlines())


def environment(cpu, disabled):
    """Use with a fresh executable linked to @rpath/libd3dmetal-native.dylib."""
    folder = STAGE / cpu
    host = folder if disabled else ROOT / ('build-' + cpu)
    # The installed 3.0 control imports dmn_* shims via this framework name.
    # Resolve it to the same host image, never to a second wrapper.
    alias = folder / ('disabled' if disabled else 'standard')
    return dict(DYLD_LIBRARY_PATH=str(host), DYLD_FRAMEWORK_PATH=str(alias))


def build(cpu):
    """Reuse the Meson compile/link commands and every object except dmn_init."""
    if cpu not in CPUS:
        raise ValueError(cpu)
    normal = ROOT / ('build-' + cpu)
    folder = STAGE / cpu
    folder.mkdir(parents=True, exist_ok=True)
    source = (ROOT / 'src/dmn_init.cpp').read_text()
    if source.count(INSTALL) != 1:
        raise RuntimeError('expected one Metal installation site')
    staged = folder / 'dmn_init.cpp'
    staged.write_text(source.replace(INSTALL, DISABLED))
    obj = LIB + '.p/src_dmn_init.cpp.o'
    ninja = ROOT / 'build-tools/bin/ninja'
    cmds = [shlex.split(line) for line in output(ninja, '-t', 'commands', LIB,
                                                cwd=normal).splitlines()]
    compile_cmd, = [c for c in cmds if c[-2:] == ['-c', '../src/dmn_init.cpp']]
    link_cmd, = [c for c in cmds if obj in c and LIB in c and '-shared' in c]
    # Redirect dependency and object paths as well as the binary itself.
    objects = {obj: str(folder / 'dmn_init.o'), obj + '.d': str(folder / 'dmn_init.o.d'),
               '../src/dmn_init.cpp': str(staged), LIB: str(folder / LIB)}
    commands = [[objects.get(arg, arg) for arg in cmd] for cmd in (compile_cmd, link_cmd)]
    for cmd in commands:
        if not Path(cmd[cmd.index('-o') + 1]).parent == folder:
            raise RuntimeError('unexpected output path')
        sp.run(cmd, cwd=normal, check=True)
    for path, expected in [(normal / obj, True), (folder / 'dmn_init.o', False)]:
        if ('_dmn_share_install_swizzles' in output('nm', '-u', path)) != expected:
            raise RuntimeError(f'unexpected swizzle dependency in {path}')
    if output('lipo', '-archs', folder / LIB) != cpu or exports(normal / LIB) != exports(folder / LIB):
        raise RuntimeError('wrong architecture or changed exports')
    for disabled in (False, True):
        env = environment(cpu, disabled)
        alias = Path(env['DYLD_FRAMEWORK_PATH']) / 'd3dmetal-native.framework/d3dmetal-native'
        target = Path(env['DYLD_LIBRARY_PATH']) / LIB
        alias.parent.mkdir(parents=True, exist_ok=True)
        if not alias.is_symlink():
            alias.symlink_to(target)
        if not alias.samefile(target):
            raise RuntimeError(f'unexpected host alias {alias}')
    info = dict(commands=commands, cwd=str(normal), exports=len(exports(folder / LIB)),
                standard_sha256=sha(normal / LIB), disabled_sha256=sha(folder / LIB),
                source_sha256=sha(ROOT / 'src/dmn_init.cpp'), staged_sha256=sha(staged))
    (folder / 'build.json').write_text(json.dumps(info, indent=2) + '\n')
    return folder


def inventory():
    """Use mounted evaluation images or explicit GPTK_*_PATH framework paths."""
    found = {}
    for key, suffix, var in [('3.0', '3.0', 'GPTK_30_PATH'),
                             ('4.0b2', '4.0 beta 2', 'GPTK_4B2_PATH'),
                             ('4.0b3', '4.0 beta 3', 'GPTK_4B3_PATH'),
                             ('4.0b4', '4.0 beta 4', 'GPTK_4B4_PATH')]:
        mount = Path('/Volumes/Evaluation environment for Windows games ' + suffix)
        fw = mount / 'redist/lib/external/D3DMetal.framework'
        if key == '3.0' and not fw.is_dir():
            fw = Path('/Applications/UTM.app/Contents/Frameworks/D3DMetal.framework')
        if var in os.environ:
            fw = Path(os.environ[var]).expanduser().resolve()
        if not fw.is_dir() and var not in os.environ:
            found[key] = dict(gap='No mounted framework or ' + var, slices=[])
            continue
        binary = fw / 'Versions/A/D3DMetal'
        resources = binary.parent / 'Resources'
        version = plistlib.loads((resources / 'version.plist').read_bytes())
        if version['CFBundleVersion'] != key or (key == '4.0b4' and str(version['BuildVersion']) != '2'):
            raise RuntimeError(f'wrong framework version at {fw}: {version}')
        images = [binary] + [resources / f'lib{name}.dylib' for name in
                             ('metalirconverter', 'dxccontainer', 'dxcompiler', 'dxilconv')]
        slices = {p.name: output('lipo', '-archs', p).split() for p in images}
        imports = [s for s in output('nm', '-gu', binary).splitlines() if s.startswith('_dmn_')]
        found[key] = dict(path=str(fw), version=version, binary_sha256=sha(binary),
                          slices=sorted(set.intersection(*(set(v) for v in slices.values()))),
                          image_slices=slices, shim_imports=imports,
                          resources_sha256={p.name: sha(p) for p in images[1:]})
    return found


if __name__ == '__main__':
    for arch in CPUS:
        print(build(arch))
    print(json.dumps(inventory(), indent=2))
