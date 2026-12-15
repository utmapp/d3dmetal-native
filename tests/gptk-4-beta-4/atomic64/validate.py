#!/usr/bin/env python3
"""Targeted Phase 5B regression. Keep actual Meson failures and standalone exits."""
from pathlib import Path
import json
import os
import re
import sys

sys.dont_write_bytecode = True
from run import base, ROOT, HERE, hosts

CONTROLS = ['dxil-container-bounds','dxil-container-probe','d3d12-dxconv-subroutine',
            'd3d12-native16','d3d12-bary','d3d12-mesh','sparse-uav','format-caps','import-shims']


def readback(text, variant, rc, cpu):
    def one(pattern):
        found = re.findall(pattern,text)
        base.require(len(found)==1, f'{cpu} {variant} missing or duplicated {pattern}')
        return found[0]
    shader = one(r'shader bytes=\d+ sha256=([0-9a-f]{64})')
    ref = json.loads((HERE/'reference/inputs.json').read_text())['inputs']
    base.require(shader == ref['A12.cso' if variant=='A' else 'A11.cso'], 'unexpected combined shader')
    host = one(r'CreateComputePipelineState image=(.+)')
    base.require(Path(host).resolve() == ROOT/('build-'+cpu)/hosts.LIB, 'wrong PSO owner')
    base.require('CreateComputePipelineState(int64 atomics cs_6_6): OK' in text and
                 'fence=1 completed=1 removed=0x00000000' in text, 'missing PSO/fence evidence')
    caps = one(r'host AtomicInt64OnTypedResource=(\d+) OnGroupShared=(\d+)')
    line = one(r'A64: (typed add=.+)')
    values = re.findall(r'0x[0-9a-f]+',line)
    base.require(len(values)==7, 'missing words')
    actual = [values[i] for i in [0,2,4,5]]
    expected = [values[i] for i in [1,3,6,6]]
    want = (['0x4000000040','0x8000000000'] if variant=='A' else
            ['0x100000001','0x200000002']) + ['0x4000000040']*2
    base.require(expected == want and rc == int(actual != want), 'readback/exit mismatch')
    return dict(variant=variant, exit=rc, shader=shader, pso_owner=host, typed_group=caps,
                fence=1, removed=0, expected=expected, actual=actual)


def main(label):
    os.chdir(ROOT)
    base.require(re.fullmatch('[a-zA-Z0-9_-]+',label), 'invalid label')
    tag = 'phase5b-'+label
    base.require(base.digest(base.DMG)==base.SHA, 'disk image mismatch')
    fw, identity = base.framework(base.mounted_image())
    env = dict(base.ENV,D3DMETAL_FRAMEWORK_PATH=str(fw))
    report = dict(host=base.metadata(), framework=identity, builds={})
    reports = ROOT / 'build-phase5-staging'
    reports.mkdir(exist_ok=True)
    output = reports / ('gptk-4-beta-4-phase-5b-'+label+'.json')
    base.require(not output.exists(), 'choose a fresh log label')
    ok = True
    for cpu in hosts.CPUS:
        log = base.logs(cpu)
        manifest, build = base.prepare(cpu,tag)
        build['registrations'] = len(manifest)
        build['exports'] = base.exports(cpu,tag)
        base.strict(cpu,tag,env)
        build['strict'] = ['smoke','smoke-retry']
        name = tag+'-controls'
        suite_rc = base.test(cpu,name,CONTROLS,env)
        controls = [json.loads(s) for s in (log/(name+'.json')).read_text().splitlines()]
        build['controls'] = {r['name'].split(':')[-1]:[r['result'],r['returncode']] for r in controls}
        ok &= suite_rc == 0 and set(build['controls']) == set(CONTROLS) and len(controls)==len(CONTROLS)
        ok &= all(v == ['OK',0] for v in build['controls'].values())
        build['readbacks'] = []
        for trial in range(1,4):
            name = f'{tag}-original-{trial}'
            status = base.test(cpu,name,['d3d12-atomic64'],env)
            path = log/(name+'.json')
            result, = [json.loads(s) for s in path.read_text().splitlines()]
            base.require(result['name'].split(':')[-1]=='d3d12-atomic64','wrong registration')
            row = readback(result['stdout']+'\n'+result.get('stderr',''),'A',result['returncode'],cpu)
            build['readbacks'].append(dict(row, log=str(path), meson=result['result'], meson_exit=status))
            ok &= status==0 and result['result']=='OK' and row['exit']==0
            path = log/f'{tag}-variant-b-{trial}.txt'
            code = base.record([log.parent/'tests/d3d12-atomic64-test','b'],path,dict(env,DMN_LOG='info'),300)
            row = readback(path.read_text(),'B',code,cpu)
            build['readbacks'].append(dict(row,log=str(path)))
            ok &= code==0
        report['builds'][cpu] = build
    report.update(status='pass' if ok else 'blocked',dmg_sha256=base.digest(base.DMG))
    base.require(report['dmg_sha256']==base.SHA,'image changed')
    base.save(output,report)
    print(report['status'],output)
    return int(not ok)


if __name__ == '__main__':
    sys.exit(main(sys.argv[1]))
