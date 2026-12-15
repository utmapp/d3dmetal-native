#!/usr/bin/env python3
"""Reproduce the local GPTK 4 beta 4 / allocation-v2 baseline. Python 3.9+."""
import argparse
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
from datetime import datetime
from difflib import unified_diff
import hashlib
import json
import os
from pathlib import Path
import plistlib
import re
import subprocess as sp
import sys
from tempfile import NamedTemporaryFile
import time

from phase5_compare import compare, phase4_exports, verify_manifest
from phase5_decisions import shader_decisions
from phase5_footprint import resident_result

ROOT = Path(__file__).resolve().parents[2]
ARCHES = ('x86_64', 'arm64')
DMG = Path.home() / 'Downloads/Evaluation_environment_for_Windows_games_4.0_beta_4.dmg'
SHA = 'da7488d50db1137964497076703a3e616689d0596f20be74b076276251450eea'
PIN = '7258be1c56cdbf1e55c56b1bc4a866169c8ca0da'
# Meson archives the inherited environment. Do not pass credentials or test overrides.
ENV = {k: os.environ[k] for k in ('HOME','USER','LOGNAME','TMPDIR','LANG','LC_ALL',
       'LANGUAGE','__CF_USER_TEXT_ENCODING') if k in os.environ}
ENV['PATH'] = str(ROOT/'build-tools/bin') + ':/usr/bin:/bin:/usr/sbin:/sbin'
HOOKS = ['d3d11-sharedbuf','d3d12-sharedbuf','heap-import']


def require(ok, message):
    if not ok:
        raise RuntimeError(message)


def get(*args):
    return sp.check_output(args, env=ENV, text=True).strip()


def digest(path):
    h = hashlib.sha256()
    with path.open('rb') as f:
        for block in iter(lambda: f.read(1024*1024), b''):
            h.update(block)
    return h.hexdigest()


def save(path, data):
    path.write_text(json.dumps(data, indent=2, ensure_ascii=False) + '\n')


def logs(cpu):
    return Path('build-'+cpu)/'meson-logs'


def record(cmd, path, env=ENV, timeout=None):
    print('+', *cmd, '->', path, flush=True)
    with path.open('x') as f:
        try:
            code = sp.run(cmd, env=env, stdout=f, stderr=sp.STDOUT, timeout=timeout).returncode
        except sp.TimeoutExpired:
            print('TIMEOUT', file=f)
            code = 124
    print('exit', code, flush=True)
    return code


def test(cpu, base, names=(), env=ENV):
    log = logs(cpu)/base
    return record(['meson','test','-C','build-'+cpu,'--no-rebuild','-j','1','-v',
                   '--logbase',base,*names], log.with_suffix('.console'), env)


def verify(cpu, base, names, markers):
    results = [json.loads(s) for s in (logs(cpu)/(base+'.json')).read_text().splitlines()]
    require(Counter(r['name'].split(':')[-1] for r in results)==Counter(names), base+' incomplete')
    for r in results:
        require(r['result']=='OK' and r['returncode']==0, r['name']+' failed')
        output = r['stdout']+'\n'+r.get('stderr','')
        for marker in markers:
            require(marker in output, f"{r['name']}: missing {marker}")


def source_snapshot():
    """Include clean tracked inputs, local corrections and untracked fixtures."""
    dx = ['git','-C','subprojects/directx-native']
    require(get(*dx,'rev-parse','HEAD')==PIN and not get(*dx,'status','--porcelain'), 'dependency drift')
    paths = get('git','ls-files','-z','--cached','--others','--exclude-standard').split('\0')
    hashes = {p:digest(Path(p)) for p in paths if p and Path(p).is_file()}
    changed = set(get('git','diff','--name-only','-z','HEAD').split('\0'))
    changed.update(get('git','ls-files','-z','-o','--exclude-standard').split('\0'))
    return dict(revision=get('git','rev-parse','HEAD'), directx_native=PIN,
                changes=get('git','status','--short','--branch').splitlines(),
                source_sha256=hashlib.sha256(json.dumps(hashes,sort_keys=True).encode()).hexdigest(),
                changed_file_sha256={p:hashes[p] for p in sorted(changed) if p in hashes})


def metadata():
    return dict(**source_snapshot(),
                os=get('sw_vers'), host=get('arch'), chip=get('sysctl','-n','machdep.cpu.brand_string'),
                ram=int(get('sysctl','-n','hw.memsize')), clang=get('clang','--version').splitlines()[0],
                sdk=get('xcrun','--show-sdk-version'), meson=get('meson','--version'),
                ninja=get('ninja','--version'), python=sys.version.split()[0])


def prepare(cpu, base):
    b = logs(cpu).parent
    require(record(['meson','compile','-C',b,'-j','4'],logs(cpu)/(base+'-build.txt'))==0, 'build failed')
    def intro(kind):
        return json.loads(get('meson','introspect','--'+kind,b))
    opts = {x['name']:x['value'] for x in intro('buildoptions')}
    require(opts['tests']=='enabled' and opts['buildtype']=='debugoptimized' and
            'directx-native' in opts['force_fallback_for'] and not opts['directx-native:tests'],
            'unexpected Meson settings')
    machine = intro('machines')['host']
    require(machine['cpu_family']==('aarch64' if cpu=='arm64' else cpu),'wrong target')
    targets = intro('targets')
    require(Counter(t['type'] for t in targets)=={'executable':63,'static library':1,'shared library':1},
            'expected 65 build targets')
    with (logs(cpu)/(base+'-binaries.txt')).open('x') as log:
        for t in targets:
            path = Path(t['filename'][0])
            arch = get('lipo','-archs',path)
            print(path.relative_to(ROOT),arch,file=log)
            require(arch==cpu, f'wrong slice: {path} {arch}')
    manifest = json.loads(json.dumps(intro('tests')).replace(str(b.resolve()),'<build>'))
    require(len(manifest)==len({t['name'] for t in manifest})==60 and
            len({t['cmd'][0] for t in manifest})==54, 'registration drift')
    footprint = next(t for t in manifest if t['name']=='shared-footprint')
    require(footprint['timeout']==2400 and not footprint['is_parallel'], 'footprint guard drift')
    save(logs(cpu)/(base+'-manifest.json'),manifest)
    save(logs(cpu)/(base+'-options.json'),opts)
    name = base+'-abi'
    require(test(cpu,name,['abi-check'])==0,'ABI failure')
    verify(cpu,name,['abi-check'],[cpu+', 17/17 slot checks passed'])
    return manifest, dict(machine=machine, outputs=len(targets),
        options={k:opts[k] for k in ('buildtype','tests','force_fallback_for','directx-native:tests',
                                     'dev_framework_path','cpp_args','cpp_link_args')})


def exports(cpu, base):
    log = logs(cpu)
    b = log.parent
    other = Path(str(b)+'-no-tests')
    require(record(['meson','compile','-C',other,'-j','4'],log/(base+'-no-tests-build.txt'))==0,
            'tests-disabled build failed')
    opts = {o['name']:o['value'] for o in json.loads(get('meson','introspect','--buildoptions',other))}
    require(opts['tests']=='disabled' and not opts['directx-native:tests'] and
            opts['buildtype']=='debugoptimized' and 'directx-native' in opts['force_fallback_for']
            and not json.loads(get('meson','introspect','--tests',other)), 'unexpected no-tests settings')
    sets = []
    for folder,tag,count in [(b,'',80),(other,'-no-tests',79)]:
        path = folder/'libd3dmetal-native.dylib'
        require(get('lipo','-archs',path)==cpu, 'wrong export slice')
        names = sorted(line.split()[-1] for line in get('nm','-gU',path).splitlines())
        (log/(base+tag+'-exports.txt')).write_text('\n'.join(names)+'\n')
        old = phase4_exports(tag)
        diff = unified_diff(old,names,fromfile='phase4',tofile=base,lineterm='')
        (log/(base+tag+'-exports-diff.txt')).write_text(''.join(line+'\n' for line in diff))
        require(len(names)==count and names==old, f'{cpu} {tag} exports changed')
        sets.append(set(names))
    require(sets[0]^sets[1]=={'_dmn_test_gfxt_host_version'}, 'test helper mismatch')
    return {'enabled':80,'disabled':79,'matches_phase4':True}


def framework(vol):
    mount = next(line for line in get('mount').splitlines() if ' on '+str(vol)+' (' in line)
    require('read-only' in mount,'expected read-only mount')
    fw = vol/'redist/lib/external/D3DMetal.framework'
    res = fw/'Versions/A/Resources'
    version = plistlib.loads((res/'version.plist').read_bytes())
    require([str(version[k]) for k in ('CFBundleVersion','BuildVersion','SourceVersion')]==
            ['4.0b4','2','44005000000000'], 'wrong framework')
    images = [fw/'Versions/A/D3DMetal']+[res/('lib'+x+'.dylib') for x in
               ('metalirconverter','dxccontainer','dxcompiler','dxilconv')]
    slices = {p.name:get('lipo','-archs',p).split() for p in images}
    require(all(set(v)==set(ARCHES) for v in slices.values()),'missing Apple slice')
    return fw, dict(version=version, path=str(fw), slices=slices, read_only=True,
                    sha256={p.name:digest(p) for p in images})


def mounted_image():
    """Recognize only a volume backed by the checked evaluation image."""
    disks = plistlib.loads(sp.check_output(['hdiutil','info','-plist'],env=ENV))
    for image in disks['images']:
        if image.get('image-path') != str(DMG):
            continue
        for entity in image['system-entities']:
            if 'mount-point' in entity:
                volume = Path(entity['mount-point'])
                if (volume/'redist/lib/external/D3DMetal.framework').is_dir():
                    return volume
    return None


def strict(cpu, base, env):
    binary = env['D3DMETAL_FRAMEWORK_PATH']+'/Versions/A/D3DMetal'
    names = ['smoke','smoke-retry']
    name = base+'-strict'
    require(test(cpu,name,names,dict(env,DMN_SMOKE_EXPECT_BINARY=binary))==0,'smoke failure')
    verify(cpu,name,names,['GFXT_Initialize image: '+binary, 'exact match, version 5',
        'repeated initialization preserved the image and host','SMOKE: PASS',
        'EnableWriteBufferImmediate=present, UseInternalHeaps=present',
        'preloaded libdxcompiler.dylib','preloaded libdxilconv.dylib',
        'CreateAllocationInterface(requested=3, supplied=2)'])


def pressure(ram):
    vm = get('vm_stat')
    page = int(re.search(r'page size of (\d+)',vm)[1])
    counts = [int(re.search(k+r':\s+(\d+)',vm)[1]) for k in
              ('Pages active','Pages wired down','Pages occupied by compressor')]
    return round(sum(counts)*page/ram,5)


def resident_handle(cpu, base, env, n):
    case = 'CreateSharedHandle x'+str(n)
    path = logs(cpu)/(base+'-resident-x'+str(n)+'.txt')
    child_env = dict(env,DMN_FP_GROUP='d3d12',DMN_FP_CASE=case,DMN_LOG='error')
    rc = record([logs(cpu).parent/'tests/shared-footprint-test'],path,child_env,2400)
    return case, resident_result(case, path, rc)


def unshared_control(cpu, base, env):
    return record([logs(cpu).parent/'tests/lifecycle-churn-test'],logs(cpu)/(base+'-unshared.txt'),
                  dict(env,DMN_CHURN_MODE='unshared'),600)


def shared_preflight(info, env):
    """Overlap quiet waits only. The C++ lock covers initialization through process exit."""
    for cpu in ARCHES:
        binary = logs(cpu).parent/'tests/shared-footprint-test'
        require(b'DMN_FP_PREFLIGHT_LOCK' in binary.read_bytes(), 'missing footprint lock support')
    info['shared_preflight'] = True
    base = info['base']
    with NamedTemporaryFile(prefix='phase5a-') as lock, ThreadPoolExecutor(max_workers=6) as pool:
        guarded = dict(env, DMN_FP_PREFLIGHT_LOCK=lock.name)
        for cpu in ARCHES:
            info['builds'][cpu]['memory_before'] = pressure(info['ram'])
            save(logs(cpu)/(base+'-run.json'),info)
        suites = {cpu:pool.submit(test,cpu,base,['shared-footprint'],guarded) for cpu in ARCHES}
        children = {cpu:[pool.submit(resident_handle,cpu,base,guarded,n) for n in (1,4)]
                    for cpu in ARCHES}
        for cpu in ARCHES:
            data = info['builds'][cpu]
            data['suite_rc'] = suites[cpu].result()
            data['resident_handles'] = dict(task.result() for task in children[cpu])
            data['memory_after'] = pressure(info['ram'])


def execute(args):
    final = args.stage == 'final'
    base = 'phase5-v2-'+args.stage
    if args.label:
        base += '-'+args.label
    if any(list(logs(c).glob(base+'*')) for c in ARCHES):
        base += '-'+datetime.now().strftime('%Y%m%d-%H%M%S-%f')
    print('Collecting',base,flush=True)
    info = metadata()
    info.update(base=base,stage=args.stage,start=datetime.now().astimezone().isoformat(),
                allocation=2,builds={},tests=args.tests)
    if final:
        info.update(phase5e=True, shader_decisions=shader_decisions())
    for cpu in ARCHES:
        manifest, info['builds'][cpu] = prepare(cpu,base)
        if cpu==ARCHES[0]:
            reference = manifest
        require(manifest==reference,'Meson manifests differ')
        if final:
            verify_manifest(manifest)
            info['builds'][cpu]['exports'] = exports(cpu,base)
    require(set(args.tests)<={x['name'] for x in manifest},'unknown diagnostic test')
    require(digest(DMG)==SHA,'wrong DMG checksum')
    info['dmg_sha256']=SHA
    vol = mounted_image()
    info['reused_mount'] = vol is not None
    if vol is None:
        print('Preflight passed. Mounting verified image.',flush=True)
        attached = plistlib.loads(sp.check_output(
            ['hdiutil','attach','-readonly','-nobrowse','-plist',DMG],env=ENV))
        entities = attached['system-entities']
        device = entities[0]['dev-entry']
    else:
        print('Preflight passed. Verifying existing mount',vol,flush=True)
    failed = False
    try:
        if vol is None:
            vol = next(Path(x['mount-point']) for x in entities if 'mount-point' in x and
                       (Path(x['mount-point'])/'redist/lib/external/D3DMetal.framework').is_dir())
        fw, info['framework'] = framework(vol)
        env = dict(ENV,D3DMETAL_FRAMEWORK_PATH=str(fw))
        for cpu in ARCHES:
            strict(cpu,base,env)
        shared = args.stage=='diagnostic' and args.shared_preflight
        info['resident_handles_requested'] = final or (args.stage=='diagnostic' and args.resident_handles)
        if shared:
            shared_preflight(info,env)
        elif info['resident_handles_requested'] and not final:
            for cpu in ARCHES:
                info['builds'][cpu]['resident_handles'] = dict(
                    resident_handle(cpu,base,env,n) for n in (1,4))
        if args.stage=='diagnostic' and args.churn_control:
            for cpu in ARCHES:
                code = unshared_control(cpu,base,env)
                info['builds'][cpu]['unshared_churn_rc'] = code
                failed |= bool(code)
        for cpu in (() if shared else ARCHES):
            data = info['builds'][cpu]
            # Footprint owns its mandatory preflight on every invocation, including
            # standalone exports and Meson's full suite. Keep the optional grace
            # period only for unrelated diagnostic workloads.
            if args.stage=='diagnostic' and args.wait_quiet and 'shared-footprint' not in args.tests:
                start = time.monotonic()
                samples = data['pressure_samples'] = [pressure(info['ram'])]
                while samples[-1] > .58 and time.monotonic()-start < args.wait_quiet:
                    time.sleep(2)
                    samples.append(pressure(info['ram']))
            data['memory_before'] = pressure(info['ram'])
            print(cpu,'memory before',data['memory_before'],flush=True)
            save(logs(cpu)/(base+'-run.json'),info)
            suite_env = env
            if final or (args.stage=='diagnostic' and args.per_kind):
                suite_env = dict(env,CHURN_PER_KIND='1')
                info['per_kind'] = True
            data['suite_rc'] = test(cpu,base,args.tests,suite_env)
            data['memory_after'] = pressure(info['ram'])
            failed |= bool(data['suite_rc'])
            if final:
                data['resident_handles'] = dict(resident_handle(cpu,base,env,n) for n in (1,4))
                data['unshared_churn_rc'] = unshared_control(cpu,base,env)
                # The passing 32-bit control also reports SM and OPTIONS1/9/11.
                data['atomic_control_rc'] = record([logs(cpu).parent/'tests/d3d12-atomic64-test',
                    '--diagnostic','A05','--shader','tests/gptk-4-beta-4/atomic64/A05.cso'],
                    logs(cpu)/(base+'-a05.txt'),dict(env,DMN_LOG='info'),300)
            save(logs(cpu)/(base+'-run.json'),info)
            if args.stage!='diagnostic':
                path = logs(cpu)/(base+'-defbuf.txt')
                data['defbuf_rc'] = record([logs(cpu).parent/'tests/d3d12-defbuf-test'],path,env,300)
                data['defbuf_pass'] = data['defbuf_rc']==0 and 'DEFBUF: PASS' in path.read_text()
                data['hooks_rc'] = test(cpu,base+'-hooks',HOOKS,dict(env,DMN_ALLOC_TRACE='1'))
                failed |= not data['defbuf_pass'] or bool(data['hooks_rc'])
    finally:
        if info['reused_mount']:
            info['detached'] = False
            info['mount_preserved'] = mounted_image() == vol
        else:
            print('Detaching',device,flush=True)
            info['detached'] = sp.run(['hdiutil','detach',device],env=ENV).returncode==0
        info['dmg_after'] = digest(DMG)
        for cpu in ARCHES:
            save(logs(cpu)/(base+'-run.json'),info)
        require((info['detached'] or info.get('mount_preserved')) and info['dmg_after']==SHA,
                'check mounted image and checksum')
    if final:
        info['sources_unchanged'] = all(info[k] == v for k,v in source_snapshot().items())
    info['end'] = datetime.now().astimezone().isoformat()
    for cpu in ARCHES:
        save(logs(cpu)/(base+'-run.json'),info)
    print('Collected',base,flush=True)
    review = compare(argparse.Namespace(runs=[base],output=None),ARCHES,logs,SHA,PIN)
    return review or int(failed)


def main():
    os.chdir(ROOT)
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest='stage',required=True)
    for mode in ['initial','diagnostic','final']:
        p = sub.add_parser(mode)
        p.add_argument('--label',type=label)
        p.set_defaults(tests=[])
        if mode=='diagnostic':
            p.add_argument('--wait-quiet', type=int, default=0, metavar='SECONDS',
                           help='extra wait for other diagnostics (footprint always waits up to 300s)')
            p.add_argument('--churn-control', action='store_true',
                           help='also capture unshared lifecycle control output')
            p.add_argument('--resident-handles', action='store_true',
                           help='also run the guarded D3D12 export children separately')
            p.add_argument('--shared-preflight', action='store_true',
                           help='overlap the six quiet waits, serializing device work via a file lock')
            p.add_argument('--per-kind', action='store_true',help='enable lifecycle breakdown')
            p.add_argument('tests',nargs='+',help='registered Meson names')
    p = sub.add_parser('compare')
    p.add_argument('runs',nargs='+',type=label,help='collected log bases, in chronological order')
    p.add_argument('--output',type=Path)
    args = parser.parse_args()
    if args.stage=='diagnostic' and args.per_kind and 'lifecycle-churn' not in args.tests:
        parser.error('--per-kind requires lifecycle-churn')
    if args.stage=='diagnostic' and args.shared_preflight and (
            args.tests!=['shared-footprint'] or not args.resident_handles or args.churn_control):
        parser.error('--shared-preflight requires --resident-handles and only shared-footprint')
    return compare(args, ARCHES, logs, SHA, PIN) if args.stage=='compare' else execute(args)


def label(s):
    if not re.fullmatch('[a-zA-Z0-9_-]+',s):
        raise argparse.ArgumentTypeError('use letters, digits, underscore and dash')
    return s


if __name__=='__main__':
    sys.exit(main())
