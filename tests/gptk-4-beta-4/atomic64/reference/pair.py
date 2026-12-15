#!/usr/bin/env python3
"""Control for the opcode alone, using independent DXC compiles, never a binary edit."""
from pathlib import Path
import json
import os
import platform
import re
import subprocess as sp
import sys

HERE = Path(__file__).resolve().parent
sys.dont_write_bytecode = True
sys.path.insert(0, str(HERE.parent))
from fixtures import Dxc, ARGS, digest, describe, require


def normalize(assembly, opcode):
    pattern = rf'(@dx.op.atomicBinOp.i64\(i32 78, %dx.types.Handle %\d+, i32 ){opcode},'
    text, count = re.subn(pattern, r'\g<1>OP,', assembly)
    require(count == 1, 'expected one atomic i64 with the requested opcode')
    return re.sub(r'^; shader hash: [a-f0-9]+$', '', text, flags=re.M)


def run(folder):
    previous = json.loads((folder / 'results.json').read_text())
    manifest = json.loads((HERE.parent / 'manifest.json').read_text())
    source = (HERE.parent / 'isolated.hlsl').read_bytes()
    require(digest(source) == manifest['source_sha256'], 'HLSL source changed')
    lib = Path(previous['library'])
    dxc_path = lib.parent / 'libdxcompiler.dylib'
    require(previous['framework'] == manifest['framework'] and
            digest(dxc_path.read_bytes()) == manifest['compiler_sha256'] and
            digest(lib.read_bytes()) == previous['library_sha256'] and
            platform.machine() == manifest['architecture'], 'expected verified beta 4 tools')
    output = folder / 'pairs'
    output.mkdir()
    env = {k:v for k,v in os.environ.items() if not k.startswith('DYLD_')}
    data = dict(probe_sha256=digest(Path(__file__).read_bytes()), compiler=str(dxc_path),
                compiler_sha256=manifest['compiler_sha256'], library_sha256=previous['library_sha256'],
                cases={})
    dxc = Dxc(dxc_path)
    try:
        for case in [6, 7, 9]:
            base = f'A{case:02}'
            args = ARGS + ['-D', f'CASE={case}']
            add = dxc.compile(source, args)
            require(digest(add) == previous['inputs'][base + '.cso'], 'non-reproducible add')
            old = {6:b'B.InterlockedAdd64', 7:b'InterlockedAdd(B[0]', 9:b'InterlockedAdd(T[0]'}[case]
            require(source.count(old) == 1, 'unexpected source')
            changed = source.replace(old, old.replace(b'Add', b'Max'))
            maximum = dxc.compile(changed, args)
            asm = [dxc.disassemble(blob) for blob in (add, maximum)]
            require(normalize(asm[0], 0) == normalize(asm[1], 7), 'unmatched DXIL instructions')
            row = dict(arguments=args, max_source_sha256=digest(changed), max_shader=describe(maximum),
                       add_shader=describe(add), add_asm=digest(asm[0].encode()), max_asm=digest(asm[1].encode()),
                       only_differences=['shader hash', 'atomicBinOp.i64 operation 0 vs 7'], runs=[])
            data['cases'][base] = row
            for op, blob, trace in [('add', add, asm[0]), ('max', maximum, asm[1])]:
                fixture = output / f'{base}-{op}.cso'
                fixture.write_bytes(blob)
                fixture.with_suffix('.ll').write_text(trace)
                for cpu, record in previous['results'].items():
                    probe = folder / ('converter-' + cpu)
                    require(digest(probe.read_bytes()) == record['binary_sha256'], 'changed probe')
                    proc = sp.run([probe, fixture, 'root'], capture_output=True, text=True,
                                  timeout=15, env=env)
                    image, signature, line = proc.stdout.splitlines()
                    require(image == 'converter=' + str(lib) and not proc.stderr and
                            json.loads(signature) == previous['signatures']['root'] and
                            proc.returncode in (0, 1), 'invalid converter run')
                    row['runs'].append(dict(cpu=cpu, operation=op, exit=proc.returncode, output=line))
                    print(base, op, cpu, line)
    finally:
        dxc.close()
    (output / 'pairs.json').write_text(json.dumps(data, indent=2) + '\n')
    return int(any(r['exit'] for c in data['cases'].values() for r in c['runs']))


if __name__ == '__main__':
    sys.exit(run(Path(sys.argv[1])))
