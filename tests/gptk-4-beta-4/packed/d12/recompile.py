#!/usr/bin/env python3
"""Change shader compiler alone. Keep the matrix's no-hooks x86_64 execution path."""
import json
import re
import sys

sys.dont_write_bytecode = True
from analyze import parse
from run import HERE, RUNS, FORMATS, STAGES, VERSION, hosts, base, record


def compare(label):
    matrix = RUNS / label
    meta = json.loads((matrix / 'meta.json').read_text())
    cpu = 'x86_64'
    binary = matrix / ('probe-' + cpu)
    versions = hosts.inventory()
    base.require(hosts.sha(binary) == meta['builds'][cpu]['exe_sha256'] and
                 hosts.sha(hosts.STAGE / cpu / hosts.LIB) == meta['builds'][cpu]['disabled_sha256']
                 and hosts.sha(HERE / 'probe.hlsl') == meta['sources']['probe.hlsl']
                 and versions == meta['versions'], 'changed binary, shader source, host, or version')
    trials = []
    for compiler in (VERSION, '3.0'):
        if cpu not in versions[compiler]['slices']:
            continue
        folder = matrix / ('compile-' + compiler)
        folder.mkdir()
        (folder / binary.name).symlink_to('../' + binary.name)
        env = dict(hosts.environment(cpu, True), DMN_LOG='info',
                   D3DMETAL_FRAMEWORK_PATH=versions[compiler]['path'])
        result = record(folder, 'compile', cpu, ['--compile', str(HERE / 'probe.hlsl')], env)
        base.require(result['exit'] == 0, 'compilation failed')
        shaders = {stage:hosts.sha(folder / (stage + '.cso')) for stage in STAGES}
        different = shaders != meta['shaders']
        trial = dict(compiler=compiler, compilation=result, shaders=shaders, different=different, runs=[])
        trials.append(trial)
        print(compiler, 'changed from matrix:', different)
        if different:
            for version in (VERSION, '3.0'):
                if cpu not in versions[version]['slices']:
                    continue
                settings = dict(env, D3DMETAL_FRAMEWORK_PATH=versions[version]['path'])
                for fmt in FORMATS:
                    for rep in range(1, 4):
                        row = record(folder, f'{version}-{fmt}-{rep}', cpu, ['direct', fmt], settings)
                        row.update(cpu=cpu, version=version, fmt=fmt, mode='nohooks', trial=rep)
                        row['result'] = parse(folder, row, dict(meta, shaders=shaders))
                        trial['runs'].append(row)
    base.save(matrix / 'compilers.json', trials)
    return int(any(row['exit'] for trial in trials for row in trial['runs']))


if __name__ == '__main__':
    if len(sys.argv) != 2 or not re.fullmatch('[A-Za-z0-9_-]+', sys.argv[1]):
        sys.exit('Pass a label from run.py')
    sys.exit(compare(sys.argv[1]))
