#!/usr/bin/env python3
"""Check D3D12 captures offline. Exit 1 for any wrong readback."""
from collections import Counter, defaultdict
from itertools import product
import json
import re
import struct
import sys

sys.dont_write_bytecode = True
from run import RUNS, FORMATS, MODES, STAGES, VERSION, base, hosts
from hashlib import sha256

MASKS = {
    'B4G4R4A4': [0x0f00, 0x00f0, 0x000f, 0xf000],
    'B5G6R5': [0xf800, 0x07e0, 0x001f, 0],
    'B5G5R5A1': [0x7c00, 0x03e0, 0x001f, 0x8000],
}
COLORS = [(1,0,0,0), (0,1,0,0), (0,0,1,0), (0,0,0,1), (1,0,0,1), (11/15,4/15,8/15,1)]


def shaders_in(folder):
    shaders = {}
    for stage in STAGES:
        data = (folder / (stage + '.cso')).read_bytes()
        length, count = struct.unpack_from('<II', data, 24)
        base.require(data[:4] == b'DXBC' and length == len(data), 'bad container')
        parts = {data[pos:pos+4]: pos+8 for pos in struct.unpack_from(f'<{count}I', data, 32)}
        program, = struct.unpack_from('<I', data, parts[b'DXIL'])
        flags, = struct.unpack_from('<Q', data, parts[b'SFI0'])
        base.require(program == 0x50060 and flags == (0x800 if stage == 'LoadCS' else 0),
                     'changed shader profile or flags')
        shaders[stage] = sha256(data).hexdigest()
    return shaders


def packed(fmt):
    # Independent reference with channel masks, nearest representable UNORM.
    for color in COLORS:
        word, values = 0, []
        for mask, component in zip(MASKS[fmt], color):
            if mask:
                unit = mask & -mask
                maximum = mask // unit
                encoded = round(component * maximum)
                word |= encoded * unit
                values.append(encoded / maximum)
            else:
                values.append(1.)
        yield f'{word:04x}', values


def near(vec, expected):
    return len(vec) == 4 and all(abs(a - b) <= .001 for a, b in zip(vec, expected))


def parse(folder, row, meta):
    log = folder / row['log']
    check = lambda expr: base.require(expr, 'invalid evidence: ' + row['log'])
    check(hosts.sha(log) == row['sha256'])
    text = log.read_text()
    version, mode, fmt = row['version'], row['mode'], row['fmt']
    binary = meta['versions'][version]['path'] + '/Versions/A/D3DMetal'
    host = row['env']['DYLD_LIBRARY_PATH'] + '/' + hosts.LIB
    check('loading D3DMetal: ' + binary in text and 'host image=' + host in text)
    check('calling GFXT_Initialize (host version=5)' in text)
    check('CreateAllocationInterface(requested=3, supplied=2)' in text if version == VERSION
          else re.search(r'CreateAllocationInterface\(requested=\d+, supplied=2\)', text))
    check(('Metal swizzles disabled' in text) == (mode == 'nohooks'))
    check((' device selector(s) on ' in text) == (mode != 'nohooks'))
    check(('hooks: patched D3D12 device' in text) == (mode == 'wrapped'))
    owners = dict(re.findall(r'^(\w+) image=(.*)$', text, re.M))
    for name in ('D3D12CreateDevice', 'CheckFeatureSupport', 'CreateCommittedResource',
                 'CreateComputePipelineState'):
        check(owners[name] == (host if mode == 'wrapped' else binary))
    for name in ('CreateRootSignature', 'CreateUnorderedAccessView', 'CreateShaderResourceView',
                 'Dispatch', 'SetComputeRootDescriptorTable', 'CopyTextureRegion'):
        check(owners[name] == binary)
    flags, = re.findall(r'^EnableWriteBufferImmediate=.*', text, re.M)
    check('fence=1 completed=1 removed=0x00000000' in text)
    for stage in STAGES:
        check(re.findall(rf'^{stage} bytes=\d+ sha256=(.*)', text, re.M) == [meta['shaders'][stage]])
        check(text.count('pso=' + stage + ' hr=0x00000000') == 1)
    raw, = re.findall('^format=.*', text, re.M)
    caps = dict(kv.split('=') for kv in raw.split())
    check(caps.pop('format') == fmt)
    for field, key, mask in (('sample', 'support1', 0x200), ('uav', 'support1', 0x2000000),
                             ('load', 'support2', 0x40), ('store', 'support2', 0x80)):
        check(int(caps[field]) == bool(int(caps[key], 16) & mask))
    words = list(packed(fmt))
    digest = sha256(struct.pack('<6H', *(int(word,16) for word, _ in words))).hexdigest()
    check('input bytes=12 sha256=' + digest in text)
    lines = re.findall(r'^texel=.*', text, re.M)
    check(len(lines) == len(COLORS))
    reads = []
    for i, (line, (word, want)) in enumerate(zip(lines, words)):
        data = line.split()
        check(len(data) == 9)
        fields = dict(item.split('=') for item in data[:6])
        check(int(fields.pop('texel')) == i and fields['want'] == word)
        ref, sample, load = ([float(x) for x in item.split(',')] for item in data[6:])
        check(near(ref, want))
        reads.append(dict(**fields, expected_rgba=ref, sample=sample, load=load,
                          input_ok=all(fields[k] == word for k in ('seed','sampled','loaded')),
                          sample_ok=near(sample, want), load_ok=near(load, want),
                          store_ok=fields['stored'] == word))
    passed = {op: all(t[op+'_ok'] for t in reads) for op in ('input','sample','load','store')}
    good = all(passed.values())
    check(row['exit'] == (0 if good else 2))
    check(re.findall('^readback=.*', text, re.M) == ['readback=' + ('OK' if good else 'MISMATCH')])
    return dict(caps=caps, input_sha256=digest, channels=reads, passed=passed, flags=flags)


def verify_compilers(folder, meta, results):
    trials = json.loads((folder / 'compilers.json').read_text())
    versions = [v for v in (VERSION, '3.0') if 'x86_64' in meta['versions'][v]['slices']]
    base.require([t['compiler'] for t in trials] == versions, 'missing alternate compiler')
    count = mismatches = 0
    for trial in trials:
        subdir = folder / ('compile-' + trial['compiler'])
        log = trial['compilation']
        base.require(log['exit'] == 0 and hosts.sha(subdir / log['log']) == log['sha256'],
                     'missing compiler evidence')
        shaders = shaders_in(subdir)
        different = shaders != meta['shaders']
        base.require(shaders == trial['shaders'] and different == trial['different'], 'changed bytecode')
        expected = list(product(versions, FORMATS, range(1,4))) if different else []
        actual = [(r['version'], r['fmt'], r['trial']) for r in trial['runs']]
        base.require(Counter(expected) == Counter(actual), 'incomplete alternate compiler comparison')
        for row in trial['runs']:
            check = parse(subdir, row, dict(meta, shaders=shaders))
            match = results['/'.join((row['version'], 'x86_64', 'nohooks', row['fmt']))]
            base.require(row['mode'] == 'nohooks' and row['cpu'] == 'x86_64' and
                         check == row['result'] and all(match[k] == v for k,v in check.items()),
                         'alternate compiler changed readback or metadata')
            count += 1
            mismatches += row['exit'] != 0
    return dict(processes=count, mismatches=mismatches, matches_primary=True)


def analyze(folder):
    meta = json.loads((folder/'meta.json').read_text())
    rows = [json.loads(x) for x in (folder/'runs.jsonl').read_text().splitlines()]
    complete = json.loads((folder/'complete.json').read_text())
    base.require(complete['sha256'] == meta['sha256'] == base.SHA, 'image drift')
    base.require(complete['exits'] == Counter(str(row['exit']) for row in rows), 'exit drift')
    base.require(shaders_in(folder) == meta['shaders'], 'shader drift')
    expected = [(ver, cpu, mode, fmt, trial) for ver, info in meta['versions'].items()
                for cpu, mode, fmt, trial in product(info['slices'], MODES, FORMATS, range(1,4))]
    actual = [tuple(r[k] for k in ('version','cpu','mode','fmt','trial')) for r in rows]
    base.require(Counter(expected) == Counter(actual), 'missing or duplicate cases')
    base.require(len(set(r['log'] for r in rows)) == len(rows), 'duplicate log')
    groups = defaultdict(list)
    results = {}
    for row in rows:
        key = '/'.join(row[k] for k in ('version','cpu','mode','fmt'))
        fields = parse(folder, row, meta)
        base.require(results.setdefault(key, fields) == fields, 'inconsistent trials for ' + key)
        groups[key].append(row['log'])
    for key, result in results.items():
        result['logs'] = groups[key]
        print(key, result['caps'], result['passed'])
    summary = dict(processes=len(rows), exits=complete['exits'], shaders=meta['shaders'], cases=results)
    if (folder/'compilers.json').is_file():
        summary['alternate_compiler'] = verify_compilers(folder, meta, results)
        print('Alternate compiler', summary['alternate_compiler'])
    base.save(folder / 'results.json', summary)
    return int(any(r['exit'] for r in rows))


if __name__ == '__main__':
    if len(sys.argv) != 2 or not re.fullmatch('[A-Za-z0-9_-]+', sys.argv[1]):
        sys.exit('Pass a label from run.py')
    sys.exit(analyze(RUNS / sys.argv[1]))
