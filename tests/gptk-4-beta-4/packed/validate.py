#!/usr/bin/env python3
"""Run the eight registered 5C controls three times per architecture. Any failure exits 1."""
from collections import Counter
import json
import os
from pathlib import Path
import re
import sys

sys.dont_write_bytecode = True
from run import base, ROOT, HERE, hosts
from phase5_results import read_suite

CASES = ('packed-uav', 'packed-sample', 'packed-rt', 'format-caps', 'rgb9e5-uav',
         'd3d11-variants', 'shared-srv-sample', 'import-shims')
# DXGI format number, input word, expected RGBA load, expected two stored words.
EXPECTED = {
    'B5G6R5':   ('85', '0xf800', '1 0 0 1', '0xf800 0x001f'),
    'B5G5R5A1': ('86', '0x7c00', '1 0 0 0', '0xfc00 0x001f'),
    'B4G4R4A4': ('115', '0x0f00', '1 0 0 0', '0xff00 0x000f'),
}
# Stable control evidence from the original full regression. Keep the test's rounding tolerance.
CONTROLS = {
    'packed-sample': (r'^PACKEDSAMPLE: B.+ texel .+$', 3),
    'packed-rt': (r'^PACKEDRT: B.+$', 4),
    'rgb9e5-uav': (r'^RGB9E5UAV: (?:support |texture |buffer ).+$', 5),
    'format-caps': (r'^FORMAT_SUPPORT2: .+$', 1),
    'shared-srv-sample': (r'^SRVSAMPLE: .*BGRA=.+$', 2),
}


def outputs(path):
    return {r['name'].rsplit(':', 1)[-1]: r['stdout'] + '\n' + (r.get('stderr') or '')
            for r in map(json.loads, path.read_text().splitlines())}


def packed(log, caps_log, result, errors):
    caps = re.findall(r'^PACKED: caps=00000000/(\w+),00000000/(\w+),00000000/(\w+)$', log, re.M)
    independent = re.findall(r'^PACKEDCAPS: format=(\d+) direct=(\w+) support=(\w+) support2=(\w+)$',
                             caps_log, re.M)
    lines = re.findall(r'^PACKEDUAV: (B\w+) +load (\w+) -> \(([^)]+)\), store -> (.+?) '
                       r'\(want (.+?)\) (OK|MISMATCH)$', log, re.M)
    shader = re.findall(r'^PACKED: original bytes=\d+ sha256=([0-9a-f]{64})$', log, re.M)
    if shader != [base.digest(HERE / 'dxbc/original.cso')]:
        errors.append('missing or changed combined shader')
    if (log.count('PACKED: removed=00000000') != 1 or
            log.count('CreateAllocationInterface(requested=3, supplied=2)') != 1):
        errors.append('missing device or allocation evidence')
    if len(caps) != 3 or len(independent) != 3 or [row[0] for row in lines] != list(EXPECTED):
        errors.append('missing, duplicate or reordered packed evidence')
        return {}
    data = {}
    for (fmt, word, load, store, want, verdict), masks, reference in zip(lines, caps, independent):
        number, source, rgba, words = EXPECTED[fmt]
        correct = load == rgba and store == words
        if word != source or want != words or (verdict == 'OK') != correct:
            errors.append(fmt + ' incorrect input, expectations or verdict')
        s1, feature, s2 = (int(x, 16) for x in masks)
        typed = dict(uav=bool(s1 & 0x02000000), load=bool(s2 & 0x40), store=bool(s2 & 0x80))
        if (reference != (number, *masks) or s1 != feature or
                typed != result.get('typed_uav', {}).get(fmt) or
                not all(bit == (fmt != 'B4G4R4A4') for bit in typed.values()) or
                not (s1 & 0x200) or bool(s1 & 0x4000) != (fmt != 'B4G4R4A4')):
            errors.append(fmt + ' inconsistent or unexpected D3D11 capabilities')
        data[fmt] = dict(input=word, load=load, expected_load=rgba, store=store, expected_store=words,
                         correct=correct, check_format_support=masks[0], format_support=masks[1],
                         format_support2=masks[2])
    failed = any(not v['correct'] for v in data.values())
    if (result['status'], result['exit_code']) != (('FAIL', 1) if failed else ('OK', 0)):
        errors.append('packed readbacks disagree with process outcome')
    return dict(shader_sha256=shader, formats=data)


def analyze(path, rc, history, fw):
    results, text = read_suite(path), outputs(path)
    base.require(set(results) == set(CASES), 'wrong registration list in ' + str(path))
    errors = []
    for case, (pattern, count) in CONTROLS.items():
        lines = re.findall(pattern, text[case], re.M)
        results[case]['evidence'] = lines
        if len(lines) != count or lines != history[case]:
            errors.append(case + ' control evidence differs from phase5-v2-final-confirm')
    if 'IMPORT-SHIMS: unpatched D3DMetal: ' + str(fw / 'Versions/A/D3DMetal') not in text['import-shims']:
        errors.append('wrong framework in import-shims')
    evidence = packed(text['packed-uav'], text['format-caps'], results['packed-uav'], errors)
    counts = Counter(r['status'] for r in results.values())
    passed = not rc and not errors and all(not r['checks'] for r in results.values())
    print(path, dict(counts), errors, flush=True)
    return dict(log=str(path), sha256=base.digest(path), meson_exit=rc, counts=counts, tests=results,
                packed=evidence, evidence_errors=errors, passed=passed)


def main(label):
    os.chdir(ROOT)
    tag = 'phase5c-' + base.label(label)
    reports = ROOT / 'build-phase5-staging'
    reports.mkdir(exist_ok=True)
    output = reports / ('gptk-4-beta-4-phase-5c-' + label + '.json')
    base.require(not output.exists() and not any(list(base.logs(cpu).glob(tag + '-*')) for cpu in hosts.CPUS),
                 'choose an unused validation label')
    volume = base.mounted_image()
    base.require(volume and base.digest(base.DMG) == base.SHA, 'expected the mounted evaluation image')
    fw, identity = base.framework(volume)
    env = dict(base.ENV, D3DMETAL_FRAMEWORK_PATH=str(fw))
    report = dict(host=base.metadata(), framework=identity, dmg_sha256=base.SHA, builds={},
                  validator_sha256=base.digest(Path(__file__)), allocation=2, repetitions=3)
    reference = None
    for cpu in hosts.CPUS:
        log = base.logs(cpu)
        manifest, build = base.prepare(cpu, tag)
        base.require(reference is None or reference == manifest, 'registration drift')
        reference = manifest
        build.update(registrations=len(manifest), executables=len({t['cmd'][0] for t in manifest}),
                     manifest=str(log / (tag + '-manifest.json')), abi='17/17',
                     exports=base.exports(cpu, tag), strict=['smoke', 'smoke-retry'], runs=[])
        base.strict(cpu, tag, env)
        binaries = [log.parent / hosts.LIB] + [
            log.parent / x['cmd'][0].removeprefix('<build>/') for x in manifest if x['name'] in CASES]
        build['binaries'] = {str(p): base.digest(p) for p in binaries}
        old = HERE / 'controls.json'
        build.update(control_reference=str(old), control_reference_sha256=base.digest(old))
        history = json.loads(old.read_text())
        for trial in range(1, 4):
            name = f'{tag}-{trial}'
            rc = base.test(cpu, name, CASES, env)
            build['runs'].append(analyze(log / (name + '.json'), rc, history, fw))
        base.require(build['binaries'] == {str(p): base.digest(p) for p in binaries}, 'binary drift')
        report['builds'][cpu] = build
    report.update(dmg_after=base.digest(base.DMG), mount_preserved=base.mounted_image() == volume)
    base.require(report['mount_preserved'] and report['dmg_after'] == base.SHA, 'image drift')
    runs = [run for build in report['builds'].values() for run in build['runs']]
    report['counts'] = sum((Counter(run['counts']) for run in runs), Counter())
    report['status'] = 'pass' if all(run['passed'] for run in runs) else 'blocked'
    base.save(output, report)
    print(report['status'], dict(report['counts']), output)
    return int(report['status'] != 'pass')


if __name__ == '__main__':
    sys.exit(main(sys.argv[1] if len(sys.argv) > 1 else 'validation'))
