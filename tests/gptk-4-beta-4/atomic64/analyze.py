#!/usr/bin/env python3
"""Check the complete schedule and reconstruct every dispatch from its original log."""
import argparse
from collections import Counter
import hashlib
import json
import os
from pathlib import Path
import re
import struct
import sys

sys.dont_write_bytecode = True
from run import ROOT, HERE, VERSION, schedule, base, fixtures, hosts

REFERENCE = json.loads((HERE/'reference/inputs.json').read_text())
require = base.require


def check(row, meta):
    path = Path(row['log'])
    require(hosts.sha(path) == row['sha256'], 'log changed')
    text = path.read_text()
    env = row['environment']
    mode, case, flags = row['mode'], row['case'], row['flags']
    direct = mode != 'wrapped'
    version = row['version']
    fw = meta['versions'][version]
    binary = fw['path']+'/Versions/A/D3DMetal'
    host = str(Path(hosts.environment(row['cpu'], mode == 'nohooks')['DYLD_LIBRARY_PATH'])/hosts.LIB)
    require('loading D3DMetal: '+binary in text and 'GFXT_Initialize (host version=5)' in text,
            'wrong host or framework')
    require(('PHASE5B: Metal swizzles disabled' in text) == (mode == 'nohooks') and
            bool(re.search(r'share: swizzled [1-9]\d* device selector', text)) == (mode != 'nohooks'),
            'hook state')
    require(env.get('D3DM_MTL4') == ('0' if 'metal3' in flags else None), 'backend')
    require(env.get('MTL_DEBUG_LAYER') == ('1' if 'validation' in flags else None), 'validation')

    if 'validation' in flags:
        require('Metal API Validation Enabled' in text, 'Metal validation not confirmed')

    def one(pattern):
        values = re.findall(pattern, text)
        require(len(values) == 1, 'missing or duplicate ' + pattern)
        return values[0]

    alloc = one(r'CreateAllocationInterface\(requested=(\d+), supplied=(\d+)\)')
    require(alloc[1] == '2' and (version != VERSION or alloc[0] == '3'), 'allocation drift')
    for name in ['host', 'D3D12CreateDevice', 'CreateComputePipelineState', 'CheckFeatureSupport',
                 'CreateCommittedResource', 'CreateUnorderedAccessView', 'CreateRootSignature',
                 'Dispatch', 'SetComputeRootUnorderedAccessView', 'SetComputeRootDescriptorTable']:
        owner = one('A64: '+name+r' image=(.+)')
        wrapped = name == 'host' or (not direct and name in ('D3D12CreateDevice',
                  'CreateComputePipelineState','CheckFeatureSupport','CreateCommittedResource'))
        require(Path(owner).resolve() == Path(host if wrapped else binary).resolve(), name+' owner')
    device = one(r'EnableWriteBufferImmediate=(-?\d+) UseInternalHeaps=(-?\d+) Support64BitAtomics=(-?\d+) Metal4Supported=(-?\d+)')
    profile = 'cs_5_0' if case == 1 else 'cs_6_0' if case == 2 else 'cs_6_6'
    desc = one(r'A64: A(\d+) profile=(\w+) mode=(\w+) u0=table u1,u2=(\w+) size=(\w+)')
    require(desc == (f'{case:02}', profile, 'direct' if direct else 'wrapper',
                     'table' if 'table' in flags else 'root', '65536' if 'large' in flags else 'minimal'),
            'case mismatch')
    require(('matched maximum control' in text) == ('max' in flags), 'operand control')
    shader = one(r'shader bytes=\d+ sha256=([0-9a-f]{64})')
    if case == 1 and '--shader' in row['args']:
        require(shader == hosts.sha(HERE/'A01.cso'), 'wrong A01 container')
    if case == 2:
        header = (ROOT/'tests/dxil_probe_shaders.h').read_text()
        raw = header.split('g_cs_60[] = {',1)[1].split('};',1)[0]
        cs = bytes(int(x,16) for x in re.findall(r'0x([0-9a-fA-F]{2})',raw))
        require(shader == hashlib.sha256(cs).hexdigest(), 'wrong A02 container')
    if case >= 3:
        name = f'A{case:02}'
        suffix = '-max' if 'max' in flags else '-min' if 'min' in flags else ''
        expected = REFERENCE['inputs'][name+suffix+'.cso']
        require(shader == expected, 'unexpected shader')
    sm = one(r'SHADER_MODEL request=\w+ hr=0x00000000 highest=(0x\w+)')
    opts = [one(r'OPTIONS1 hr=0x00000000 Int64ShaderOps=([01])'),
            *one(r'OPTIONS9 hr=0x00000000 typed=([01]) group=([01])'),
            one(r'OPTIONS11 hr=0x00000000 heap=([01])')]
    extras = None
    if meta['suite'] == 'verify':
        extras = one(r'OPTIONS9 meshStats=(\d+) fullRange=(\d+) derivatives=(\d+) waveMMA=(\d+)')
    seed = [0x100, 0x200, 0x300, 0x400] if case < 11 else [0]*4
    data = struct.pack('<QQ', *seed[:2]) + bytes(112 if case == 2 else 0) + struct.pack('<QQ', *seed[2:])
    input_hash = hashlib.sha256(data).hexdigest()
    n = 3 if 'repeat' in flags else 1
    require(re.findall(r'input bytes=\d+ sha256=(\w+)',text) == [input_hash]*n, 'input mismatch')
    require(re.findall(r'pipeline=(\d+) hr=0x00000000 object=1', text) == list(map(str,range(1,n+1))),
            'PSO not confirmed')
    require(re.findall(r'fence=(\d+) completed=(\d+) removed=0x00000000',text) ==
            [(str(i),str(i)) for i in range(1,n+1)], 'fence or device status')
    words = re.findall(r'word=(\d) seed=(0x\w+) want=(0x\w+) actual=(0x\w+)', text)
    require(len(words) == 4*n, 'incomplete readback')
    reads = []
    want = [w[2] for w in words[:4]]
    # Independent expectations in T[0], T[1], G, B order, including untouched words.
    add = 64 * 0x100000001
    maximum = max(i << 33 for i in range(1,65))
    if case <= 2:
        expected = ([i * 0x100000001 for i in range(1,5)] if case == 1 else
                    [sum(range(32))*0x100000001]*2 + seed[2:])
    elif case <= 10:
        expected = seed.copy()
        expected[2] = 0x9abcdef012345678
        target = {9:0,10:1}.get(case,3)
        expected[target] = (0x100000001 if 'max' in flags else
                            {3:0x1122334455667788,4:add,5:0x440,6:add+0x400,7:add+0x400,
                             8:add,9:add+0x100,10:maximum}[case])
    else:
        expected = ([0x100000001,0x200000002] if case==11 else [add,maximum]) + [add,add]
    require(want == list(map(hex, expected)), 'incorrect expected output')
    for i in range(n):
        block = words[i*4:i*4+4]
        require([int(w[0]) for w in block] == list(range(4)) and
                [int(w[1],16) for w in block] == seed and [w[2] for w in block] == want, 'word mismatch')
        reads.append([w[3] for w in block])
    if 3 <= case <= 10:
        markers = re.findall(r'markers=(0x\w+),(0x\w+)', text)
        require([(int(hi,16)<<32) | int(lo,16) for lo,hi in markers] ==
                [int(w[2],16) for w in reads], 'missing or inconsistent markers')
    if case == 2:
        require(text.count('WaveActiveSum 32/32 words equal 496') == n, 'wave control')
    good = all(w == want for w in reads)
    require(row['exit'] == int(not good) and good == ('A64: PASS' in text), 'exit/readback mismatch')
    if 'repeat' in flags:
        require(row['cache']['fresh'] and any(p.endswith('/pipeline_cache.bin')
                for p in row['cache']['files']), 'missing isolated cache evidence')
        require(Path(one(r'A64: cache=(.+)')).resolve() == Path(row['cache']['path']).resolve(), 'cache location')
    return dict(profile=profile, shader=shader, input=input_hash, seed=list(map(hex,seed)), want=want,
                actual=reads, caps=[sm,*map(int,opts)], other_options9=extras, device=list(map(int,device)), allocation=alloc,
                pipeline_error='XPC_ERROR_CONNECTION_INTERRUPTED' in text,
                ane='appleneuralengine' in text, exit=row['exit'])


def analyze(label):
    folder = ROOT/'build-phase5-staging/5b'/label
    meta = json.loads((folder/'meta.json').read_text())
    final = json.loads((folder/'complete.json').read_text())
    require(meta['dmg_sha256'] == final['dmg_sha256'] == base.SHA, 'disk image drift')
    rows = [json.loads(line) for line in (folder/'runs.jsonl').read_text().splitlines()]
    order = [(r['version'],r['cpu'],r['mode'],r['case'],tuple(r['flags']),r['trial']) for r in rows]
    require(order == list(schedule(meta['suite'],meta['versions'])), 'incomplete or duplicated schedule')
    require(len(set(r['log'] for r in rows)) == len(rows), 'duplicate logs')
    require(Counter(str(r['exit']) for r in rows) == final['exits'], 'exit count mismatch')
    groups = {}
    invalid = {}
    for row in rows:
        try:
            result = check(row, meta)
        except (ValueError, RuntimeError, OSError) as e:
            invalid[row['log']] = dict(error=str(e), exit=row['exit'])
            continue
        key = json.dumps([row['version'],row['case'],row['flags'],result])
        group = groups.setdefault(key, dict(version=row['version'], case=f"A{row['case']:02}",
                         flags=row['flags'], **result, logs=[]))
        group['logs'].append(Path(row['log']).name)
    if meta['suite'] == 'verify' and not invalid:
        # Compare every replay with the corresponding direct process, including
        # unchanged earlier frameworks and the unrelated OPTIONS9 fields.
        by_log = {log:group for group in groups.values() for log in group['logs']}
        for row in rows:
            name = Path(row['log']).name
            run = by_log[name]
            native = by_log[name.replace('-'+row['mode']+'-', '-direct-')]
            for field in ['shader','input','want','actual','exit','other_options9']:
                require(run[field] == native[field], name+' changed '+field)
            expected = native['caps'].copy()
            if row['mode'] == 'wrapped' and row['version'] == VERSION:
                expected[2] = expected[4] = 0
                if meta['host']['chip'] == 'Apple M5' and re.search(r'ProductVersion:\s+27\.3(?:\.0)?\s', meta['host']['os']):
                    expected[3] = 0
            require(run['caps'] == expected, name+' incorrect capability response')
    print(label, len(rows), final['exits'], 'invalid records', len(invalid))
    return dict(folder=str(folder.relative_to(ROOT)), metadata=meta, exits=final['exits'],
                total=len(rows), invalid=invalid, results=list(groups.values()))


if __name__ == '__main__':
    os.chdir(ROOT)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('labels', nargs='+')
    parser.add_argument('--output',type=Path,required=True)
    args = parser.parse_args()
    fixtures.verify(HERE)
    results = {label:analyze(label) for label in args.labels}
    invalid = any(group['invalid'] for group in results.values())
    passed = not invalid and all(set(g['exits']) == {'0'} for g in results.values())
    with args.output.open('x') as out:
        json.dump(dict(status='incomplete' if invalid else 'pass' if passed else 'blocked',
                       caps=['shader model','int64','typed','group','heap'],
                       device=['EnableWriteBufferImmediate','UseInternalHeaps','Support64BitAtomics','Metal4Supported'],
                       allocation=['requested','supplied'], words=['T[0]','T[1]','G','B'],
                       **results), out, indent=2)
        out.write('\n')
    sys.exit(2 if invalid else int(not passed))
