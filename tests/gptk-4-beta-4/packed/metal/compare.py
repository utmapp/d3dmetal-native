"""Matched 3.0/beta 4 texture traces, optionally forcing a read-only child view.

The final experiment is intentionally unsupported. No production inputs or
test source files are modified. The diagnostic copy is built in a temp folder.
"""
import argparse
import json
import os
from pathlib import Path
import plistlib
import subprocess as sp
import tempfile
import sys
sys.dont_write_bytecode = True
from collect import ROOT, HERE, RUNS, FW, CXX, LIB, INC, sha, CPUS

OLDER = Path('/Applications/UTM.app/Contents/Frameworks/D3DMetal.framework')
SHADERS = HERE.parent / 'dxbc'
ANCHOR = '                id t = fn(self,sel,f,tt,l,s,sw);'
OVERRIDE = '''                if (getenv("TRACE_FORCE_CHILD") && f == MTLPixelFormatABGR4Unorm &&
                    channels(sw) == "RGBA") {
                    fprintf(stderr, "TRACE diagnostic forcing read-only GBAR view for UAV\\n");
                    sw = MTLTextureSwizzleChannelsMake(MTLTextureSwizzleGreen,MTLTextureSwizzleBlue,
                                                       MTLTextureSwizzleAlpha,MTLTextureSwizzleRed);
                }
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('folder')
    parser.add_argument('--force-child', action='store_true')
    args = parser.parse_args()
    if Path(args.folder).name != args.folder:
        parser.error('expected a new folder name')
    target = RUNS / args.folder
    target.mkdir(parents=True)
    sources = [HERE/'trace.mm', HERE/'compare.py', HERE/'collect.py', ROOT/'tests/packed_uav_test.cpp',
               ROOT/'tests/packed_uav_diagnostic.h', FW/'Versions/A/D3DMetal', OLDER/'Versions/A/D3DMetal']
    sources += list(sorted(SHADERS.glob('*.cso')))
    sources += [ROOT/f'build-{cpu}/libd3dmetal-native.dylib' for cpu in CPUS]
    versions = {str(p):plistlib.loads((p/'Versions/A/Resources/version.plist').read_bytes())
                for p in (FW,OLDER)}
    if str(versions[str(FW)]['BuildVersion']) != '2' or versions[str(FW)]['CFBundleVersion'] != '4.0b4' or \
       versions[str(OLDER)]['CFBundleVersion'] != '3.0':
        raise RuntimeError(versions)
    info = dict(version=versions, source_sha256={str(p):sha(p) for p in sources}, commands=[], tests=[])
    env = {k:v for k,v in os.environ.items() if k in ('HOME','PATH','TMPDIR','USER','LOGNAME','LANG')}

    def build(cmd):
        info['commands'].append([str(s) for s in cmd])
        sp.run(cmd,check=True,cwd=ROOT)

    def run(cpu, label, fw, options, **settings):
        settings.update(D3DMETAL_FRAMEWORK_PATH=str(fw), DMN_LOG='info')
        exe = out / cpu
        log = target / f'{cpu}-{label}.log'
        cmd = [str(exe),'--diagnostic','654','--direct','--shaders',str(SHADERS)] + options
        with log.open('x') as f:
            rc = sp.run(cmd, env=dict(env, **settings), cwd=ROOT, stdout=f,
                        stderr=sp.STDOUT, timeout=60).returncode
        print(log.name, rc, flush=True)
        info['tests'].append(dict(command=cmd, environment=settings, log=log.name, sha256=sha(log),
                                  exit=rc, binary_sha256=sha(exe)))
        (target / 'manifest.json').write_text(json.dumps(info, indent=2)+'\n')

    with tempfile.TemporaryDirectory(prefix='phase5c-match-') as folder:
        out = Path(folder)
        (out/'d3dmetal-native.framework').mkdir()
        (out/'d3dmetal-native.framework/d3dmetal-native').symlink_to(ROOT/'build-x86_64/libd3dmetal-native.dylib')
        anchor = '    packed::Kernel original;'
        source = (ROOT/'tests/packed_uav_test.cpp').read_text()
        trace = (HERE/'trace.mm').read_text()
        if source.count(anchor) != 1 or trace.count(ANCHOR) != 1:
            raise RuntimeError('Missing or ambiguous instrumentation point')
        unit = out/'instrumented.cpp'
        unit.write_text(source.replace(anchor,'    extern void packed_trace(); packed_trace();\n'+anchor))
        tracefile = out/'trace.mm'
        tracefile.write_text(trace.replace(ANCHOR,OVERRIDE+ANCHOR) if args.force_child else trace)
        info['staged_sha256'] = {p.name:sha(p) for p in (unit,tracefile)}
        for cpu in CPUS:
            opts = CXX + ['-arch',cpu,'-O2']
            obj = out / f'{cpu}-trace.o'
            build(opts + ['-c',tracefile,'-o',obj])
            host = ROOT / f'build-{cpu}'
            build(opts + INC + ['-Wno-extern-c-compat','-DWIDL_EXPLICIT_AGGREGATE_RETURNS=1',
                  unit,obj,'-L'+str(host),'-ld3dmetal-native','-Wl,-rpath,'+str(host),'-o',
                  out/cpu] + LIB)
            split = ['--load','--store','--srv']
            for mode,flags in [('original',[]),('combined',split)]:
                run(cpu,'beta4-'+mode,FW,flags)
                if cpu == 'x86_64':
                    run(cpu,'3.0-'+mode,OLDER,flags,DYLD_FRAMEWORK_PATH=str(out))
                if args.force_child:
                    run(cpu,'forced-'+mode,FW,flags,TRACE_VIEW='1',TRACE_FORCE_CHILD='1')
            if args.force_child:
                run(cpu,'forced-validation',FW,split,TRACE_VIEW='1',TRACE_FORCE_CHILD='1',MTL_DEBUG_LAYER='1')


if __name__ == '__main__':
    main()
