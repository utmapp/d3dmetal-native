"""Run native and instrumented packed controls in fresh, isolated processes.

Usage from the repository root:
    python3 tests/gptk-4-beta-4/packed/metal/collect.py results
    python3 tests/gptk-4-beta-4/packed/metal/collect.py comparisons --experimental
Choose a fresh folder name under build-phase5-staging/5c/metal/. Experimental probes
deliberately trigger Metal API validation failures and only run by request.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import plistlib
import subprocess as sp
import tempfile

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[3]
RUNS = ROOT / 'build-phase5-staging/5c/metal'
FW = Path('/Volumes/Evaluation environment for Windows games 4.0 beta 4/redist/lib/external/D3DMetal.framework')
CPUS = ('x86_64', 'arm64')
CXX = ['clang++', '-std=c++17', '-Wall', '-Wextra', '-Werror', '-mmacosx-version-min=27.2']
LIB = ['-framework', 'Foundation', '-framework', 'Metal']
INC = ['-I' + str(ROOT / path) for path in ['tests','src','include','include/native/windows',
                                           'include/native/directx','subprojects/directx-native/include']]


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('folder')
    parser.add_argument('--experimental', action='store_true')
    args = parser.parse_args()
    if Path(args.folder).name != args.folder:
        parser.error('expected a new folder name')
    target = RUNS / args.folder
    target.mkdir(parents=True)
    version = plistlib.loads((FW / 'Versions/A/Resources/version.plist').read_bytes())
    if version['CFBundleVersion'] != '4.0b4' or str(version['BuildVersion']) != '2':
        raise RuntimeError(version)
    sources = [HERE/'trace.mm', HERE/'control.mm', HERE/'collect.py',
               ROOT/'tests/packed_uav_test.cpp', ROOT/'tests/packed_sample_test.cpp',
               ROOT/'tests/packed_uav_diagnostic.h', FW/'Versions/A/D3DMetal']
    sources += [ROOT/f'build-{cpu}/libd3dmetal-native.dylib' for cpu in CPUS]
    info = dict(version=version, source_sha256={str(p):sha(p) for p in sources}, commands=[], tests=[])
    env = {k:v for k,v in os.environ.items() if k in ('HOME','PATH','TMPDIR','USER','LOGNAME','LANG')}

    def build(cmd):
        info['commands'].append([str(s) for s in cmd])
        sp.run(cmd, check=True, cwd=ROOT)

    def run(cpu, label, program, options=(), **settings):
        if program != 'control':
            settings.update(D3DMETAL_FRAMEWORK_PATH=str(FW), DMN_LOG='info')
        exe = out / (program if program == 'control' else f'{cpu}-{program}')
        log = target / f'{cpu}-{label}.log'
        cmd = [str(exe)] + list(options)
        if program == 'control':
            cmd = ['arch', '-' + cpu] + cmd
        with log.open('x') as f:
            rc = sp.run(cmd, env=dict(env, **settings), cwd=ROOT, stdout=f,
                        stderr=sp.STDOUT, timeout=60).returncode
        print(log.name, rc, flush=True)
        info['tests'].append(dict(command=cmd, environment=settings, log=log.name, sha256=sha(log),
                                  exit=rc, binary_sha256=sha(exe)))
        (target / 'manifest.json').write_text(json.dumps(info, indent=2)+'\n')

    with tempfile.TemporaryDirectory(prefix='phase5c-metal-') as folder:
        out = Path(folder)
        build(CXX + ['-arch','arm64','-arch','x86_64','-fobjc-arc',HERE/'control.mm',
                     '-o',out/'control'] + LIB)
        for cpu in CPUS:
            opts = CXX + ['-arch',cpu,'-O2']
            trace = out / f'{cpu}-trace.o'
            build(opts + ['-c', HERE/'trace.mm', '-o', trace])
            for program, anchor in [('uav', '    packed::Kernel original;'),
                                    ('sample', '    Com<ID3DBlob> vsb, psb, err;')]:
                source = (ROOT / f'tests/packed_{program}_test.cpp').read_text()
                if source.count(anchor) != 1:
                    raise RuntimeError('Missing or ambiguous instrumentation point')
                unit = out / (program + '.cpp')
                unit.write_text(source.replace(anchor, '    extern void packed_trace(); packed_trace();\n'+anchor))
                host = ROOT / f'build-{cpu}'
                build(opts + INC + ['-Wno-extern-c-compat','-DWIDL_EXPLICIT_AGGREGATE_RETURNS=1',
                      unit,trace,'-L'+str(host),'-ld3dmetal-native','-Wl,-rpath,'+str(host),'-o',
                      out/f'{cpu}-{program}'] + LIB)
            diagnostic = ['--diagnostic','654','--direct']
            combined = diagnostic + ['--load','--store','--srv']
            if not args.experimental:
                run(cpu,'native','control', MTL_DEBUG_LAYER='1')
                run(cpu,'sample','sample')
                run(cpu,'original','uav', diagnostic)
                run(cpu,'combined','uav', combined)
                run(cpu,'combined-validation','uav', combined, MTL_DEBUG_LAYER='1')
                run(cpu,'combined-metal3','uav', combined, D3DM_MTL4='0')
            else:
                run(cpu,'native-forced','control',['--force-compute'])
                run(cpu,'native-b4-validation','control',['--force-b4'],MTL_DEBUG_LAYER='1')
                run(cpu,'native-b5-validation','control',['--force-compute'],MTL_DEBUG_LAYER='1')
                for name, envkey in [('descriptor','TRACE_GBAR'), ('view','TRACE_VIEW')]:
                    run(cpu,name,'uav', combined,**{envkey:'1'})
                    run(cpu,name+'-validation','uav', combined,MTL_DEBUG_LAYER='1',**{envkey:'1'})


if __name__ == '__main__':
    main()
