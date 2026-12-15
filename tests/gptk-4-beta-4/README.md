# GPTK 4 beta 4 tests

Run these commands from the repository root. The scripts use Python 3.9 or later.
Keep new test scripts and their fixtures in this directory or its subdirectories.

## Offline checks

These checks use only the Python standard library and the included fixtures.

```sh
suite=tests/gptk-4-beta-4
python3 -m unittest discover -s "$suite" -p 'test_phase5_*.py'
python3 "$suite/fence/test_run.py"
python3 "$suite/atomic64/fixtures.py"
python3 "$suite/run-phase5-regression.py" --help
```

## Regression runs

Follow the [two-architecture build instructions](../../README.md#building) for
`build-arm64` and `build-x86_64`. For final runs and the validation scripts,
repeat both Meson setup commands with the directory suffix `-no-tests` and
`-Dtests=disabled`. The runner compares exports with the two Phase 4 lists here.

Keep the original build 2 image at
`~/Downloads/Evaluation_environment_for_Windows_games_4.0_beta_4.dmg`.
The regression runner verifies the image and mounts it read-only if needed.
The standalone probes require the image to be mounted read-only before they run.

```sh
source build-tools/bin/activate
suite=tests/gptk-4-beta-4
python "$suite/run-phase5-regression.py" diagnostic --label local packed-uav packed-sample packed-rt
python "$suite/run-phase5-regression.py" compare phase5-v2-diagnostic-local
```

Use the log base printed by the first command if the runner adds a timestamp.
The comparison reads the saved results in each build's `meson-logs/` directory.
Use `initial` or `final` instead of `diagnostic` and omit test names for a full run.

### Phase 5E acceptance

Start with the evaluation image detached so the runner can mount it read-only
and verify cleanup. An existing mount is preserved. The final collection must
record a successful detach. Keep all sources, scripts and fixtures unchanged
through both runs. Run each command separately, even after a failing suite.

```sh
source build-tools/bin/activate
runner=tests/gptk-4-beta-4/run-phase5-regression.py
python "$runner" final --label remediation
python "$runner" final --label remediation-confirm
python "$runner" compare phase5-v2-final-remediation phase5-v2-final-remediation-confirm \
  --output build-arm64/meson-logs/phase5e-comparison.json
```

Use the printed bases and a fresh output file. To show the historical
confirmation, insert `phase5-v2-final-confirm` before the two new bases.
The historical results do not count toward acceptance. Each final run checks
the normalized confirmation manifest, runs all 60 registrations serially on
x86_64 and then ARM64, and includes per-kind lifecycle counters. Separate
processes check both D3D12 export sizes, unshared churn, the A05 32-bit atomic
control and capability queries, DEFAULT buffers and allocation tracing.
The reported export counts must match the Phase 4 symbol lists.

The comparison reports the individual Meson outcomes, coverage and failed
checks for each architecture. A single collection has its own result. Pair
acceptance requires two matching collections, both with complete evidence and
60 successes per architecture. Review `acceptance.inconsistent_outcomes`
and repeat any intermittent failure in isolation three times per architecture.
Use new labels for both passes after a source correction.

## Standalone diagnostics

Run `python "$suite/atomic64/hosts.py"` after compiling both normal builds.
This stages the hosts used by both suites. Choose a fresh label for each capture
and reuse it for its analysis. Run each command separately. A collector can
return a nonzero status for a readback mismatch and still produce a complete
capture for analysis.

### Atomic64

```sh
python "$suite/atomic64/run.py" repro local-minimal
python "$suite/atomic64/analyze.py" local-minimal --output build-phase5-staging/5b/local-minimal.json
python "$suite/atomic64/validate.py" local-validation
```

The [reference inputs](atomic64/reference/inputs.json) pin the converter and shader hashes.

### Packed UAV

```sh
python "$suite/packed/run.py" local-matrix
python "$suite/packed/analyze.py" local-matrix build-phase5-staging/5c/local-matrix.json
python "$suite/packed/validate.py" local-validation
python "$suite/packed/d12/run.py" local-d12
python "$suite/packed/d12/recompile.py" local-d12
python "$suite/packed/d12/analyze.py" local-d12
python "$suite/packed/metal/collect.py" local-metal
```

The D3D11 analyzer returns 1 for a mismatch and 2 for incomplete evidence.
Validation checks the [control output](packed/controls.json) from the original
Phase 5 regression. The Metal collector's optional `--experimental` mode and
[child-view probe](packed/metal/verify-view.sh) deliberately trigger Metal API
validation failures.

Generated reports and captures go under `build-phase5-staging/`. Atomic64 uses
`5b/`, packed D3D11 uses `5c/`, and D3D12 and Metal use `5c/d12/` and `5c/metal/`.

### Shared fences and CoreAnalytics

Use the read-only beta 4 mount and the four configured builds described above.
Run the registered controls first to refresh both normal libraries. Choose an
unused build label and a new capture name for each supplemental run.

```sh
source build-tools/bin/activate
suite=tests/gptk-4-beta-4
python "$suite/run-phase5-regression.py" diagnostic --label local-5d --per-kind --churn-control \
    lifecycle-churn mt-stress fence-release-race d3d12-fence fence-xapi-d11d12 \
    fence-xapi-d12d11 fence-gpuwait fence-events event-api evict-contract
python "$suite/fence/build.py" local
python "$suite/fence/run.py" local
python "$suite/fence/run.py" local --capture gate --cases F07 --gate --iterations 100
python "$suite/fence/run.py" local --capture signal --cases F10 --submit
python "$suite/fence/run.py" local --capture batch --cases F10 --batch
python "$suite/fence/run.py" local --capture series --cases F05 F06 --series --iterations 1000
python "$suite/fence/run.py" local --analyze
```

The build links diagnostic host objects directly into the probes. Only these
objects define `DMN_FENCE_DIAGNOSTICS`. The CPU controls inject failures and a
deadline expiry, so their logs include expected errors. Check the final
`FENCE-CONTROLS: PASS` in each architecture's `controls.log`.

Each F01–F10 workload starts a fresh process for each of 100, 500 and 1,000
iterations per architecture. F08 also starts an importer and verifies an
exchange in both directions on every iteration. The probes sample physical
footprint, open descriptors and cumulative ownership counts after eight warmup
iterations, immediately after churn, and after teardown. Subtract released
from created to obtain live counts. In F05–F08 the producer waits for helper
retirement, submits 64 checked unshared copies to advance deferred Metal
releases, then requires every backing mapping to have closed. These copies are
outside the churn loop. The registered lifecycle limits remain unchanged.

The F07 gate delays completion through the first eight signals of a 17-signal
burst. The test reads the exported slot directly. F10 uses native D3DMetal
methods with Metal interception disabled. Compare serial creation and release
with one completed signal per queue (`--submit`) and groups of up to 96 live
queues (`--batch`). All three preserve CoreAnalytics output.
The optional F05 and F06 series keeps the original device and queue alive
across twelve measured rounds, with a full drain after each round.

Find the logs, hashes and `summary.json` in
`build-phase5-staging/5d/<label>/<capture>/`. The default capture is `matrix`.
Use `--analyze --capture NAME` to replay any collection offline. Only the full
60-run matrix can report `pass`. A successful subset reports `partial`.
