# Several tests run a second process (a forked/exec'd peer, or the churn
# control child) and drive the GPU hard from both. Under meson's default
# parallelism that multiplies the number of concurrent D3D devices until they
# miss their timeouts, so those are marked is_parallel: false.

test_native_inc = include_directories(
  '../include',
  '../include/native/windows',
  '../include/native/directx',
)

# d3dmetal_native.h includes the directx-native headers.
directx_native_hdr = directx_native_dep.partial_dependency(includes: true,
                                                          compile_args: true)

cocoa_deps = dependency('appleframeworks',
  modules: ['AppKit', 'QuartzCore', 'Metal', 'MetalKit'])

# Compile-time-determined properties checked as tests (moved out of the
# runtime init path): member-pointer slot decoding, and D3DMetal's
# private-data release-on-destroy contract that registry eviction rides on.
abi_check = executable('abi-check-test', 'abi_check_test.cpp',
  include_directories: [test_native_inc, include_directories('../src')],
  dependencies: [directx_native_hdr])
test('abi-check', abi_check, timeout: 30)

# The COM invariants every registry in the library keys on: identity resolved
# through a DXGI view must match the resource's and cost no references, and a
# shared resource must die when the app drops it. Needs ../src for the library's
# own dmn_com_identity().
com_contract = executable('com-contract-test', 'com_contract_test.cpp',
  include_directories: [test_native_inc, include_directories('../src')],
  link_with: dmn_lib,
  dependencies: [directx_native_hdr])
test('com-contract', com_contract, env: ['DMN_LOG=info'],
     is_parallel: false, timeout: 300)

evict_contract = executable('evict-contract-test', 'evict_contract_test.cpp',
  include_directories: test_native_inc,
  link_with: dmn_lib,
  dependencies: [directx_native_hdr])
test('evict-contract', evict_contract, env: ['DMN_LOG=info'], timeout: 300)

dmn_smoke = executable('dmn-smoke', 'dmn_smoke.c',
  include_directories: include_directories('../include'),
  link_with: dmn_lib,
  dependencies: [directx_native_hdr])
test('smoke', dmn_smoke, env: ['DMN_LOG=info'], timeout: 120)

# D3DMetal keys its per-app profile on the executable path the library
# reports; an embedder hosting another program's workload overrides it.
exe_identity = executable('exe-identity-test', 'exe_identity_test.cpp',
  include_directories: test_native_inc,
  link_with: dmn_lib,
  dependencies: [directx_native_hdr])
test('exe-identity', exe_identity, args: ['bf1.exe'], env: ['DMN_LOG=info'],
     timeout: 60)
test('exe-identity-default', exe_identity, env: ['DMN_LOG=info'], timeout: 60)

dmn_device_test = executable('dmn-device-test',
  ['dmn_device_test.cpp', 'cocoa_window.mm'],
  include_directories: test_native_inc,
  link_with: dmn_lib,
  dependencies: [cocoa_deps, directx_native_hdr])
test('device', dmn_device_test, env: ['DMN_LOG=info'], timeout: 300)

format_caps_test = executable('format-caps-test',
  'format_caps_test.cpp',
  include_directories: [test_native_inc, include_directories('../src')],
  link_with: dmn_lib,
  dependencies: [directx_native_hdr])
test('format-caps', format_caps_test, env: ['DMN_LOG=info'], timeout: 300)

# What container shapes does D3DMetal accept for SM 6.0 DXIL shaders?  The
# guest UMD receives BARE DXIL program parts from the Windows runtime and must
# re-wrap them; this measures how much container that wrapper needs.
dxil_container_probe = executable('dxil-container-probe',
  'dxil_container_probe.cpp',
  include_directories: test_native_inc,
  link_with: dmn_lib,
  dependencies: [directx_native_hdr])
test('dxil-container-probe', dxil_container_probe, env: ['DMN_LOG=info'],
     timeout: 300)

# Windowless: CreateBlendState1 must hand back a usable blend state. Also
# reports what the framework does unaided, so an upstream fix — after which the
# dmn_com_hooks repair is dead code — shows up in the test log.
blend_state1_test = executable('blend-state1-test',
  'blend_state1_test.cpp',
  include_directories: test_native_inc,
  link_with: dmn_lib,
  dependencies: [directx_native_hdr])
test('blend-state1', blend_state1_test, env: ['DMN_LOG=info'], timeout: 300)

d3d11_triangle = executable('d3d11-triangle',
  ['d3d11_triangle.cpp', 'cocoa_window.mm'],
  include_directories: test_native_inc,
  link_with: dmn_lib,
  dependencies: [cocoa_deps, directx_native_hdr])

d3d11_cube = executable('d3d11-cube',
  ['d3d11_cube.cpp', 'cocoa_window.mm'],
  include_directories: test_native_inc,
  link_with: dmn_lib,
  dependencies: [cocoa_deps, directx_native_hdr])

# A placed BUFFER in a plain DEFAULT heap -- the shape Triton gives every guest
# buffer, and the one heap-placed-test does not cover (it uses SHARED heaps,
# which our substitution layer replaces with synthetic ones).
# Min-precision (min16float) DXBC draw + readback: host twin of the guest's
# `sm6draw.exe -minprec`, backing Triton's D3D12 SHADER.MinPrecision claim.
d3d12_minprec_test = executable('d3d12-minprec-test',
  ['d3d12_minprec_test.cpp'],
  include_directories: [test_native_inc, include_directories('../src')],
  link_with: dmn_lib,
  dependencies: [directx_native_hdr])
test('d3d12-minprec', d3d12_minprec_test, env: ['DMN_LOG=info'], timeout: 300)

# A ps_2_x shader through the runtime's in-driver DXBC conversion (internal
# functions for its subroutines) builds and renders: the shim inlines it
# before Metal Shader Converter, which crashes on such a module.
d3d12_dxconv_subroutine_test = executable('d3d12-dxconv-subroutine-test',
  ['d3d12_dxconv_subroutine_test.cpp'],
  include_directories: test_native_inc,
  link_with: dmn_lib,
  dependencies: [directx_native_hdr])
test('d3d12-dxconv-subroutine', d3d12_dxconv_subroutine_test, env: ['DMN_LOG=info'], timeout: 300)

# A guest-built DXIL container whose part offset or size wraps the 32-bit
# bounds check is rejected instead of read out of bounds.
dxil_container_bounds_test = executable('dxil-container-bounds-test',
  ['dxil_container_bounds_test.cpp'],
  include_directories: test_native_inc,
  link_with: dmn_lib,
  dependencies: [directx_native_hdr])
test('dxil-container-bounds', dxil_container_bounds_test, timeout: 60)

# SV_Barycentrics (SM 6.1) draw + readback: host twin of the guest's
# barydraw.exe, backing Triton's OPTIONS3.BarycentricsSupported forward.
d3d12_bary_test = executable('d3d12-bary-test',
  ['d3d12_bary_test.cpp'],
  include_directories: [test_native_inc, include_directories('../src')],
  link_with: dmn_lib,
  dependencies: [directx_native_hdr])
test('d3d12-bary', d3d12_bary_test, env: ['DMN_LOG=info'], timeout: 300)

# Native 16-bit shader ops (SM 6.2 float16_t) compute + readback: host twin
# of the guest's native16.exe, backing Triton's SHADER.Native16BitOps forward.
d3d12_native16_test = executable('d3d12-native16-test',
  ['d3d12_native16_test.cpp'],
  include_directories: [test_native_inc, include_directories('../src')],
  link_with: dmn_lib,
  dependencies: [directx_native_hdr])
test('d3d12-native16', d3d12_native16_test, env: ['DMN_LOG=info'], timeout: 300)

# SM 6.6 64-bit integer atomics (typed R32G32_UINT UAV, group shared, raw):
# host twin of the guest's atomic64.exe, backing SHADER.AtomicInt64On*.
d3d12_atomic64_test = executable('d3d12-atomic64-test',
  ['d3d12_atomic64_test.cpp'],
  include_directories: [test_native_inc, include_directories('../src')],
  link_with: dmn_lib,
  dependencies: [directx_native_hdr])
test('d3d12-atomic64', d3d12_atomic64_test, env: ['DMN_LOG=info'], timeout: 300)

d3d12_defbuf_test = executable('d3d12-defbuf-test',
  ['d3d12_defbuf_test.cpp'],
  include_directories: [test_native_inc, include_directories('../src')],
  link_with: dmn_lib,
  dependencies: [directx_native_hdr])

d3d12_triangle = executable('d3d12-triangle',
  ['d3d12_triangle.cpp', 'cocoa_window.mm'],
  include_directories: test_native_inc,
  link_with: dmn_lib,
  dependencies: [cocoa_deps, directx_native_hdr])

# Windowed end-to-end demo: D3D12 compute fills a shared texture, a D3D11
# triangle samples it, fence-gated. Forks a D3D12 producer; parent is the
# windowed D3D11 consumer. Has a headless readback self-check (VERIFY: PASS).
shared_compute_triangle = executable('shared-compute-triangle',
  ['shared_compute_triangle.cpp', 'cocoa_window.mm'],
  include_directories: test_native_inc,
  link_with: dmn_lib,
  dependencies: [cocoa_deps, directx_native_hdr])
# Headless self-check of the data path (no window/present); run without
# DMN_HEADLESS for the on-screen demo.
test('shared-compute-triangle', shared_compute_triangle,
     is_parallel: false,
     env: ['DMN_LOG=warn', 'DMN_HEADLESS=1', 'DMN_INTERVAL_MS=80', 'DMN_FRAMES=400'],
     timeout: 300)

# Windowless: shared D3D12 buffer via standard APIs; GPU WriteBufferImmediate,
# read back through the handle's fd (the GPU-written-fence building block).
d3d12_sharedbuf = executable('d3d12-sharedbuf-test',
  'd3d12_sharedbuf_test.cpp',
  include_directories: test_native_inc,
  link_with: dmn_lib,
  dependencies: [directx_native_hdr])
test('d3d12-sharedbuf', d3d12_sharedbuf, env: ['DMN_LOG=info'], timeout: 300)

# The shared-texture impostor is duck-typed and must forward the selectors it
# does not implement; MetalTools sends more than D3DMetal does. Runtime-level,
# so it needs no framework and no GPU submission.
shadow_heap_forward = executable('shadow-heap-forward-test',
  'shadow_heap_forward_test.mm',
  include_directories: [test_native_inc, include_directories('../src')],
  link_with: dmn_lib,
  dependencies: [cocoa_deps, directx_native_hdr])
test('shadow-heap-forward', shadow_heap_forward, timeout: 60)

# SHARED (impostor-backed) textures at the resource shapes of the Subnautica 2
# command buffer that GPU-page-faults during world load. Phase G is the
# regression test for same-process import aliasing: it FAILS when a producer
# and its import are two MTLTexture objects, and PASSES when they are one.
d3d12_lumen_shapes = executable('d3d12-lumen-shapes-test',
  'd3d12_lumen_shapes_test.cpp',
  include_directories: test_native_inc,
  link_with: dmn_lib,
  dependencies: [directx_native_hdr])
test('d3d12-lumen-shapes', d3d12_lumen_shapes, env: ['DMN_LOG=warn'],
  timeout: 300)

d3d11_sharedbuf = executable('d3d11-sharedbuf-test',
  'd3d11_sharedbuf_test.cpp',
  include_directories: test_native_inc,
  link_with: dmn_lib,
  dependencies: [directx_native_hdr])
test('d3d11-sharedbuf', d3d11_sharedbuf, env: ['DMN_LOG=info'], timeout: 300)

# Windowless: D3D12 producer fence (queue Signal -> helper-queue Wait +
# WriteBufferImmediate) read back by the raw consumer and an imported ID3D12Fence.
d3d12_mesh = executable('d3d12-mesh-test',
  'd3d12_mesh_test.cpp',
  include_directories: test_native_inc,
  link_with: dmn_lib,
  dependencies: [directx_native_hdr])
test('d3d12-mesh', d3d12_mesh, env: ['DMN_LOG=info'], timeout: 300)

d3d12_fence = executable('d3d12-fence-test',
  'd3d12_fence_test.cpp',
  include_directories: test_native_inc,
  link_with: dmn_lib,
  dependencies: [directx_native_hdr])
test('d3d12-fence', d3d12_fence, env: ['DMN_LOG=info'], timeout: 300)

# Windowless producer (D3D11) + pure consumer, forked in one binary; no Cocoa.
shared_texture_test = executable('shared-texture-test',
  'shared_texture_test.cpp',
  include_directories: test_native_inc,
  link_with: dmn_lib,
  dependencies: [directx_native_hdr])
test('shared-texture', shared_texture_test, env: ['DMN_LOG=info'],
     is_parallel: false, timeout: 300)

# Windowless, no pixels: MISC_SHARED create/open contract — unshareable
# formats fail the create instead of silently unsharing, imports validate the
# wire geometry they are handed, and a rejected import reports its own failure
# rather than falling through to D3DMetal as "not one of our handles".
shared_contract_test = executable('shared-contract-test',
  'shared_contract_test.cpp',
  include_directories: test_native_inc,
  link_with: dmn_lib,
  dependencies: [directx_native_hdr])
test('shared-contract', shared_contract_test, env: ['DMN_LOG=info'], timeout: 300)

# A shared texture's view rights cross the POD both ways: a D3D12 export
# records its resource flags as bind flags, and either API opens it with them.
shared_flags_test = executable('shared-flags-test',
  'shared_flags_test.cpp',
  include_directories: test_native_inc,
  link_with: dmn_lib,
  dependencies: [directx_native_hdr])
test('shared-flags', shared_flags_test, env: ['DMN_LOG=info'], timeout: 300)

# Regression: rendering to an opened shared surface must not discard the
# contents it already had (create-with-no-initial-data marks it undefined, so
# the first attach loads with a clear).
shared_open_preserve = executable('shared-open-preserve-test',
  'shared_open_preserve_test.cpp',
  include_directories: test_native_inc,
  link_with: dmn_lib,
  dependencies: [directx_native_hdr])
test('shared-open-preserve', shared_open_preserve,
     env: ['DMN_LOG=info'], timeout: 300)

# Regression: shader-sampling a MISC_SHARED texture's SRV (glyph-box bug).
shared_srv_sample_test = executable('shared-srv-sample-test',
  'shared_srv_sample_test.cpp',
  include_directories: test_native_inc,
  link_with: dmn_lib,
  dependencies: [directx_native_hdr])
test('shared-srv-sample', shared_srv_sample_test, env: ['DMN_LOG=info'], timeout: 300)
# The same sample with the impostor residency set switched off, so the
# per-command-buffer useResources: path (macOS < 15, sparse textures) keeps a
# bindlessly bound impostor resident too.
test('shared-srv-sample-no-residency-set', shared_srv_sample_test,
     env: ['DMN_LOG=info', 'DMN_RESIDENCY_SET=0'], timeout: 300)

# A rejected call must leave nothing behind: no crash, no fds, no threads.
# Interception starts work before it knows the call will succeed, so this is
# where an un-unwound arm or watcher shows up.
error_paths = executable('error-paths-test',
  'error_paths_test.cpp',
  include_directories: test_native_inc,
  link_with: dmn_lib,
  dependencies: [directx_native_hdr])
test('error-paths', error_paths, env: ['DMN_LOG=warn'],
     is_parallel: false, timeout: 300)

# Cross-API, cross-process shared fence: forked producer/consumer, one direction
# per test entry (D3D11 fence -> D3D12 consumer, and D3D12 fence -> D3D11 consumer).
fence_xapi = executable('fence-xapi-test',
  'fence_xapi_test.cpp',
  include_directories: test_native_inc,
  link_with: dmn_lib,
  dependencies: [directx_native_hdr])
test('fence-xapi-d11d12', fence_xapi, args: ['d11d12'],
     env: ['DMN_LOG=info'], is_parallel: false, timeout: 300)
test('fence-xapi-d12d11', fence_xapi, args: ['d12d11'],
     env: ['DMN_LOG=info'], is_parallel: false, timeout: 300)

# Regression: a fence must outlive its own signal. Signal-then-drop without
# flushing, repeatedly, then confirm the queue still retires work — destroying a
# signalled fence early kills the whole Metal queue on some versions, which shows
# up as an unkillable process rather than a failed assertion.
fence_release_race = executable('fence-release-race-test',
  'fence_release_race_test.cpp',
  include_directories: test_native_inc,
  link_with: dmn_lib,
  dependencies: [directx_native_hdr])
test('fence-release-race', fence_release_race, env: ['DMN_LOG=warn'],
     is_parallel: false, timeout: 600)

# GPU-side wait on an imported fence: a native wait on the real local fence,
# released by the wait watcher only when the producer's GPU writes the value
# into the shared slot.
fence_gpuwait = executable('fence-gpuwait-test',
  'fence_gpuwait_test.cpp',
  include_directories: test_native_inc,
  link_with: dmn_lib,
  dependencies: [directx_native_hdr])
test('fence-gpuwait', fence_gpuwait, env: ['DMN_LOG=info'],
     is_parallel: false, timeout: 300)

# Cross-process keyed mutex over a shared texture: forked producer/consumer
# hand the lock back and forth by key to serialize a shared counter.
keyed_mutex = executable('keyed-mutex-test',
  'keyed_mutex_test.cpp',
  include_directories: test_native_inc,
  link_with: dmn_lib,
  dependencies: [directx_native_hdr])
test('keyed-mutex', keyed_mutex, env: ['DMN_LOG=info'],
     is_parallel: false, timeout: 300)

# Windowless: create -> open -> release-creator -> re-export (both APIs);
# the opened resource's registration must own its own fd (MSDN handle rule).
shared_reexport = executable('shared-reexport-test',
  'shared_reexport_test.cpp',
  include_directories: test_native_inc,
  link_with: dmn_lib,
  dependencies: [directx_native_hdr])
test('shared-reexport', shared_reexport, env: ['DMN_LOG=info'], timeout: 300)

# Windowless: shared texture/buffer/fence create-destroy churn; asserts fd
# count and memory footprint stay flat (destruction-driven eviction).
lifecycle_churn = executable('lifecycle-churn-test',
  'lifecycle_churn_test.cpp',
  include_directories: test_native_inc,
  link_with: dmn_lib,
  dependencies: [directx_native_hdr])
test('lifecycle-churn', lifecycle_churn, env: ['DMN_LOG=warn'],
     is_parallel: false, timeout: 600)

# Multi-threaded stress: concurrent device creation (races the vtable
# patching) and same-device shared create/export/open churn from N threads
# with thread-unique dimensions (detects thread-local arm cross-capture).
mt_stress = executable('mt-stress-test',
  'mt_stress_test.cpp',
  include_directories: test_native_inc,
  link_with: dmn_lib,
  dependencies: [directx_native_hdr])
test('mt-stress', mt_stress, env: ['DMN_LOG=warn'],
     is_parallel: false, timeout: 600)

# Windowless, no init: public event API semantics — manual/auto reset,
# initial state, wake-one auto-reset, and the pollable dup_fd view.
event_api = executable('event-api-test', 'event_api_test.cpp',
  include_directories: test_native_inc,
  link_with: dmn_lib,
  dependencies: [directx_native_hdr])
test('event-api', event_api, env: ['DMN_LOG=info'], timeout: 120)

# Windowless: event-driven fence paths — SetEventOnCompletion + dmn_event_wait
# on producer/imported fences, CPU-signal visibility both directions,
# SetEventOnMultipleFenceCompletion (ALL/ANY) with an imported fence, and a
# dup_fd polled readable on fence completion.
fence_events = executable('fence-events-test',
  'fence_events_test.cpp',
  include_directories: test_native_inc,
  link_with: dmn_lib,
  dependencies: [directx_native_hdr])
test('fence-events', fence_events, env: ['DMN_LOG=info'], timeout: 300)

# Windowless: D3D12 shared heap + placed resource (the heap-class swizzle
# path), plus CreateCommittedResource1 when ID3D12Device4 is exposed.
heap_placed = executable('heap-placed-test',
  'heap_placed_test.cpp',
  include_directories: [test_native_inc, include_directories('../src')],
  link_with: dmn_lib,
  dependencies: [directx_native_hdr])
test('heap-placed', heap_placed, env: ['DMN_LOG=info'], timeout: 300)

# Windowless: the companion-present copy — CopyResource with a SUBSTITUTED
# shared texture as dest and a native optimally-tiled texture as source, both
# in COMMON (implicit promotion), verified through the exported fd.  This is
# the exact GPU work Triton's D3D12 present-time blit records.
present_copy = executable('present-copy-test',
  'present_copy_test.cpp',
  include_directories: test_native_inc,
  link_with: dmn_lib,
  dependencies: [directx_native_hdr])
test('present-copy', present_copy, env: ['DMN_LOG=info'], timeout: 300)

# Every packed 16-bit format advertised as a render target round-trips a
# clear (B4G4R4A4 is not advertised: D3DMetal renders it channel-rotated).
packed_rt_test = executable('packed-rt-test',
  'packed_rt_test.cpp',
  include_directories: test_native_inc,
  link_with: dmn_lib,
  dependencies: [directx_native_hdr])
test('packed-rt', packed_rt_test, env: ['DMN_LOG=info'], timeout: 120)

# Packed 16-bit formats sample correctly after a CPU upload in DXGI packing.
packed_sample_test = executable('packed-sample-test',
  'packed_sample_test.cpp',
  include_directories: test_native_inc,
  link_with: dmn_lib,
  dependencies: [directx_native_hdr])
test('packed-sample', packed_sample_test, env: ['DMN_LOG=info'], timeout: 120)

# Packed 16-bit formats take typed UAV loads and stores in DXGI packing.
packed_uav_test = executable('packed-uav-test',
  'packed_uav_test.cpp',
  include_directories: test_native_inc,
  link_with: dmn_lib,
  dependencies: [directx_native_hdr])
test('packed-uav', packed_uav_test, env: ['DMN_LOG=info'], timeout: 120)

rgb9e5_uav_test = executable('rgb9e5-uav-test',
  'rgb9e5_uav_test.cpp',
  include_directories: test_native_inc,
  link_with: dmn_lib,
  dependencies: [directx_native_hdr])
test('rgb9e5-uav', rgb9e5_uav_test, env: ['DMN_LOG=info'], timeout: 120)

# Windowless: dmn_open_existing_heap_from_fd — a shm window imported as an
# ID3D12Heap whose placed buffers alias the caller's pages in both directions
# (import offset + heap offset compose), the backing survives releasing the
# heap first, fds return to baseline, and the validation paths refuse cleanly.
heap_import = executable('heap-import-test',
  'heap_import_test.cpp',
  include_directories: [test_native_inc, include_directories('../src')],
  link_with: dmn_lib,
  dependencies: [directx_native_hdr])
test('heap-import', heap_import, env: ['DMN_LOG=info'], timeout: 300)

# Windowless: how much memory does each shared path actually cost? Holds N large
# resources down every hooked producer/export/import entry point, with an
# unshared control beside each, and measures both the bytes RESERVED and the
# bytes the machine is actually HOLDING. Catches paths where the substitution is
# additive rather than substitutive (one resource, two allocations) and paths
# where placed resources fail to alias — neither of which any other test can
# see, since they all check the bytes and never how many allocations hold them.
#
# Slow by construction: each case is measured twice in-process for the reserved
# figure, and once more in a FRESH CHILD process for the resident figure,
# because freed pages are not reclaimed until something needs them and only
# process exit returns them unconditionally. Hence the long timeout.
#
# FAILS on resident memory (DMN_FP_MAX_RESIDENT, default 1.6x) and on a
# non-aliasing import; over-reservation that stays virtual is reported, not
# fatal. DMN_FP_REPORT=1 downgrades to report-only, DMN_FP_STRICT=1 also fails
# on warnings.
shared_footprint = executable('shared-footprint-test',
  ['shared_footprint_test.cpp', 'metal_alloc_size.mm'],
  include_directories: [test_native_inc, include_directories('../src')],
  link_with: dmn_lib,
  dependencies: [cocoa_deps, directx_native_hdr])
test('shared-footprint', shared_footprint, env: ['DMN_LOG=error'],
     is_parallel: false, timeout: 2400)

# Windowless: D3D11 variant shared entry points (CreateTexture2D1 producer,
# OpenSharedResource1 consumer).
d3d11_variants = executable('d3d11-variants-test',
  'd3d11_variants_test.cpp',
  include_directories: test_native_inc,
  link_with: dmn_lib,
  dependencies: [directx_native_hdr])
test('d3d11-variants', d3d11_variants, env: ['DMN_LOG=info'], timeout: 300)

# Windowless: shaders which call through HLSL interfaces (DXBC fcall).
d3d11_interface_call = executable('d3d11-interface-call-test',
  'd3d11_interface_call_test.cpp',
  include_directories: test_native_inc,
  link_with: dmn_lib,
  dependencies: [directx_native_hdr])
test('d3d11-interface-call', d3d11_interface_call, env: ['DMN_LOG=error'], timeout: 300)

# The interface-call rewrite: malformed container headers, and what it takes
# out of the shaders of d3d11-interface-call.
dxbc_container_test = executable('dxbc-container-test',
  'dxbc_container_test.cpp',
  include_directories: test_native_inc,
  link_with: dmn_lib,
  dependencies: [directx_native_hdr])
test('dxbc-container', dxbc_container_test, timeout: 60)

# Diagnostic probe (not a test): D3DMetal pool behaviour on release.
pool_probe = executable('pool-probe',
  ['pool_probe.cpp', 'metal_alloc_size.mm'],
  include_directories: [test_native_inc, include_directories('../src')],
  link_with: dmn_lib,
  dependencies: [cocoa_deps, directx_native_hdr])

# Diagnostic probe (not a test): the backend's own tiled-resource support.
tiled_probe = executable('tiled-probe',
  ['tiled_probe.cpp', 'metal_alloc_size.mm'],
  include_directories: [test_native_inc, include_directories('../src')],
  link_with: dmn_lib,
  dependencies: [cocoa_deps, directx_native_hdr])

# Diagnostic probe (not a test): what the machine actually holds for committed
# textures vs how much of them the GPU touches (host-wide page counters), and
# the A/B of a reserved texture under committed vs sparse backing.
resident_probe = executable('resident-probe',
  ['resident_probe.cpp', 'metal_alloc_size.mm'],
  include_directories: [test_native_inc, include_directories('../src')],
  link_with: dmn_lib,
  dependencies: [cocoa_deps, directx_native_hdr])
# Diagnostic probe (not a test): is an unreferenced D3D12 heap / untouched
# texture still made resident by the backend on GPU work? (Yes.)
heapres_probe = executable('heapres-probe',
  ['heapres_probe.cpp', 'metal_alloc_size.mm'],
  include_directories: [test_native_inc, include_directories('../src')],
  link_with: dmn_lib,
  dependencies: [cocoa_deps, directx_native_hdr])

# Sparse-backed reserved resources: tier-2 content semantics through the
# hooks (mapped region holds data, unmapped reads zero, unmap reads zero
# again; BC7 4096^2 chain incl. every packed-tail mip written and read back).
sparse_tiled = executable('sparse-tiled-test',
  ['sparse_tiled_test.cpp', 'metal_alloc_size.mm'],
  include_directories: [test_native_inc, include_directories('../src')],
  link_with: dmn_lib,
  dependencies: [cocoa_deps, directx_native_hdr])
test('sparse-tiled', sparse_tiled, env: ['DMN_LOG=warn'], is_parallel: false, timeout: 120)

# Shader (UAV) writes into a reserved texture, stores and atomics, against a
# committed control: such a texture must not take the sparse backing.
sparse_uav = executable('sparse-uav-test',
  ['sparse_uav_test.cpp'],
  include_directories: [test_native_inc, include_directories('../src')],
  link_with: dmn_lib,
  dependencies: [cocoa_deps, directx_native_hdr])
test('sparse-uav', sparse_uav, env: ['DMN_LOG=warn'], is_parallel: false, timeout: 60)

# How the sparse module sizes itself: when chunks open, where a texture lands,
# what the chunks may total.  Each case re-execs this binary in a fresh process
# (the knobs are read once and the chunks are process-global), so it must not
# run alongside other GPU tests.
sparse_sizing = executable('sparse-sizing-test',
  ['sparse_sizing_test.cpp', 'metal_alloc_size.mm'],
  include_directories: [test_native_inc, include_directories('../src')],
  link_with: dmn_lib,
  dependencies: [cocoa_deps, directx_native_hdr])
test('sparse-sizing', sparse_sizing, env: ['DMN_LOG=warn'], is_parallel: false, timeout: 300)

# Diagnostic probe (not a test): a streaming title's reserved-resource pattern
# -- create many tiled resources, then map a fraction of each much later --
# and whether any sparse chunk runs dry.  Reproduces the shape that stresses
# placement on the host in under a minute, with no VM.
sparse_pool_probe = executable('sparse-pool-probe',
  ['sparse_pool_probe.cpp', 'metal_alloc_size.mm'],
  include_directories: [test_native_inc, include_directories('../src')],
  link_with: dmn_lib,
  dependencies: [cocoa_deps, directx_native_hdr])

# A placed create on an imported (synthetic) heap must never write to the
# heap's memory: pre-filled window + spin-checker for transient zeros while
# creates loop, then a GPU copy-out proving the import still aliases.  Fails
# if the placed->committed translation drops D3D12_HEAP_FLAG_CREATE_NOT_ZEROED.
d3d12_placed_notzeroed = executable('d3d12-placed-notzeroed-test',
  ['d3d12_placed_notzeroed_test.cpp'],
  include_directories: [test_native_inc, include_directories('../src')],
  link_with: dmn_lib,
  dependencies: [directx_native_hdr])
test('d3d12-placed-notzeroed', d3d12_placed_notzeroed, env: ['DMN_LOG=warn'],
  timeout: 300)

import_zerofill = executable('import-zerofill-test',
  ['import_zerofill_test.cpp'],
  include_directories: [test_native_inc, include_directories('../src')],
  link_with: dmn_lib,
  dependencies: [directx_native_hdr])
test('import-zerofill', import_zerofill, env: ['DMN_LOG=warn'], timeout: 300)

# The public-API replacements a patched D3DMetal binds to
# (scripts/patch_d3dmetal_imports.py), compared against the private symbols they
# replace. Run it with D3DMETAL_FRAMEWORK_PATH at a patched framework too: it
# then also proves the patched binary loads and binds to this library.
import_shims = executable('import-shims-test',
  ['import_shims_test.mm', 'import_shims_d3d12.cpp'],
  include_directories: test_native_inc,
  link_with: dmn_lib,
  dependencies: [directx_native_hdr,
                 dependency('appleframeworks', modules: ['Foundation', 'Metal'])])
test('import-shims', import_shims, env: ['DMN_LOG=warn'], timeout: 120)

# GPU-side wait on an imported fence from a D3D11 context: released by the
# wait watcher when the producer's GPU writes the value, not by a Signal
# queued behind the wait on the waiting context.
fence_gpuwait_d3d11 = executable('fence-gpuwait-d3d11-test',
  'fence_gpuwait_d3d11_test.cpp',
  include_directories: test_native_inc,
  link_with: dmn_lib,
  dependencies: [directx_native_hdr])
test('fence-gpuwait-d3d11', fence_gpuwait_d3d11, env: ['DMN_LOG=info'],
     is_parallel: false, timeout: 300)

# A CPU raise of a D3D11 fence (dmn_d3d11_fence_signal) releases work a
# context Wait holds, and nothing else does.
d3d11_fence_cpu_signal = executable('d3d11-fence-cpu-signal-test',
  'd3d11_fence_cpu_signal_test.cpp',
  include_directories: test_native_inc,
  link_with: dmn_lib,
  dependencies: [directx_native_hdr])
test('d3d11-fence-cpu-signal', d3d11_fence_cpu_signal, env: ['DMN_LOG=info'],
     is_parallel: false, timeout: 120)

# Windowless: a buffer placed on an imported heap costs its window and no
# framework memory of its own (D3DMetal's committed-buffer pool), and a GPU
# write through its virtual address lands in the window; heaps released
# before their placements.
heap_import_pool = executable('heap-import-pool-test',
  ['heap_import_pool_test.cpp', 'metal_alloc_size.mm'],
  include_directories: [test_native_inc, include_directories('../src')],
  link_with: dmn_lib,
  dependencies: [cocoa_deps, directx_native_hdr])
test('heap-import-pool', heap_import_pool, env: ['DMN_LOG=warn'],
     is_parallel: false, timeout: 300)

# Windowless: imported heaps recycled by a workload that only copies give
# their windows back -- the device returns to its baseline footprint -- while
# a live import keeps reading its own bytes.
heap_import_churn = executable('heap-import-churn-test',
  ['heap_import_churn_test.cpp', 'metal_alloc_size.mm'],
  include_directories: [test_native_inc, include_directories('../src')],
  link_with: dmn_lib,
  dependencies: [cocoa_deps, directx_native_hdr])
test('heap-import-churn', heap_import_churn, env: ['DMN_LOG=warn'],
     is_parallel: false, timeout: 300)

# Windowless: a released D3D11 device is parked and serves the next create
# with the same arguments (D3DMetal never frees one, and its 256 MiB pool would
# otherwise leak per device) -- state cleared, never one whose immediate
# context is still held or whose queue does not drain.
device_reuse = executable('device-reuse-test',
  ['device_reuse_test.cpp', 'metal_alloc_size.mm'],
  include_directories: test_native_inc,
  link_with: dmn_lib,
  dependencies: [cocoa_deps, directx_native_hdr])
test('device-reuse', device_reuse, env: ['DMN_LOG=info'],
     is_parallel: false, timeout: 120)
