# d3dmetal-native

Direct3D 11 and Direct3D 12 on macOS for **native (non-Wine) applications**,
via Apple's `D3DMetal.framework` from the [Game Porting Toolkit].

D3DMetal implements D3D11/D3D12/DXGI on top of Metal, but it is built to be
hosted by Apple's Wine environment: it expects a `GFXT` host interface for
windowing, events, registry, and memory services. This library implements that
host interface natively — link `libd3dmetal-native.dylib`, and the exported
D3D entry points (`D3D11CreateDevice`, `D3D12CreateDevice`,
`CreateDXGIFactory1`, `D3DCompile`, ...) are available in an ordinary macOS
process.

**Experimental ARM64 support.** Native ARM64 and x86_64 under Rosetta passed
the [rendering checks](#rendering-checks) with GPTK 4.0 beta 4 on macOS 27.3.
Both compiled shaders, presented the D3D11 cube and D3D12 triangle, and
returned matching pixel samples. With GFXT allocation v2, each architecture
passed 58 of 60 registered [tests](#tests) in two full runs. All memory
measurements completed. The same two [readback failures](#known-issues)
occurred in every run. Allocation v2 remains the default.

```
your app ──> libd3dmetal-native.dylib ──> D3DMetal.framework ──> Metal
             (GFXT host: windows, events,
              registry, allocation, swapchains,
              cross-process resource sharing)
```

[Game Porting Toolkit]: https://developer.apple.com/games/game-porting-toolkit/

## Features

- **D3D11 and D3D12 devices** with swapchains on:
  - an `NSView` (the library installs a `CAMetalLayer`), or
  - a caller-owned `CAMetalLayer` (offscreen or custom layer hierarchies).
- **Pseudo-HWNDs**: `dmn_window_get_hwnd()` returns a small stable handle to
  pass anywhere a `HWND` is expected (`CreateSwapChainForHwnd`, ...).
- **Cross-process resource sharing**, entirely through the standard D3D APIs
  (D3DMetal itself stubs these out; the library re-implements them):
  - shared **textures** and **buffers** (`D3D11_RESOURCE_MISC_SHARED*`,
    `D3D12_HEAP_FLAG_SHARED`, committed and placed resources), exported with
    `GetSharedHandle` / `CreateSharedHandle` and opened with
    `OpenSharedResource(1)` / `OpenSharedHandle` — cross-API in both
    directions (D3D11 producer → D3D12 consumer and vice versa);
  - shared **fences** (`CreateFence` + `CreateSharedHandle`,
    `OpenSharedFence` / `OpenSharedHandle`) with GPU-side queue/context
    Wait and Signal, `SetEventOnCompletion`, and multi-fence waits;
  - **keyed mutexes** (`D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX` +
    `IDXGIKeyedMutex` via `QueryInterface`).
- **Win32-style events**: HANDLEs surfaced through D3D APIs (frame-latency
  waitable objects, `SetEventOnCompletion`) are waitable with
  `dmn_event_wait()`. `dmn_event_create()` mints HANDLEs to pass into those
  APIs yourself, and `dmn_event_dup_fd()` vends a `poll(2)`-compatible fd
  mirroring an event's signaled state (for fd-driven event loops).
- **D3D12 reserved (tiled) resources** at `TiledResourcesTier 2`. D3DMetal
  itself has no tiled-resource support, so `CreateReservedResource` textures
  are placed on sparse Metal heaps and `UpdateTileMappings` maps real tiles:
  a virtual-texturing app pays RAM for the tiles it maps, not for the
  textures' virtual size. `GetResourceTiling`, `CopyTiles`, and packed mips
  follow the D3D12 tile model.
- **Registry pre-seeding** (`dmn_registry_set_*`) and per-value environment
  overrides for the settings D3DMetal reads.
- **Executable-path override** (`dmn_set_executable_path`) so D3DMetal's
  per-app profile matcher keys on the program you are hosting rather than
  your own process.

## Requirements

- macOS with Apple Clang, Meson 1.1+ and Ninja. The Intel cross file targets
  macOS 14. The framework and its dependencies can require newer releases.
  GPTK 4.0 beta 4's `libdxccontainer.dylib` declares macOS 27 on both slices.
  Compatibility with earlier systems has not been established for this beta.
- The app, wrapper and framework must share an architecture. On Apple silicon,
  a native build selects ARM64. Use the Intel cross file and Rosetta for
  x86_64-only frameworks or to compare both slices of a universal framework.
- Obtain the complete Apple-licensed `D3DMetal.framework` from the GPTK
  evaluation environment. Keep the bundle and its Resources directory
  together outside the checkout. The framework is needed only at runtime.

## Building

For a native build, run `meson setup build` followed by `meson compile -C build`.
Use `-Dtests=disabled` at setup for a library without test programs or the
internal GFXT identity helper.

To reproduce the two-architecture checks on Apple silicon, use separate
build directories and compile the pinned `directx-native` for each target.

```sh
python3 -m venv build-tools
source build-tools/bin/activate
python -m pip install 'meson>=1.1' ninja
meson subprojects download directx-native
git -C subprojects/directx-native rev-parse HEAD  # compare with the .wrap revision

meson setup build-arm64 --buildtype=debugoptimized \
  --force-fallback-for=directx-native -Dtests=enabled
meson setup build-x86_64 --cross-file build-macos-x86_64.txt \
  --buildtype=debugoptimized --force-fallback-for=directx-native -Dtests=enabled
meson compile -C build-arm64
meson compile -C build-x86_64

for b in build-x86_64 build-arm64; do
  lipo -archs "$b/libd3dmetal-native.dylib"
  meson test -C "$b" --no-rebuild --logbase abi -v abi-check || exit 1
done
```

### Initialization checks

Require all 17 slot checks to pass on each architecture before continuing.
Set `FW` to the absolute path of the same intact, universal bundle for both
builds. The example uses the read-only mounted beta 4 evaluation image.

```sh
FW="/Volumes/Evaluation environment for Windows games 4.0 beta 4/redist/lib/external/D3DMetal.framework"
export D3DMETAL_FRAMEWORK_PATH="$FW"
for b in build-x86_64 build-arm64; do
  DMN_SMOKE_EXPECT_BINARY="$FW/Versions/A/D3DMetal" \
    meson test -C "$b" --no-rebuild --logbase strict -v smoke smoke-retry || exit 1
  env -u DMN_SMOKE_EXPECT_BINARY \
    meson test -C "$b" --no-rebuild --logbase default -v smoke smoke-retry || exit 1
done
```

`DMN_SMOKE_EXPECT_BINARY` is a smoke-test option. It sets an explicit binary
path and checks the image that provides `GFXT_Initialize`. With it unset,
the test exercises default discovery. Both modes verify that D3DMetal kept
the exact version 5 host across repeated initialization. `smoke-retry` first
checks that a missing explicit path fails even with a valid environment
path, then retries in the same process. The initial lookup errors are expected.

### Rendering checks

Keep `D3DMETAL_FRAMEWORK_PATH` set as above. In a logged-in macOS session,
run the windowless probes separately from the two Cocoa demos. Each demo
opens a window and exits after the specified number of presentations.

```sh
unset DMN_PRESENT_FALLBACK DMN_RETINA DMN_VSYNC D3DM_MTL4
for b in build-x86_64 build-arm64; do
  meson test -C "$b" --no-rebuild -j 1 -v device device-combined || exit 1
  DMN_VALIDATE=1 DMN_FRAMES=160 "$b/tests/d3d11-cube" || exit 1
  meson test -C "$b" --no-rebuild -j 1 -v \
    d3d12-aggregate-direct d3d12-aggregate-wrapped || exit 1
  DMN_VALIDATE=1 DMN_FRAMES=60 "$b/tests/d3d12-triangle" || exit 1
  meson test -C "$b" --no-rebuild -v d3d12-heap-address || exit 1
done
```

For beta 4, require every test to run, including `D3DCompile` in `device`.
The cube checks a rotating face at frames 100 and 160. The triangle checks
the center and clear color after 30 completed frames. The two aggregate
probes compare explicit and by-value results in separate processes so the
direct probe sees the framework's original vtables.

**Beta 4 compatibility.** Both slices request GFXT allocation v3 and
swapchain v4. The wrapper provides v2 and v3 respectively. These warnings
appeared on successful runs. With allocation v2, `OpenExistingHeapFromAddress`
returned the exact sizes of isolated 64 KiB and 192 KiB mappings. Other
allocation layouts and newer interface capabilities remain unverified.
The x86_64 runs also logged Apple Neural Engine code 26, reproduced by
creating a MetalFX temporal scaler independently under Rosetta.

## Using it

1. **Link against `libd3dmetal-native.dylib` only.** Do not link or `dlopen`
   D3DMetal yourself; the library locates it, loads it, and installs the GFXT
   host interface. The search order for the framework:
   - `dmn_options::framework_path` passed to `dmn_init()`,
   - `$D3DMETAL_FRAMEWORK_PATH`,
   - next to the dylib (`<dylib dir>/D3DMetal.framework`), then
     `<dylib dir>/../Frameworks/D3DMetal.framework`.
2. **Bring your own D3D headers** (Wine/MinGW widl-generated). The D3D/DXGI
   symbols resolve from this library at link time. TUs that include `d3d12.h`
   must be compiled with `-DWIDL_EXPLICIT_AGGREGATE_RETURNS=1` to match
   D3DMetal's ABI for aggregate-returning methods (`GetDesc`, ...).
3. **Create a window object** for your view or layer and use its pseudo-HWND:

```c
#include <d3dmetal_native.h>

dmn_window_t win = dmn_window_create_for_view(nsview); /* main thread */
dmn_window_set_size(win, pixel_w, pixel_h, scale);
HWND hwnd = (HWND)dmn_window_get_hwnd(win);
/* ... D3D11CreateDevice / CreateDXGIFactory1 /
   IDXGIFactory2::CreateSwapChainForHwnd(dev, hwnd, ...) as on Windows ... */
```

`dmn_init()` is optional — the first D3D entry point performs lazy default
initialization. See `include/d3dmetal_native.h` for the full API, including
the shared-handle lifetime rules.

### Cross-process sharing model

A `HANDLE` returned by the `GetSharedHandle` / `CreateSharedHandle` family is
a pointer to a POD (`dmn_shared_texture_handle`, `dmn_shared_buffer_handle`,
`dmn_shared_fence_handle`). The POD is copy-by-value; the only live resource
in it is an `fd`, which you transport to the peer out-of-band (`SCM_RIGHTS`
over a Unix socket) and write back into the received copy before
`OpenShared*`. Handle lifetime follows the two Windows regimes: legacy
`GetSharedHandle` values live and die with the exporting resource; NT-style
`CreateSharedHandle` values own an fd and must be released with
`dmn_shared_handle_close()`. `tests/shared_texture_test.cpp` and
`tests/fence_xapi_test.cpp` are complete producer/consumer examples.

On GPTK 4.0 beta 4 the framework can expose `IDXGIResource` on a D3D11
texture while declining `IDXGIResource1`. For a texture in the wrapper's
sharing registry, the wrapper supplies the missing interface after
`E_NOINTERFACE`. Native successes are preserved. The fallback retains the
texture and its DXGI view and uses the same shared storage on re-export.
Request an unnamed handle with null security attributes and
`DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE`. Each successful
call returns a separate owned handle, including repeated calls on one
texture. The fallback rejects other access masks, names, custom security
attributes and subresource surface creation.

## Environment variables

| Variable | Effect |
| --- | --- |
| `D3DMETAL_FRAMEWORK_PATH` | Path to `D3DMetal.framework` (or its binary). |
| `DMN_LOG` | Log threshold: `error`, `warn` (default), `info`, `debug`, `trace`, `quiet`. |
| `DMN_REG_<NAME>` | Overrides registry value `<NAME>` (uppercased, non-alphanumerics as `_`) at read time. |
| `DMN_VSYNC` | `0`/`1`: sets `displaySyncEnabled` on the presentation layer. |
| `DMN_RETINA` | Opt into the window's real backing scale (default is 1x, point == pixel). |
| `DMN_PRESENT_FALLBACK` | Present the last vended drawable from the host side if D3DMetal's own present path does not. |
| `DMN_RESIDENCY_SET` | `0` declares every substituted resource's GPU residency with a per-command-buffer `useResources:` batch instead of the `MTLResidencySet` used on macOS 15+ (sparse textures always take the per-command-buffer path). |
| `DMN_SPARSE` | `0` disables sparse backing of D3D12 reserved (tiled) resources; they are then fully backed committed textures. |
| `DMN_SPARSE_HEAP_MB` / `DMN_SPARSE_HEAP_MAX_MB` | Size of each sparse heap chunk (default 1024), and the largest chunk that may be opened for a single reserved resource that needs more than that (default 4096). |
| `DMN_SPARSE_MAX_MB` | A hard cap on the total across sparse chunks; unset, the budget starts at `DMN_SPARSE_BUDGET_FLOOR_MB` (default 6144) and grows with the tile pools the app names, since it cannot map more tiles than it owns. Reserved resources created past the budget are fully backed. |
| `DMN_SPARSE_OVERSUBSCRIBE` | How much virtual texture a sparse chunk may carry, as a multiple of its size (default 8, i.e. a tile density down to 12.5%). A denser app needs a lower value; the dry-chunk warning reports the value it implies. |
| `DMN_SPARSE_STATS` | `<n>`: log the sparse module's sizing summary every `n` `UpdateTileMappings` calls at `warn` level (it is logged at `info` regardless). |

## Known Issues

On an Apple M5 with macOS 27.3 and GPTK 4.0 beta 4 build 2, both readback
failures reproduced on native ARM64 and x86_64 under Rosetta, including
through the framework's direct device entry points.

### D3D12 64-bit atomic add

`d3d12-atomic64` returns four zeros. The bundled Metal Shader Converter
rejects 64-bit atomic add on raw, structured and typed UAVs. Typed unsigned
maximum works in isolation. Group-shared 64-bit add converts but fails
during native Metal pipeline creation.

The wrapper clears the optional typed and descriptor-heap atomic flags for
this framework build, and the group-shared flag on the tested M5 and OS.
Required raw and structured root UAV adds remain broken under the reported
SM 6.8 and `Int64ShaderOps`. The test dispatches the original shader
regardless of the flags.

### B4G4R4A4 typed UAV readbacks

In `packed-uav`, loading `0x0f00` through a B4G4R4A4 typed UAV gives green
and storing opaque red gives `0xf00f` instead of `0xff00`. The same texture
samples correctly through an SRV.

Check format support before use. The D3D11 wrapper excludes B4 typed UAVs
and render targets while retaining both B5 typed UAVs. Forcing a B4 view
can still return corrupt data. The independent D3D12 probe also found
rotated B4 channels when forcing unadvertised access.

### CoreAnalytics warning during shared-fence churn

On the same beta 4 build, rapid shared-fence churn can print
`Context leak detected, CoreAnalytics returned false`. The direct D3DMetal
control reproduced the message on both architectures when it held up to
96 native command queues at once with no shared fences or Metal interception.
Serial queue creation and release produced no messages. Wrapper cleanup is
asynchronous. In the [isolated workloads](tests/gptk-4-beta-4/fence/run.py),
all tracked references and mappings were released and descriptor counts
returned to baseline after verified teardown through 1,000 iterations.

## Tests

The [test guide](tests/gptk-4-beta-4/README.md) covers the [Phase 5 regression runner](tests/gptk-4-beta-4/run-phase5-regression.py),
the [footprint checks](tests/gptk-4-beta-4/test_phase5_footprint.py) and the standalone
[Atomic64](tests/gptk-4-beta-4/atomic64/run.py), [packed UAV](tests/gptk-4-beta-4/packed/run.py)
and [fence lifecycle](tests/gptk-4-beta-4/README.md#shared-fences-and-coreanalytics) diagnostics.

`meson test -C build -j 1 -v` runs the windowless suite, including device bring-up,
D3D12 aggregate returns, address-backed heaps, cross-process sharing of
textures, buffers, fences and keyed mutexes in both API directions,
GPU waits on imported fences, event-driven waits,
shared heaps with placed resources, sparse-backed reserved resources,
lifecycle/fd-leak churn, and a multi-threaded stress test. The windowed demos
(`d3d11-triangle`, `d3d11-cube`, `d3d12-triangle` with or without `--shared`,
and `shared-compute-triangle` without `DMN_HEADLESS`) run separately.

On an Apple M5 with macOS 27.3 and GPTK 4.0 beta 4 build 2, the
[two full regression passes](tests/gptk-4-beta-4/README.md#phase-5e-acceptance)
produced 232 successes and eight failures across both architectures, with
no skipped registrations or timeouts. Each suite passed all 17 COM ABI
checks, all 44 footprint cases including 16 positive residency measurements,
and the sharing, synchronization and sparse-resource checks. Both queues
stayed live after churn with zero descriptor growth. See [Known Issues](#known-issues)
for the two failing tests and the warning observed during shared-fence churn.

The standalone `d3d12-defbuf-test`, D3D12 export children and allocation
traces passed in both runs on both architectures. These checks are separate
from the 60 registrations.

Run `build/tests/packed-uav-test --diagnostic 4 --load --store --srv`
to compare point samples, typed loads and raw stores on one B4 texture.
Use `6` for B5G6R5, `5` for B5G5R5A1, or `46454` to alternate formats.
Using just `--diagnostic 4` runs the original combined shader on
B4 UAV-only textures. With no arguments the registered test still requires
correct readbacks from all three formats.

Run one architecture at a time for `shared-footprint`. The test waits up to
five minutes for three host-memory samples at or below 55%, two seconds
apart. A 60% guard also applies before and after setup and before each
measurement. Pressure, workload changes and report-only runs return 77
(Meson `SKIP`). Check the individual result even when the Meson command
exits successfully.

A pass requires 16 positive GPU residency measurements, 27 reservation-only cases
and the expected shared 3D texture rejection at both payload sizes.
The standard workload holds 16 resources at 64 MiB each, with a second
reservation pass at 128 MiB and fixed-size payloads for fences. Run
`build/tests/shared-footprint-test --self-test` for the CPU-only checks.

The test estimates residency from host-wide VM counters. It uses changes
in page faults or zero-fill counts to distinguish fresh observations from
repeated snapshots. Each child settles its baseline before allocating,
waits for the GPU write, then keeps the resources alive until three fresh
samples confirm a positive plateau. The log records polls and repeats.
An unresolved baseline, zero bytes or a missing plateau fails measurement.
The D3D11 `CreateSharedHandle` x1 and x4 rows check reservation and handle
ownership. The D3D12 rows with the same names also measure residency.

## License

MIT (see [LICENSE](LICENSE)). `D3DMetal.framework` and the dylibs bundled
with it are Apple's, licensed under the Game Porting Toolkit's own terms, and
are not part of this project. `tests/common/com.h` and the D3D11 triangle
demo are adapted from [dxvk] (zlib license).

[dxvk]: https://github.com/doitsujin/dxvk
