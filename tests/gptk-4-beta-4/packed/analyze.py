#!/usr/bin/env python3
"""Recompute the channel checks from raw logs and compare all D3D11 configurations."""
from collections import Counter
import hashlib
import json
from pathlib import Path
import re
import struct
import sys

sys.dont_write_bytecode = True
from run import base, hosts, command, schedule, BETA, STAGE, HERE, ROOT, SHADERS

FORMATS = {'4': ('B4G4R4A4', 115, (0xf00,0xf0,0xf,0xf000)),
           '5': ('B5G5R5A1', 86, (0x7c00,0x3e0,0x1f,0x8000)),
           '6': ('B5G6R5', 85, (0xf800,0x7e0,0x1f,0))}
COLORS = [(1,0,0,0), (0,1,0,0), (0,0,1,0), (0,0,0,1), (1,0,0,1), (11/15,4/15,8/15,1)]
ENTRY = ('D3D11CreateDevice','CheckFormatSupport','CheckFeatureSupport','CreateTexture2D','CreateBuffer')
NATIVE = ('CreateUnorderedAccessView','CreateShaderResourceView','CreateComputeShader','CSSetShader',
          'CSSetShaderResources','CSSetUnorderedAccessViews','Dispatch','CopyResource','Map')


def encode(fmt, color):
    return sum(round(x * (mask // (mask & -mask))) * (mask & -mask)
               for x, mask in zip(color, FORMATS[fmt][2]) if mask)


def decode(fmt, word):
    return [(word & mask)/mask if mask else 1. for mask in FORMATS[fmt][2]]


def close(a, b):
    return len(a) == len(b) and all(abs(x-y) < .001 for x,y in zip(a,b))


def digest(words):
    return hashlib.sha256(struct.pack(f'<{len(words)}H', *words)).hexdigest()


def one(pattern, text):
    found = re.findall(pattern, text, re.M)
    base.require(len(found) == 1, f'expected one {pattern}, got {len(found)}')
    return found[0]


def verify_header(row, text, versions):
    env = row['environment']
    version, mode = row['version'], row['mode']
    binary = versions[version]['path']+'/Versions/A/D3DMetal'
    host = env['DYLD_LIBRARY_PATH']+'/'+hosts.LIB
    base.require(one('loading D3DMetal: (.*)$',text) == binary and
                 'calling GFXT_Initialize (host version=5)' in text, 'wrong image or GFXT')
    req = one(r'CreateAllocationInterface\(requested=(\d+), supplied=2\)',text)
    base.require(version != BETA or req == '3', 'wrong allocation version')
    base.require(('Metal swizzles disabled' in text) == (mode=='nohooks') and
                 (' device selector(s) on ' in text) == (mode!='nohooks') and
                 ('hooks: patched D3D11 device' in text) == (mode=='wrapped'), 'hook state')
    providers = dict(host=host, **{k:binary for k in NATIVE})
    for method in ENTRY + (('CreateUnorderedAccessView1',) if 'device3' in row['flags'] else ()):
        providers[method] = host if mode=='wrapped' else binary
    actual = re.findall(r'^PACKED: (\w+) image=(.*)$',text,re.M)
    base.require(len(actual)==len(providers) and dict(actual)==providers, 'provider mismatch')
    flags = [one('^PACKED: ('+p+'.*)$',text) for p in ['level=','UseInternalHeaps=']]
    base.require(flags[0].startswith('level=b100 flags=0 ') and
                 one('^PACKED: removed=(.*)$',text)=='00000000','device state')
    return dict(flags=flags, allocation=[int(req),2], owners=providers)


def parse_format(fmt, flags, text):
    name, code, _ = FORMATS[fmt]
    base.require(text.startswith(name+'\n'), 'wrong order')
    pairs = [pair.split('/') for pair in one('^PACKED: caps=(.*)$',text).split(',')]
    base.require(len(pairs)==3 and pairs[0]==pairs[1] and pairs[0][0]=='00000000','query mismatch')
    mask = int(pairs[0][1],16)
    support = int(pairs[2][1],16) if pairs[2][0]=='00000000' else None
    caps = dict(check=pairs[0], support1=pairs[1], support2=pairs[2], uav=bool(mask & 0x2000000),
                sample=bool(mask & 0x200), render=bool(mask & 0x4000),
                load=None if support is None else bool(support & 0x40),
                store=None if support is None else bool(support & 0x80))
    words = [encode(fmt, c) for c in COLORS]
    split = 'load' in flags or 'store' in flags
    count = 1 if split else 2
    views = re.findall(r'^PACKED: view device3=(\d) explicit=(\d) hr=(\w+) object=(\d)$',text,re.M)
    api, desc = int('device3' in flags), int('explicit' in flags)
    if api and views == [('1',str(desc),'80004001','0')]:
        base.require(text.count('Device3 unsupported') == 1 and
                     not re.search(r'^PACKED: (?:load|store|sample|resample) \d+ ',text,re.M),
                     'unexpected Device3 failure')
        return caps, {'view':'E_NOTIMPL'}, False
    base.require(views == [(str(api),str(desc),'00000000','1')]*count and
                 text.count(f'PACKED: format={code} dimension=4 mip=0 same=1')==count, 'wrong view')
    if not split:
        w, rgba, a, b, c, d, verdict = one(
            r'^PACKEDUAV: '+name+r' +load 0x(\w+) -> \(([^)]+)\), store -> 0x(\w+) 0x(\w+) '
            r'\(want 0x(\w+) 0x(\w+)\) (OK|MISMATCH)$',text)
        base.require(int(w,16)==words[0] and [int(c,16),int(d,16)]==[words[4],words[2]] and
                     one('^PACKED: input bytes=4 sha256=(.*)$',text)==digest([words[0]]*2) and
                     one('^PACKED: input after=(.*)$',text)==w+','+w, 'original inputs')
        actual = list(map(float,rgba.split()))
        ok = actual==decode(fmt,words[0]) and (a,b)==(c,d)
        base.require(ok == (verdict=='OK'),'incorrect verdict')
        return caps, dict(original=dict(input=w,load=actual,store=[a,b],want=[c,d])), ok
    bind = '88' if 'srv' in flags else '80'
    base.require(one('^PACKED: patterns bytes=12 sha256=(.*)$',text)==digest(words) and
                 one('^PACKED: texture=(.*)$',text)==f'6x1 format={code} usage=0 bind={bind}', 'wrong input')
    result = {}
    passed = True
    if 'store' in flags:
        seeds = [w ^ 0xffff for w in words]
        base.require(one('^PACKED: seed bytes=12 sha256=(.*)$',text)==digest(seeds), 'wrong seed')
        stores = re.findall(r'^PACKED: store (\d+) seed=(\w+) raw=(\w+) want=(\w+) (\w+)$',text,re.M)
        base.require(len(stores)==6,'missing store')
        result['store'] = []
        for i, (index,seed,raw,want,verdict) in enumerate(stores):
            ok = int(raw,16)==words[i]
            base.require(int(index)==i and int(seed,16)==seeds[i] and int(want,16)==words[i] and
                         verdict==('OK' if ok else 'MISMATCH'), 'store evidence')
            result['store'].append(raw)
            passed &= ok
    for op in ('sample','load','resample'):
        requested = {'load':'load' in flags,'sample':'srv' in flags,
                     'resample':'srv' in flags and 'store' in flags}[op]
        rows = re.findall(r'^PACKED: '+op+r' (\d+) raw=(\w+) rgba=(\S+) after=(\w+) (\w+)$',text,re.M)
        base.require(len(rows)==6*requested,'wrong row count for '+op)
        for i,(index,raw,rgba,after,verdict) in enumerate(rows):
            word = int(result['store'][i],16) if op=='resample' else words[i]
            values = list(map(float,rgba.split(',')))
            ok = close(values,decode(fmt,word))
            base.require(int(index)==i and raw==after and int(raw,16)==word and len(values)==4
                         and verdict==('OK' if ok else 'MISMATCH'), 'invalid '+op+' evidence')
            result.setdefault(op,[]).append(values)
            passed &= ok
    return caps, result, passed


def put(group, key, data):
    base.require(group.setdefault(key, data)==data, 'conflicting measurements for '+key)


def analyze(label, dest):
    folder = STAGE / label
    meta = json.loads((folder/'meta.json').read_text())
    versions = meta['versions']
    done = json.loads((folder/'complete.json').read_text())
    base.require(meta['dmg_sha256']==done['dmg_sha256']==base.SHA,'unexpected image')
    # Captures made before the move recorded the old relative DXBC path.
    runner = meta['sources']['run.py']
    legacy = runner == '2ce26d49c08634d7cc4d5342598aa5b6e751e9648ab3bd79ecd7dda91f90514c'
    base.require(legacy or runner==hosts.sha(HERE/'run.py'), 'schedule changed')
    rows = [json.loads(s) for s in (folder/'runs.jsonl').read_text().splitlines()]
    expected = [command(folder,versions,*case) for case in schedule(versions)]
    base.require(len(rows)==len(expected)==len(set(r['log'] for r in rows)) and
                 Counter(str(r['exit']) for r in rows)==done['exits'], 'incomplete schedule')
    for name in SHADERS:
        base.require(meta['fixtures'][name]==hosts.sha(HERE/'dxbc'/(name+'.cso')), 'fixture changed')
    readings, providers, shaders, counts, summaries, probes = {}, {}, {}, {}, {}, []
    for row, want in zip(rows,expected):
        try:
            log = folder / row['log']
            fixture_dir = ROOT / want['args'][-1]
            if legacy and fixture_dir == HERE / 'dxbc':
                want['args'][-1] = 'daniel-plan/packed/dxbc'
            base.require(row==dict(want, exit=row['exit'], sha256=hosts.sha(log)), 'command or log drift')
            text = log.read_text()
            version, cpu, mode, flags = row['version'],row['cpu'],row['mode'],row['flags']
            key = '/'.join((version,cpu,mode))
            header = verify_header(row,text,versions)
            provider = providers.setdefault(key,dict(owners={},caps={},flags={},allocation=header['allocation']))
            for method, path in header['owners'].items():
                put(provider['owners'],method,path)
            put(provider['flags'],'metal3' if 'metal3' in flags else 'default',header['flags'])
            source = key if 'local' in flags else '3.0/x86_64/nohooks' if 'older' in flags else 'fixed'
            names = [s for s in ('load','store') if s in flags] or ['original']
            if 'srv' in flags:
                names.append('sample')
            compiled = re.findall(r'^PACKED: (\w+) bytes=(\d+) sha256=(\w+)$',text,re.M)
            base.require([n for n,_,_ in compiled if n in SHADERS]==names,'wrong shader set')
            for name in names:
                path = fixture_dir / (name+'.cso')
                blob = path.read_bytes()
                value = hosts.sha(path)
                base.require((name,str(len(blob)),value) in compiled,'shader hash')
                offsets = struct.unpack_from('<%dI'%struct.unpack_from('<I',blob,28)[0],blob,32)
                token, = [struct.unpack_from('<I',blob,i+8)[0] for i in offsets if blob[i:i+4]==b'DXIL']
                feature, = [struct.unpack_from('<Q',blob,i+8)[0] for i in offsets if blob[i:i+4]==b'SFI0']
                put(shaders.setdefault(source,{}),name,dict(size=len(blob),sha256=value,
                    dxil_token=hex(token),feature_flags=hex(feature)))
                shaders_used = re.findall('^PACKED: create='+name+' shader=(.*)$',text,re.M)
                base.require(len(shaders_used)==(len(row['order']) if 'fresh' in flags else 1) and
                             all(a!=b for a,b in zip(shaders_used,shaders_used[1:])), 'creation count/reuse')
            parts = text.split('PACKED: begin=')[1:]
            base.require(len(parts)==len(row['order']),'format count')
            ok = True
            stats = summaries.setdefault(key,Counter())
            stats['processes'] += 1
            stats['ane26'] += text.count('com.apple.appleneuralengine Code=26')
            for fmt, section in zip(row['order'],parts):
                name = FORMATS[fmt][0]
                cap, observed, passed = parse_format(fmt,flags,section)
                put(provider['caps'],name,cap)
                if mode=='wrapped':
                    base.require(cap['sample'] and cap['render']==(fmt!='4') and
                                 cap['load']==cap['store']==cap['uav'] and
                                 (cap['uav'] or fmt=='4'), 'inconsistent wrapped capabilities')
                counts_for = counts.setdefault(version,{}).setdefault(name,Counter())
                for op, values in observed.items():
                    # Keep each operation separate. A change of channel order across
                    # providers, slices, compilers or sequences is an investigation gap.
                    put(readings.setdefault(version,{}).setdefault(name,{}),op,values)
                    counts_for[op] += 1
                    if op == 'view':
                        stats['unsupported_views'] += 1
                ok &= passed
            base.require(row['exit']==int(not ok), 'readback and exit disagree')
            stats['ok' if ok else 'nonzero'] += 1
            probes.append({k:row[k] for k in ['log','sha256','exit']})
        except Exception as error:
            raise RuntimeError(row['log']+': '+str(error)) from error
    reference = {}
    for fmt, (name, _, _) in FORMATS.items():
        words = [encode(fmt,c) for c in COLORS]
        reference[name] = dict(words=[f'{x:04x}' for x in words], rgba=[decode(fmt,x) for x in words],
                               input_sha256=digest(words), original_input_sha256=digest([words[0]]*2),
                               seed_sha256=digest([x^65535 for x in words]))
    for k in providers:
        if k.startswith(BETA+'/'):
            base.require(shaders[k] == shaders['fixed'], 'unexpected beta 4 compiler drift')
    results = {}
    index = {name:fmt for fmt,(name,_,_) in FORMATS.items()}
    for version, formats in readings.items():
        for fmt, obs in formats.items():
            ref = reference[fmt]
            original = obs['original']
            b4 = fmt==FORMATS['4'][0]
            load_ok = all(close(v,w) for v,w in zip(obs['load'],ref['rgba']))
            store_ok = obs['store']==ref['words']
            sampled = all(close(v,w) for v,w in zip(obs['sample'],ref['rgba']))
            resampled = all(close(v,decode(index[fmt],int(w,16)))
                            for v,w in zip(obs['resample'],obs['store']))
            status = dict(load=load_ok, store=store_ok, sample=sampled, sample_stored_bytes=resampled,
                          original_load=original['load']==ref['rgba'][0],
                          original_store=original['store']==original['want'])
            if b4:
                status['load_is_abgr4'] = all(close(v, [a,r,g,b]) for v,(r,g,b,a) in zip(obs['load'],ref['rgba']))
                status['store_is_abgr4'] = obs['store']==[w[1:]+w[0] for w in ref['words']]
            results.setdefault(version,{})[fmt] = status
    summary = dict(status='blocked' if any(row['exit'] for row in rows) else 'pass', processes=len(rows),
                   exits=done['exits'], groups=summaries, checks=results, observations=readings,
                   expected=reference, operation_counts=counts, shaders=shaders, providers=providers,
                   versions=versions, builds=meta['builds'], host=meta['host'], image=meta['dmg_sha256'],
                   folder=str(folder.relative_to(ROOT)), records=probes,
                   hashes={p.name:hosts.sha(p) for p in [folder/'meta.json',folder/'runs.jsonl',
                                             folder/'complete.json',Path(__file__)]})
    summary['hashes']['run.py'] = runner
    base.require(not dest.exists(), 'choose an unused output path')
    base.save(dest,summary)
    print(summary['status'],summary['processes'],summary['exits'],dest)
    print(json.dumps(results,indent=2))
    return int(summary['status']!='pass')


if __name__ == '__main__':
    try:
        sys.exit(analyze(sys.argv[1],Path(sys.argv[2])))
    except Exception as error:
        print('Incomplete evidence:',error,file=sys.stderr)
        sys.exit(2)
