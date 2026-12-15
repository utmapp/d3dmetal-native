"""Run A08 and passing controls through native PSO creation in separate processes."""
import hashlib
import json
import os
from pathlib import Path
import subprocess as sp
import sys

HERE = Path(__file__).resolve().parent


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def run(binary, path):
    source = json.loads((HERE / 'inputs.json').read_text())
    library = Path(source['library'])
    if sha(library) != source['library_sha256']:
        raise RuntimeError('unexpected converter')
    inputs = [HERE.parent / f'A{case:02}.cso' for case in (5, 8, 10)]
    if not all(sha(p) == source['inputs'][p.name] for p in inputs):
        raise RuntimeError('unexpected fixture')
    env = {k:os.environ[k] for k in ('HOME','USER','LOGNAME','TMPDIR','LANG') if k in os.environ}
    env['PATH'] = '/usr/bin:/bin:/usr/sbin:/sbin'
    results = dict(library=str(library), library_sha256=sha(library),
                   source_sha256=sha(HERE/'pipeline.mm'), collector_sha256=sha(Path(__file__)),
                   binary_sha256=sha(binary), inputs={p.name:sha(p) for p in inputs}, runs=[])
    with path.open('x') as output:
        for cpu in ['x86_64', 'arm64']:
            for trial in [1, 2, 3]:
                for p in inputs:
                    cmd = ['arch', '-'+cpu, str(binary), str(p)]
                    proc = sp.run(cmd, text=True, capture_output=True, timeout=15, env=env)
                    print(cpu, trial, p.name, proc.returncode, proc.stdout, proc.stderr, flush=True)
                    results['runs'].append(dict(cpu=cpu, trial=trial, shader=p.name,
                                                exit=proc.returncode, stdout=proc.stdout,
                                                stderr=proc.stderr))
                    if ('converter='+str(library) not in proc.stdout or
                            'library OK compute function CSMain OK' not in proc.stdout or
                            proc.returncode not in (0, 1)):
                        json.dump(results, output, indent=2)
                        return 2
        json.dump(results, output, indent=2)
        output.write('\n')
    return int(any(r['exit'] for r in results['runs']))


if __name__ == '__main__':
    sys.exit(run(Path(sys.argv[1]), Path(sys.argv[2])))
