/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Memory audit of every shared-resource path we intercept: does any D3D entry
 * point end up backing ONE logical resource with TWO allocations?
 *
 * The sharing machinery substitutes its own shared-memory-backed Metal object
 * for the one D3DMetal was about to create, so a shared resource should cost
 * the same as an unshared one. A path where the substitution is additive
 * rather than substitutive — the framework allocates and we allocate too —
 * costs twice the memory, and no other test in the suite can see it: they all
 * check that the bytes are correct, never how many allocations hold them.
 *
 * == How a case is measured ==
 *
 * Each case HOLDS N resources at once and reports two numbers per byte of
 * resource: how many bytes were RESERVED, and how many the machine is actually
 * HOLDING. See "Reserved vs resident" below for why both exist and which one
 * the verdict uses.
 *
 * RESERVED comes from MTLDevice.currentAllocatedSize (see metal_alloc_size.mm),
 * read twice — at payload P and 2P with N fixed — with the multiplier taken as
 * the SLOPE between the two. Differencing cancels fixed overheads.
 *
 * Holding N rather than measuring one at a time keeps the slope out of the
 * noise: D3DMetal suballocates unshared resources out of a pool it grows in
 * 256 MiB chunks, so a single create usually reports +0 and occasionally
 * +256 MiB. Keep DMN_FP_N * DMN_FP_MB comfortably above 1 GiB.
 *
 * == Why these two metrics ==
 *
 * The task's phys_footprint is unusable here: a GPU-only write to shm-backed
 * memory (the shape of every substituted shared resource) is charged NOTHING
 * to it, it charges per MAPPING rather than per physical page (an aliased
 * import reads double), and it lags releases into the next case's baseline.
 *
 * RESERVED therefore comes from MTLDevice.currentAllocatedSize, which is
 * immediate, exact, symmetric on release, and counts the substituted backings
 * as well as the framework's own allocations. RESIDENT comes from host-wide
 * page counts (wired+active+compressed), the only accounting on macOS that
 * counts each physical page exactly once; GPU-written pages land in
 * wire_count for shm-backed and private allocations alike.
 *
 * The verdict is on RESIDENT, because pages the machine is actually holding
 * are what slow everything else down; a reservation nothing writes stays
 * virtual, while one referenced by submitted work becomes real memory (a GPU
 * write commits a whole Metal allocation at once). Two properties of the page
 * accounting shape how it is measured:
 *
 *  1. Host statistics can lag GPU completion and consecutive calls can return
 *     the same cached snapshot. Require a positive rise and three fresh
 *     observations with no significant new peak while resources are alive.
 *  2. Freed pages are not reclaimed until something needs them, so within one
 *     process a case's baseline still holds the previous case's released
 *     memory and the two cancel. Only process exit returns pages
 *     unconditionally, so each case's resident figure is measured in a fresh
 *     child (measure_resident_child).
 *
 * "CreateHeap only" and "heap_from_fd only" isolate a heap's own cost from
 * that of the resources placed in it.
 *
 * == What fails the test ==
 *
 * A sharing path holding at or above DMN_FP_MAX_RESIDENT (default 1.6) bytes
 * of RESIDENT memory per byte of resource, corroborated by the reservation,
 * FAILS (RAM-DOUBLE), as does one that
 * produces more distinct shm objects than there are resources (COPIES — it is
 * not aliasing). A path that over-RESERVES but holds ~1x resident is reported
 * as `reserve2x` and does not fail: address space and video-memory budget are
 * worth knowing about, but they are not what slows a machine down.
 *
 * Unshared controls are measured but never judged: they are the reference for
 * what the same create costs without us in the path. Missing shared storage,
 * failed measurements and invalid negative controls fail. Unsupported paths
 * block coverage. Pressure, partial workloads and report-only runs exit 77
 * so Meson cannot count them as a successful baseline.
 *
 * Env: DMN_FP_MB=<n>      payload per resource in MiB (default 64)
 *      DMN_FP_N=<n>       resources held at once (default 16)
 *      DMN_FP_MAX=<f>     reserved ratio reported as reserve2x (default 1.75)
 *      DMN_FP_MAX_RESIDENT=<f>  failing resident ratio (default 1.6)
 *      DMN_FP_CASE=<name> internal: run one case, print its resident bytes
 *      DMN_FP_GROUP=<grp> disambiguate identical case names across APIs
 *      DMN_FP_ONLY=<sub>  run only cases whose group/name contains <sub>
 *      DMN_FP_REPORT=1    report only, never qualify as a pass
 *      DMN_FP_PREFLIGHT_LOCK=<file> serialize workloads after parallel preflight
 *
 * --self-test exercises failure paths without a framework or GPU.
 * Prints "SHFP: PASS" and exits 0 on success.
 */

#include <cerrno>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <functional>
#include <set>
#include <string>
#include <vector>

#include <fcntl.h>
#include <libproc.h>
#include <mach-o/dyld.h>
#include <spawn.h>
#include <sys/file.h>
#include <sys/wait.h>
#include <mach/mach.h>
#include <sys/sysctl.h>
#include <mach/mach_host.h>
#include <map>
#include <sys/mman.h>
#include <unistd.h>

#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_2.h>
#include <windows.h>

#include "d3dmetal_native.h"
#include "dmn_d3d12_up.h" /* CreateCommittedResource1/2/3, CreateHeap1, ... */
#include "dmn_share.h"    /* dmn_share_anon_file */

#define T_TAG "SHFP"
#include "common/check.h"
#include "common/com.h"
#include "common/dx11.h"
#include "common/dx12.h"
#include "common/gpu.h"
#include "common/skip.h"
#include "common/util.h"

extern "C" unsigned long long dmn_test_metal_allocated_size(void);
extern "C" const char* dmn_test_metal_device_name(void);

namespace {

/* == Tunables ============================================================= */

uint64_t g_payload = 64ull << 20;
int g_n = 16;
bool g_report = false;
bool g_scaled = false;
std::string g_only;

/* The gate, applied to the SLOPE (bytes reserved per byte of resource). Fixed
 * overheads are differenced out before this is applied, so the band left to
 * cover is only measurement noise — but the pool's 256 MiB quantization lands
 * unevenly across the two passes, so keep some room. 1.75 still separates a
 * clean 1.0 from a clean 2.0. */
double g_max_ratio = 1.75;

/* Resident bytes are noisier than reserved ones (other processes are in the
 * host-wide counter), so the resident gate is looser. A true 2x still clears
 * it by a wide margin. */
double g_max_resident = 1.6;

constexpr uint32_t kTexW = 4096; /* BGRA8 -> 16 KiB rows, so a linear
                                    substitution has no stride padding to
                                    confuse the ratio with */
uint32_t tex_h() { return (uint32_t)(g_payload / (4ull * kTexW)); }

double mib(int64_t bytes) { return (double)bytes / (1024.0 * 1024.0); }
uint64_t metal_alloc() { return dmn_test_metal_allocated_size(); }

/* == What the machine thinks is in use ==================================== */
/* Host-wide (see the header): other processes are in the number too, which is
 * tolerable because the payloads are ~1 GiB and the deltas are differenced
 * across two passes, but it is why the resident thresholds are looser than
 * the reserved ones and why a case reports both. */
/* Only the child writes resources. Each registration explicitly states
 * whether a resident measurement is required, independent of GPU success. */
bool g_do_touch = false;

struct HostMemory {
    uint64_t used = 0, total = 0;
    uint64_t faults = 0, zero_fill = 0;
    bool valid() const { return used && used <= total; }
    bool above(unsigned percent) const { return used * 100 > total * percent; }

    /* An unchanged byte total can be a real plateau. Use independent
     * cumulative counters from the same VM snapshot to detect repeats. */
    bool fresh_since(const HostMemory& prev) const {
        return faults != prev.faults || zero_fill != prev.zero_fill;
    }
};

HostMemory sample_memory() {
    uint64_t ram = 0;
    size_t n = sizeof ram;
    if (sysctlbyname("hw.memsize", &ram, &n, nullptr, 0) != 0 || n != sizeof ram)
        return {};
    vm_statistics64_data_t v{};
    mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
    const host_t host = mach_host_self();
    vm_size_t page = 0;
    const bool ok = host_statistics64(host, HOST_VM_INFO64, (host_info64_t)&v,
                                      &count) == KERN_SUCCESS &&
                    count >= HOST_VM_INFO64_COUNT &&
                    host_page_size(host, &page) == KERN_SUCCESS;
    mach_port_deallocate(mach_task_self(), host);
    if (!ok || !page)
        return {};
    const uint64_t pages = (uint64_t)v.wire_count + v.active_count + v.compressor_page_count;
    return {pages * page, ram, v.faults, v.zero_fill_count};
}

struct Identity {
    const char* group = "-";
    const char* name = "-";
};

bool log_sample(HostMemory m, const char* stage, Identity id) {
    if (!m.valid()) {
        fprintf(stderr, T_TAG ": host memory counters unavailable at %s\n", stage);
        return false;
    }
    printf(T_TAG ": pressure stage=%s used=%llu total=%llu percent=%.2f group=%s case=%s\n",
           stage, (unsigned long long)m.used, (unsigned long long)m.total,
           100.0 * m.used / m.total, id.group, id.name);
    fflush(stdout);
    return true;
}

int incomplete(const char* reason) {
    printf(T_TAG ": INCOMPLETE — %s\n", reason);
    return T_SKIP_CODE;
}

int guard(HostMemory m, const char* stage, Identity id) {
    if (!log_sample(m, stage, id))
        return 1;
    return m.above(60) ? incomplete("host memory in use above 60% of RAM") : 0;
}

struct Preflight {
    unsigned consecutive = 0;
    bool ready(HostMemory m) {
        consecutive = m.valid() && !m.above(55) ? consecutive + 1 : 0;
        return consecutive >= 3;
    }
};

/* Registered and standalone runs each need a quiet start. An optional flock
 * lets several invocations wait concurrently while serializing all GPU work.
 * Keep the descriptor until process exit, including device teardown. */
int preflight(Identity id) {
    int lock = -1;
    if (const char* path = getenv("DMN_FP_PREFLIGHT_LOCK")) {
        lock = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (lock < 0) {
            perror(T_TAG ": open preflight lock");
            return 1;
        }
    }
    Preflight samples;
    constexpr unsigned interval = 2000;
    const uint64_t deadline = now_ms() + 300000;
    while (now_ms() <= deadline) {
        HostMemory m = sample_memory();
        if (!log_sample(m, "preflight", id))
            return 1;
        if (samples.ready(m)) {
            if (lock < 0 || flock(lock, LOCK_EX | LOCK_NB) == 0)
                return 0;
            if (errno != EWOULDBLOCK) {
                perror(T_TAG ": acquire preflight lock");
                return 1;
            }
        }
        if (now_ms() + interval > deadline)
            break;
        sleep_ms(interval);
    }
    return incomplete("preflight timed out waiting for three samples <=55% and exclusive access");
}

/* == Telling a second allocation from a second mapping ==================== */
/*
 * currentAllocatedSize counts a substituted backing once per Metal object
 * wrapping it, and a same-process open of a shared handle reuses the
 * producer's MTLBuffer outright (dmn_share_metal.mm's alias cache), so the
 * `OpenSharedHandle xN` rows legitimately read a reserved slope of 0 or below
 * once the declared re-wrap is subtracted. That is aliasing working, not a
 * doubling, and harmless to the verdict (reserved never gates on its own).
 * Only a genuinely separate allocation costs the memory twice.
 *
 * The two are told apart with two independent facts:
 *
 *  - Each case DECLARES how many bytes of its Metal total are re-wraps of an
 *    already-counted object, because the case built the scenario and knows: N
 *    producers opened k times each is N*k*payload of re-wrap. Subtracting that
 *    leaves the distinct backing, which is what the verdict judges.
 *  - The shm census below independently COUNTS the distinct objects, which is
 *    what makes the declaration honest rather than assumed. An import that
 *    quietly copied instead of aliasing would produce 2N objects where the case
 *    says N, and is reported as COPIES. A shadow that is a Metal allocation
 *    rather than an shm object shows up in the same check from the other side:
 *    the Metal total exceeds the declared re-wraps plus the census.
 *
 * Identity is pshm_name, which outlives the immediate shm_unlink and is shared
 * by dups; fds are NOT a proxy for mappings (each registration dups its own,
 * so a producer holds two fds for one object). Names are 8 hex digits of
 * arc4random, so two live objects colliding is a ~2^-32 event per create.
 */
struct ShmCensus {
    uint64_t object_bytes = 0; /* summed over DISTINCT objects */
    int fds = 0, objects = 0;
};

ShmCensus shm_census() {
    ShmCensus c;
    std::map<std::string, uint64_t> objs;
    for (int fd = 0; fd < 4096; fd++) {
        if (fcntl(fd, F_GETFD) == -1)
            continue;
        struct pshm_fdinfo pi;
        const int n = proc_pidfdinfo(getpid(), fd, PROC_PIDFDPSHMINFO, &pi,
                                     sizeof pi);
        if (n < (int)sizeof pi)
            continue; /* not a POSIX shm fd */
        objs[std::string(pi.pshminfo.pshm_name)] =
            (uint64_t)pi.pshminfo.pshm_stat.vst_size;
        c.fds++;
    }
    for (const auto& kv : objs)
        c.object_bytes += kv.second;
    c.objects = (int)objs.size();
    return c;
}

/* == Case harness ========================================================= */

/* Only fresh observations can advance either stability check. Keep the last
 * settled snapshot for both the pressure guard and the residency delta. */
struct HostBaseline {
    HostMemory last;
    unsigned stable = 0;

    bool observe(HostMemory sample) {
        if (!sample.fresh_since(last))
            return false;
        const int64_t change = (int64_t)sample.used - (int64_t)last.used;
        last = sample;
        stable = (change > -(32 << 20) && change < (32 << 20)) ? stable + 1 : 0;
        return stable >= 3;
    }
};

struct ResidentPeak {
    HostMemory baseline;
    HostMemory last = baseline;
    int64_t peak = 0;
    unsigned polls = 0, repeats = 0, stable = 0;

    bool observe(HostMemory sample) {
        ++polls;
        if (!sample.fresh_since(last)) {
            ++repeats;
            return false;
        }
        last = sample;
        const int64_t delta = (int64_t)sample.used - (int64_t)baseline.used;
        if (delta <= 0 || !peak || delta > peak + (8 << 20))
            stable = 0;
        else
            ++stable;
        if (delta > peak)
            peak = delta;
        return stable >= 3;
    }
};

/* A case creates its resources, declares how many bytes of backing SHOULD
 * exist for them, calls mark() with everything still held, and returns. The
 * harness reads the allocator before it runs and again after its holders have
 * gone out of scope. */
struct Probe {
    uint64_t base = 0;
    HostMemory base_host;
    ShmCensus base_shm;
    uint64_t expected = 0;
    uint64_t rewrap = 0;  /* declared bytes that re-wrap an object already counted */
    bool wants_shm = false; /* the case asked for sharing, so a substituted
                               shm backing must exist */
    int64_t live = 0;     /* Metal bytes, every wrapper counted */
    int64_t distinct = 0; /* the same with declared re-wraps removed */
    int64_t resident = 0; /* host-wide pages held, once everything is touched */
    bool marked = false;
    bool rejected = false;
    bool blocked = false;
    bool cleanup_ok = true;
    bool touched = false; /* the case GPU-touched what it made, so `resident`
                             is the real cost rather than "nothing read it" */
    int64_t shm_obj = 0;  /* census: bytes in distinct shm objects */
    int shm_objs = 0;
    std::string note;

    /* `alias_bytes`: of `bytes`, how much is a second (third, ...) Metal object
     * over shm this case already accounted for. 0 for a plain producer. */
    void expect(uint64_t bytes, uint64_t alias_bytes = 0, bool shared = false) {
        expected = bytes;
        rewrap = alias_bytes;
        wants_shm = shared;
    }
    /* Call after the resources have been written by the GPU. The page
     * accounting lags GPU completion (see the header), so wait for the number
     * to stop climbing and take the plateau. */
    void mark_resident() {
        ResidentPeak samples{base_host};
        for (unsigned waited = 0; waited < 8000; waited += 250) {
            sleep_ms(250);
            const HostMemory sample = sample_memory();
            if (!sample.valid()) {
                say("host memory counters unavailable during residency");
                return;
            }
            if (samples.observe(sample)) {
                resident = samples.peak;
                touched = true;
                break;
            }
        }
        printf(T_TAG ": sampling polls=%u repeats=%u stable=%u\n",
               samples.polls, samples.repeats, samples.stable);
        if (!touched)
            say("no stable positive residency after 32 polls");
    }
    void mark() {
        live = (int64_t)metal_alloc() - (int64_t)base;
        marked = true;
        distinct = live - (int64_t)rewrap;
        const ShmCensus now = shm_census();
        shm_obj = (int64_t)now.object_bytes - (int64_t)base_shm.object_bytes;
        shm_objs = now.objects - base_shm.objects;
    }
    void say(const std::string& s) { note = s; }
    void unsupported(const std::string& s) { blocked = true; say(s); }
    bool missing_shm() const { return wants_shm && (shm_objs < g_n || shm_obj <= 0); }
    bool copies(uint64_t payload) const {
        return shm_objs > g_n || shm_obj > (int64_t)(expected + payload / 2);
    }
};

enum class Residency { Untouched, Measured, Rejected, Deferred, Blocked, Failed };

struct Row {
    std::string group, name, note;
    uint64_t expected = 0;
    int64_t shm_obj = 0;
    int64_t resident = 0;
    Residency residency = Residency::Untouched;
    int shm_objs = 0;
    bool missing_shm = false;
    bool copies = false;
    double slope = 0;   /* reserved multiplier: d(distinct)/d(payload), N fixed */
    double rslope = 0;  /* the same for RESIDENT bytes — what the verdict uses */
    bool marked = false;
    bool wants_shm = false;
};

std::string hr_str(const char* what, HRESULT hr) {
    char b[96];
    snprintf(b, sizeof b, "%s returned 0x%08x", what, (unsigned)hr);
    return b;
}

std::vector<Row> g_rows;

using CaseFn = std::function<bool(Probe&)>;

struct CaseDef {
    std::string group, name;
    CaseFn fn;
    bool needs_resident;
    Identity id() const { return {group.c_str(), name.c_str()}; }
    bool negative_control() const {
        return group == "d3d11" && name == "CreateTexture3D SHARED";
    }
};
std::vector<CaseDef> g_cases;

/* Wait for host-wide memory to stop moving. Releases land asynchronously, and
 * an unsettled baseline is what turns a 1x case into a negative reading. */
bool settle_host(HostMemory& baseline) {
    HostBaseline samples{sample_memory()};
    if (!samples.last.valid())
        return false;
    for (unsigned waited = 0; waited < 4000; waited += 200) {
        sleep_ms(200);
        const HostMemory sample = sample_memory();
        if (!sample.valid())
            return false;
        if (samples.observe(sample)) {
            baseline = samples.last;
            return true;
        }
    }
    return false;
}

/* One measurement of a case at the payload currently in g_payload. Measures
 * RESERVED bytes only, which come from Metal's allocator and are immediate —
 * no host-memory settling needed, and skipping it keeps the parent's two
 * passes cheap. Residency settles in the child, where it matters. */
int run_pass(const CaseDef& c, const char* stage, Probe& p) {
    p.base_shm = shm_census();
    p.base = metal_alloc();
    if (int rc = guard(sample_memory(), stage, c.id()))
        return rc;
    const bool ran = c.fn(p);
    /* Deferred destruction: both runtimes retire on GPU completion. */
    sleep_ms(250);
    if (!p.cleanup_ok)
        return 1;
    if (c.negative_control())
        return ran && p.rejected ? 0 : 1;
    if (p.blocked)
        return 2;
    return ran && p.marked && p.expected && !p.rejected ? 0 : 1;
}

/* Each case is measured TWICE, at payload P and 2P with N held fixed, and the
 * multiplier is the SLOPE between them:
 *
 *     distinct(T) = k*T + c*N + F,  T = N*payload
 *     k = (distinct(2P) - distinct(P)) / (N*P)
 *
 * because a single ratio distinct/(N*payload) cannot tell a multiplier from an
 * overhead: it reports k + (c*N + F)/(N*payload) and blames all of it on k.
 * Differencing two payloads at fixed N cancels BOTH constant terms — the
 * per-resource overhead c (a header, a keyed-mutex page) and the per-case
 * overhead F (most importantly D3DMetal's 256 MiB pool quantization, which is
 * what made the unshared controls read 1.5x-2.0x and vary with N).
 *
 * The resident measurement is independent, at P only. */
/* Registration only — measurement happens later, because the resident half of
 * each case runs in a child process and the parent needs the list first. */
void run_case(const char* group, const char* name, const CaseFn& fn,
              bool needs_resident = false) {
    g_cases.push_back(CaseDef{group, name, fn, needs_resident});
}

/* == Resident bytes, measured in a child process ========================== */
/* Each case's resident measurement runs in a fresh child (see the header for
 * why). D3D11 and D3D12 both have CreateSharedHandle x1/x4. Selecting by
 * name alone dispatches D3D12's buffer measurement to D3D11's untouched
 * texture case. Keep unqualified selectors only for unique names. */
const CaseDef* resident_case(const char* group, const char* name) {
    const CaseDef* match = nullptr;
    for (const CaseDef& c : g_cases) {
        if (c.name != name || (group && c.group != group))
            continue;
        if (match) {
            fprintf(stderr, T_TAG ": ambiguous resident case %s; set DMN_FP_GROUP\n",
                    name);
            return nullptr;
        }
        match = &c;
    }
    if (!match)
        fprintf(stderr, T_TAG ": unknown resident case %s/%s\n",
                group ? group : "*", name);
    return match;
}

constexpr const char* kResidentPrefix = "RESIDENT_BYTES ";

/* Each resident child writes a full payload. Zero cannot verify that write. */
bool parse_resident(const std::string& buf, int64_t* out) {
    const size_t at = buf.find("RESIDENT_BYTES");
    if (at == std::string::npos || (at && buf[at - 1] != '\n') ||
        buf.compare(at, strlen(kResidentPrefix), kResidentPrefix) ||
        buf.find("RESIDENT_BYTES", at + 1) != std::string::npos)
        return false;
    const char* start = buf.data() + at + strlen(kResidentPrefix);
    const char* end = buf.data() + buf.size();
    int64_t bytes;
    if (start == end || *start < '0' || *start > '9')
        return false;
    auto result = std::from_chars(start, end, bytes);
    if (result.ec != std::errc{} || result.ptr == end || *result.ptr != '\n' || bytes <= 0)
        return false;
    *out = bytes;
    return true;
}

Residency child_result(int status, const std::string& buf, int64_t* out) {
    if (!WIFEXITED(status))
        return Residency::Failed;
    switch (WEXITSTATUS(status)) {
    case T_SKIP_CODE:
        return buf.find(T_TAG ": INCOMPLETE") != std::string::npos &&
               buf.find("RESIDENT_BYTES") == std::string::npos
                   ? Residency::Deferred : Residency::Failed;
    case 2:
        return buf.find("RESIDENT_BYTES") == std::string::npos
                   ? Residency::Blocked : Residency::Failed;
    case 0:
        return buf.find(T_TAG ": INCOMPLETE") == std::string::npos && parse_resident(buf, out)
                   ? Residency::Measured : Residency::Failed;
    default:
        return Residency::Failed;
    }
}

Residency measure_resident_child(const CaseDef& c, int64_t* out) {
    auto fail = [&](const char* why) {
        fprintf(stderr, T_TAG ": %s/%s resident child failed: %s\n",
                c.group.c_str(), c.name.c_str(), why);
        return Residency::Failed;
    };
    char exe[4096];
    uint32_t n = sizeof exe;
    if (_NSGetExecutablePath(exe, &n) != 0)
        return fail("executable path too long");

    int fds[2];
    if (pipe(fds) != 0)
        return fail(strerror(errno));

    std::string case_env = "DMN_FP_CASE=" + c.name;
    std::string group_env = "DMN_FP_GROUP=" + c.group;
    char mb_env[64], n_env[64];
    snprintf(mb_env, sizeof mb_env, "DMN_FP_MB=%llu",
             (unsigned long long)(g_payload >> 20));
    snprintf(n_env, sizeof n_env, "DMN_FP_N=%d", g_n);
    char log_env[] = "DMN_LOG=error";
    const char* fw = getenv("D3DMETAL_FRAMEWORK_PATH");
    std::string fw_env = std::string("D3DMETAL_FRAMEWORK_PATH=") + (fw ? fw : "");
    char* envp[] = {case_env.data(), group_env.data(), mb_env, n_env, log_env,
                    fw ? fw_env.data() : nullptr, nullptr};
    char child_arg[] = "--resident-child";
    char* argv[] = {exe, child_arg, nullptr};

    pid_t pid = 0;
    posix_spawn_file_actions_t fa;
    int rc = posix_spawn_file_actions_init(&fa);
    if (rc == 0) {
        rc = posix_spawn_file_actions_addclose(&fa, fds[0]);
        if (!rc)
            rc = posix_spawn_file_actions_adddup2(&fa, fds[1], STDOUT_FILENO);
        if (!rc && fds[1] != STDOUT_FILENO)
            rc = posix_spawn_file_actions_addclose(&fa, fds[1]);
        if (!rc)
            rc = posix_spawn(&pid, exe, &fa, nullptr, argv, envp);
        posix_spawn_file_actions_destroy(&fa);
    }
    close(fds[1]);
    if (rc != 0) {
        close(fds[0]);
        return fail(strerror(rc));
    }

    std::string buf;
    char tmp[512];
    int read_error = 0;
    for (;;) {
        const ssize_t got = read(fds[0], tmp, sizeof tmp);
        if (got > 0)
            buf.append(tmp, (size_t)got);
        else if (!got)
            break;
        else if (errno != EINTR) {
            read_error = errno;
            break;
        }
    }
    close(fds[0]);
    int status = 0;
    while (waitpid(pid, &status, 0) == -1)
        if (errno != EINTR)
            return fail(strerror(errno));
    if (read_error)
        return fail(strerror(read_error));
    /* Preserve the child's pressure checks alongside this row in the parent's
     * evidence while keeping the RESIDENT_BYTES protocol private. */
    for (size_t pos = 0; pos < buf.size();) {
        const size_t end = buf.find('\n', pos);
        if (end == std::string::npos)
            break;
        if (buf.compare(pos, strlen(T_TAG ": pressure "), T_TAG ": pressure ") == 0 ||
            buf.compare(pos, strlen(T_TAG ": sampling "), T_TAG ": sampling ") == 0)
            fwrite(buf.data() + pos, 1, end + 1 - pos, stdout);
        pos = end + 1;
    }
    const Residency result = child_result(status, buf, out);
    if (result == Residency::Failed) {
        char why[96];
        snprintf(why, sizeof why, "wait status 0x%x or invalid RESIDENT_BYTES", status);
        return fail(why);
    }
    return result;
}

Residency pass_status(int rc) {
    switch (rc) {
    case T_SKIP_CODE: return Residency::Deferred;
    case 2: return Residency::Blocked;
    default: return Residency::Failed;
    }
}

void measure_case(const CaseDef& cd) {
    Row row;
    row.group = cd.group;
    row.name = cd.name;
    const uint64_t payload = g_payload;

    Probe a, b;
    const int first = run_pass(cd, "reserve-1", a);
    /* A wrong HRESULT at P still requires independent evidence at 2P.
     * Never allocate again after a pressure or counter failure. */
    int second = 0;
    if (!first || (cd.negative_control() && !a.note.empty())) {
        g_payload = payload * 2;
        second = run_pass(cd, "reserve-2", b);
        g_payload = payload;
    }
    if (first || second) {
        row.residency = pass_status(first ? first : second);
        row.note = first ? a.note : b.note;
    } else if (cd.negative_control()) {
        row.residency = Residency::Rejected;
    } else if (a.wants_shm != b.wants_shm ||
               (cd.group != "fence" && b.expected <= a.expected)) {
        row.residency = Residency::Failed;
        row.note = "inconsistent reservation expectations";
    } else {
        row.marked = true;
        row.expected = a.expected;
        row.wants_shm = a.wants_shm;
        row.shm_obj = a.shm_obj;
        row.shm_objs = a.shm_objs;
        row.missing_shm = a.missing_shm() || b.missing_shm();
        row.copies = a.copies(payload) || b.copies(payload * 2);
        printf(T_TAG ": reservation bytes1=%lld bytes2=%lld group=%s case=%s\n",
               (long long)a.distinct, (long long)b.distinct,
               cd.group.c_str(), cd.name.c_str());
        /* Placements may declare a larger heap than the logical payload.
         * Fences have a constant page-sized expectation, hence no slope. */
        if (b.expected > a.expected)
            row.slope = (double)(b.distinct - a.distinct) / (b.expected - a.expected);
        if (cd.needs_resident) {
            const int rc = guard(sample_memory(), "before-child", cd.id());
            row.residency = rc ? pass_status(rc) : measure_resident_child(cd, &row.resident);
            row.rslope = (double)row.resident / a.expected;
            if (row.residency == Residency::Measured)
                printf(T_TAG ": resident bytes=%lld group=%s case=%s\n",
                       (long long)row.resident, cd.group.c_str(), cd.name.c_str());
        }
    }
    if (row.residency == Residency::Deferred)
        row.note = "host memory pressure";
    g_rows.push_back(row);

    /* Legacy framework pools can retain chunks across cases. Keep the safety
     * reduction, but the report must label the entire run incomplete. */
    if (!g_scaled && !row.wants_shm && row.marked && row.slope >= 2.0 &&
        g_n > 4 && cd.group == "d3d12" &&
        (cd.name.find("buf") != std::string::npos ||
         cd.name.find("CreateHeap only") != std::string::npos)) {
        g_scaled = true;
        g_n = 4;
        printf(T_TAG ": control %s reserves %.2fx per byte — framework pools "
               "every resource; scaling N to %d for the remaining cases\n",
               cd.name.c_str(), row.slope, g_n);
    }
    fflush(stdout);
}

/* == Shared state ========================================================= */

struct Env {
    Com<ID3D11Device> d11;
    Com<ID3D11DeviceContext> ctx11;
    Com<ID3D11Device1> d11_1;
    Com<ID3D11Device3> d11_3;
    Com<ID3D11Device5> d11_5;
    Com<ID3D12Device> d12;
    Com<ID3D12CommandQueue> q12;
    Com<ID3D12CommandAllocator> alloc12;
    Com<ID3D12GraphicsCommandList> list12;
    Com<ID3D12Fence> fence12;
    UINT64 fv = 0;
    Com<ID3D12Resource> src12; /* warmed before recording baselines */
};
Env g;

/* Submit `body` and wait for it to retire. */
bool gpu12_run(const std::function<void(ID3D12GraphicsCommandList*)>& body) {
    if (!g.q12 || FAILED(g.alloc12->Reset()) ||
        FAILED(g.list12->Reset(g.alloc12.ptr(), nullptr)))
        return false;
    body(g.list12.ptr());
    if (FAILED(g.list12->Close()))
        return false;
    ID3D12CommandList* lists[] = {g.list12.ptr()};
    g.q12->ExecuteCommandLists(1, lists);
    return t_gpu_signal_and_wait_d3d12(g.q12.ptr(), g.fence12.ptr(), ++g.fv, 20000) &&
           g.d12->GetDeviceRemovedReason() == S_OK;
}

/* Make every byte of these buffers real. A GPU write commits a whole Metal
 * allocation at once, so this is what turns a reservation into resident pages
 * — and what proves a reservation nothing writes stays virtual. */
bool touch12_bufs(const std::vector<Com<ID3D12Resource>>& v, uint64_t bytes) {
    if (v.empty() || !g.src12)
        return false;
    if (!g_do_touch)
        return false;
    for (const auto& r : v)
        if (!r || r.ptr() == g.src12.ptr())
            return false;
    return gpu12_run([&](ID3D12GraphicsCommandList* cl) {
        for (const auto& r : v)
            cl->CopyBufferRegion(r.ptr(), 0, g.src12.ptr(), 0, bytes);
    });
}

bool touch11_texs(const std::vector<Com<ID3D11Texture2D>>& v) {
    if (v.empty())
        return false;
    if (!g_do_touch)
        return false;
    const float c[4] = {0.25f, 0.5f, 0.75f, 1.0f};
    for (const auto& t : v) {
        Com<ID3D11RenderTargetView> rtv;
        if (!t || FAILED(g.d11->CreateRenderTargetView(t.ptr(), nullptr, &rtv)) ||
            !rtv)
            return false;
        g.ctx11->ClearRenderTargetView(rtv.ptr(), c);
    }
    g.ctx11->Flush();
    return t_gpu_queue_alive_d3d11(g.d11.ptr(), g.ctx11.ptr(), 20000) &&
           g.d11->GetDeviceRemovedReason() == S_OK;
}

D3D11_TEXTURE2D_DESC t2d(UINT misc) {
    D3D11_TEXTURE2D_DESC td{};
    td.Width = kTexW;
    td.Height = tex_h();
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc = {1, 0};
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    td.MiscFlags = misc;
    return td;
}

D3D11_BUFFER_DESC bd11(UINT misc) {
    D3D11_BUFFER_DESC b{};
    b.ByteWidth = (UINT)g_payload;
    b.Usage = D3D11_USAGE_DEFAULT;
    b.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    b.MiscFlags = misc;
    return b;
}

D3D12_RESOURCE_DESC buf_desc(uint64_t bytes) {
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = bytes;
    rd.Height = 1;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    return rd;
}

D3D12_RESOURCE_DESC tex_desc() {
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = kTexW;
    rd.Height = tex_h();
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    return rd;
}

/* The ...1/2/3 entry points take the SamplerFeedback-extended desc; the extra
 * field is zero for everything here. D3D12_BARRIER_LAYOUT_COMMON is 0 (the
 * enum itself is only forwarded, so dmn_d3d12_up.h types it as UINT). */
D3D12_RESOURCE_DESC1 desc1_of(const D3D12_RESOURCE_DESC& rd) {
    D3D12_RESOURCE_DESC1 d{};
    d.Dimension = rd.Dimension;
    d.Alignment = rd.Alignment;
    d.Width = rd.Width;
    d.Height = rd.Height;
    d.DepthOrArraySize = rd.DepthOrArraySize;
    d.MipLevels = rd.MipLevels;
    d.Format = rd.Format;
    d.SampleDesc = rd.SampleDesc;
    d.Layout = rd.Layout;
    d.Flags = rd.Flags;
    return d;
}
constexpr DMN_D3D12_BARRIER_LAYOUT kLayoutCommon = 0;

HRESULT committed(D3D12_HEAP_TYPE type, const D3D12_RESOURCE_DESC& rd,
                  D3D12_HEAP_FLAGS flags, ID3D12Resource** out) {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = type;
    return g.d12->CreateCommittedResource(&hp, flags, &rd,
                                          D3D12_RESOURCE_STATE_COMMON, nullptr,
                                          __uuidof(ID3D12Resource), (void**)out);
}

/* Upload real initialized bytes to a separate DEFAULT resource. The upload
 * dies only after the queue fence retires. Both buffers are outside all
 * measurement intervals. Only the P pass performs residency writes. */
bool warm_copy_source() {
    const D3D12_RESOURCE_DESC rd = buf_desc(g_payload);
    if (FAILED(committed(D3D12_HEAP_TYPE_DEFAULT, rd, D3D12_HEAP_FLAG_NONE,
                         &g.src12)) || !g.src12)
        return false;
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_UPLOAD;
    Com<ID3D12Resource> upload;
    if (FAILED(g.d12->CreateCommittedResource(
            &hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_GENERIC_READ,
            nullptr, __uuidof(ID3D12Resource), (void**)&upload)) || !upload)
        return false;
    D3D12_RANGE no_read{0, 0};
    void* data = nullptr;
    if (FAILED(upload->Map(0, &no_read, &data)) || !data)
        return false;
    memset(data, 0xa5, (size_t)g_payload);
    upload->Unmap(0, nullptr);
    return gpu12_run([&](ID3D12GraphicsCommandList* cl) {
        cl->CopyBufferRegion(g.src12.ptr(), 0, upload.ptr(), 0, g_payload);
    });
}

/* Explicitly distinguish unavailable operations from execution failures. */
bool unimpl(Probe& p, HRESULT hr) {
    if (t_unimplemented(hr)) {
        p.unsupported(hr_str("unsupported operation", hr));
        return true;
    }
    return false;
}

/* == D3D11 producers ====================================================== */

bool c11_tex(Probe& p, UINT misc) {
    std::vector<Com<ID3D11Texture2D>> v(g_n);
    D3D11_TEXTURE2D_DESC td = t2d(misc);
    for (int i = 0; i < g_n; i++) {
        HRESULT hr = g.d11->CreateTexture2D(&td, nullptr, &v[i]);
        if (unimpl(p, hr))
            return false;
        if (FAILED(hr) || !v[i])
            return false;
    }
    p.expect((uint64_t)g_n * g_payload, 0, misc != 0);
    p.mark();
    if (touch11_texs(v))
        p.mark_resident();
    return true;
}

bool c11_tex1(Probe& p) {
    if (!g.d11_3) {
        p.unsupported("ID3D11Device3 unavailable");
        return false;
    }
    D3D11_TEXTURE2D_DESC b = t2d(D3D11_RESOURCE_MISC_SHARED);
    D3D11_TEXTURE2D_DESC1 td{};
    memcpy(&td, &b, sizeof(b));
    td.TextureLayout = D3D11_TEXTURE_LAYOUT_UNDEFINED;
    std::vector<Com<ID3D11Texture2D1>> v(g_n);
    for (int i = 0; i < g_n; i++) {
        HRESULT hr = g.d11_3->CreateTexture2D1(&td, nullptr, &v[i]);
        if (unimpl(p, hr))
            return false;
        if (FAILED(hr) || !v[i])
            return false;
    }
    p.expect((uint64_t)g_n * g_payload, 0, true);
    p.mark();
    return true;
}

bool c11_buf(Probe& p, UINT misc) {
    std::vector<Com<ID3D11Buffer>> v(g_n);
    D3D11_BUFFER_DESC bd = bd11(misc);
    for (int i = 0; i < g_n; i++) {
        HRESULT hr = g.d11->CreateBuffer(&bd, nullptr, &v[i]);
        if (unimpl(p, hr))
            return false;
        if (FAILED(hr) || !v[i])
            return false;
    }
    p.expect((uint64_t)g_n * g_payload, 0, misc != 0);
    p.mark();
    return true;
}

bool shared_3d_rejected(HRESULT hr, ID3D11Texture3D* ptr) {
    return hr == E_INVALIDARG && !ptr;
}

bool c11_tex3d(Probe& p, UINT misc) {
    D3D11_TEXTURE3D_DESC td{};
    td.Width = 256;
    td.Height = 256;
    td.Depth = (UINT)(g_payload / (256 * 256 * 4));
    td.MipLevels = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    td.MiscFlags = misc;
    std::vector<Com<ID3D11Texture3D>> v(g_n);
    for (int i = 0; i < g_n; i++) {
        HRESULT hr = g.d11->CreateTexture3D(&td, nullptr, &v[i]);
        if (misc == D3D11_RESOURCE_MISC_SHARED) {
            printf(T_TAG ": rejection payload_mib=%llu hr=0x%08x null=%d\n",
                   (unsigned long long)(g_payload >> 20), (unsigned)hr, !v[i]);
            p.rejected = shared_3d_rejected(hr, v[i].ptr());
            if (!p.rejected)
                p.say(hr_str("expected E_INVALIDARG and null, CreateTexture3D", hr));
            return p.rejected;
        }
        if (unimpl(p, hr))
            return false;
        if (FAILED(hr) || !v[i]) {
            p.say(hr_str("CreateTexture3D", hr));
            return false;
        }
    }
    p.expect((uint64_t)g_n * g_payload, 0, misc != 0);
    p.mark();
    return true;
}

/* == D3D11 export ========================================================= */
/* An export must cost an fd and a POD, never a copy of the payload — including
 * repeated exports of one resource, where a per-handle shadow would show up as
 * per_res x payload. Expected backing is therefore N payloads however many
 * handles are taken. */

/* GetSharedHandle is borrowed. CreateSharedHandle exports are independently
 * owned, even when another export for the same resource fails later. */
bool valid_export(Probe& p, HRESULT hr, HANDLE h, const char* what) {
    if (unimpl(p, hr))
        return false;
    if (FAILED(hr) || !h) {
        p.say(hr_str(what, hr) + (h ? "" : " with a null handle"));
        return false;
    }
    return true;
}

class OwnedHandles {
    Probe& probe;
    std::vector<HANDLE> owned;
    dmn_result (*release)(void*);

public:
    explicit OwnedHandles(Probe& p, dmn_result (*close_fn)(void*) = dmn_shared_handle_close)
        : probe(p), release(close_fn) {}
    OwnedHandles(const OwnedHandles&) = delete;
    OwnedHandles& operator=(const OwnedHandles&) = delete;
    ~OwnedHandles() {
        for (HANDLE h : owned) {
            if (release(h) != DMN_SUCCESS) {
                probe.say("dmn_shared_handle_close failed");
                probe.cleanup_ok = false;
            }
        }
    }
    bool take(HRESULT hr, HANDLE h) {
        if (h)
            owned.push_back(h);
        return valid_export(probe, hr, h, "CreateSharedHandle");
    }
    bool export12(ID3D12DeviceChild* object, HANDLE& h) {
        HRESULT hr = g.d12->CreateSharedHandle(object, nullptr, 0, nullptr, &h);
        return take(hr, h);
    }
};

bool borrowed_handle(Probe& p, ID3D11Texture2D* texture, HANDLE& h) {
    Com<IDXGIResource> r;
    HRESULT hr = texture->QueryInterface(__uuidof(IDXGIResource), (void**)&r);
    if (FAILED(hr) || !r) {
        p.unsupported(hr_str("QueryInterface(IDXGIResource)", hr));
        return false;
    }
    hr = r->GetSharedHandle(&h);
    return valid_export(p, hr, h, "GetSharedHandle");
}

bool c11_export(Probe& p, bool nt, int per_res) {
    std::vector<Com<ID3D11Texture2D>> v(g_n);
    OwnedHandles handles(p);
    D3D11_TEXTURE2D_DESC td = t2d(D3D11_RESOURCE_MISC_SHARED);
    for (int i = 0; i < g_n; i++) {
        const HRESULT created = g.d11->CreateTexture2D(&td, nullptr, &v[i]);
        if (unimpl(p, created) || FAILED(created) || !v[i])
            return false;
        for (int k = 0; k < per_res; k++) {
            HANDLE h = nullptr;
            if (nt) {
                Com<IDXGIResource1> r1;
                HRESULT hr = v[i]->QueryInterface(__uuidof(IDXGIResource1),
                                                  (void**)&r1);
                if (FAILED(hr) || !r1) {
                    p.unsupported(hr_str("QueryInterface(IDXGIResource1)", hr));
                    return false;
                }
                hr = r1->CreateSharedHandle(
                    nullptr,
                    DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
                    nullptr, &h);
                if (!handles.take(hr, h))
                    return false;
            } else if (!borrowed_handle(p, v[i].ptr(), h)) {
                return false;
            }
        }
    }
    p.expect((uint64_t)g_n * g_payload, 0, true);
    p.mark();
    return true;
}

/* == D3D11 import ========================================================= */
/* An open must ALIAS the producer's pages. N producers each opened `opens`
 * times still needs exactly N payloads; a copying import would report
 * N * (1 + opens). */

bool c11_open(Probe& p, int opens, bool via_1) {
    if (via_1 && !g.d11_1) {
        p.unsupported("ID3D11Device1 unavailable");
        return false;
    }
    std::vector<Com<ID3D11Texture2D>> prod(g_n);
    std::vector<Com<ID3D11Texture2D>> opened;
    D3D11_TEXTURE2D_DESC td = t2d(D3D11_RESOURCE_MISC_SHARED);
    for (int i = 0; i < g_n; i++) {
        const HRESULT created = g.d11->CreateTexture2D(&td, nullptr, &prod[i]);
        if (unimpl(p, created) || FAILED(created) || !prod[i])
            return false;
        HANDLE h = nullptr;
        if (!borrowed_handle(p, prod[i].ptr(), h))
            return false;
        for (int k = 0; k < opens; k++) {
            Com<ID3D11Texture2D> o;
            HRESULT hr = via_1
                ? g.d11_1->OpenSharedResource1(h, __uuidof(ID3D11Texture2D),
                                               (void**)&o)
                : g.d11->OpenSharedResource(h, __uuidof(ID3D11Texture2D),
                                            (void**)&o);
            if (unimpl(p, hr))
                return false;
            if (FAILED(hr) || !o)
                return false;
            opened.push_back(o);
        }
    }
    /* Each open re-wraps the producer's object; only the producers are new. */
    p.expect((uint64_t)g_n * g_payload, (uint64_t)g_n * opens * g_payload, true);
    p.mark();
    return true;
}

/* == D3D12 producers ====================================================== */

bool c12_committed(Probe& p, D3D12_HEAP_FLAGS flags, bool texture) {
    std::vector<Com<ID3D12Resource>> v(g_n);
    D3D12_RESOURCE_DESC rd = texture ? tex_desc() : buf_desc(g_payload);
    for (int i = 0; i < g_n; i++) {
        HRESULT hr = committed(D3D12_HEAP_TYPE_DEFAULT, rd, flags, &v[i]);
        if (unimpl(p, hr))
            return false;
        if (FAILED(hr) || !v[i])
            return false;
    }
    p.expect((uint64_t)g_n * g_payload, 0, flags != D3D12_HEAP_FLAG_NONE);
    p.mark();
    if (!texture && touch12_bufs(v, g_payload))
        p.mark_resident();
    return true;
}

/* CreateCommittedResource1/2/3 — same shared create through the up-level
 * device interfaces, which are separate hooks and could diverge. */
bool c12_committed_v(Probe& p, int version, D3D12_HEAP_FLAGS flags) {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd = tex_desc();
    const D3D12_RESOURCE_DESC1 rd1 = desc1_of(rd);
    std::vector<Com<ID3D12Resource>> v(g_n);

    Com<ID3D12Device4> d4;
    Com<ID3D12Device8> d8;
    Com<ID3D12Device10> d10;
    if (version >= 1 && (FAILED(g.d12->QueryInterface(__uuidof(ID3D12Device4), (void**)&d4)) || !d4)) {
        p.unsupported("ID3D12Device4 unavailable");
        return false;
    }
    if (version >= 2 && (FAILED(g.d12->QueryInterface(__uuidof(ID3D12Device8), (void**)&d8)) || !d8)) {
        p.unsupported("ID3D12Device8 unavailable");
        return false;
    }
    if (version >= 3 && (FAILED(g.d12->QueryInterface(__uuidof(ID3D12Device10), (void**)&d10)) || !d10)) {
        p.unsupported("ID3D12Device10 unavailable");
        return false;
    }

    for (int i = 0; i < g_n; i++) {
        HRESULT hr = E_NOTIMPL;
        if (version == 1)
            hr = d4->CreateCommittedResource1(&hp, flags, &rd,
                                              D3D12_RESOURCE_STATE_COMMON,
                                              nullptr, nullptr,
                                              __uuidof(ID3D12Resource),
                                              (void**)&v[i]);
        else if (version == 2)
            hr = d8->CreateCommittedResource2(&hp, flags, &rd1,
                                              D3D12_RESOURCE_STATE_COMMON,
                                              nullptr, nullptr,
                                              __uuidof(ID3D12Resource),
                                              (void**)&v[i]);
        else
            hr = d10->CreateCommittedResource3(&hp, flags, &rd1, kLayoutCommon,
                                               nullptr, nullptr, 0, nullptr,
                                               __uuidof(ID3D12Resource),
                                               (void**)&v[i]);
        if (unimpl(p, hr))
            return false;
        if (FAILED(hr) || !v[i])
            return false;
    }
    p.expect((uint64_t)g_n * g_payload, 0, flags != D3D12_HEAP_FLAG_NONE);
    p.mark();
    return true;
}

/* The prime suspect. A placed resource's memory is supposed to come OUT of the
 * heap the app already paid for, so N heaps each holding one placed resource
 * must cost N payloads whether or not the heap is shared. If the shared path
 * substitutes a fresh shm-backed buffer instead of using the heap's own bytes,
 * both are live and the app pays twice for one resource. */
bool c12_heap_placed(Probe& p, D3D12_HEAP_FLAGS flags, bool texture,
                     int heap_version, int placed_version) {
    std::vector<Com<ID3D12Heap>> heaps(g_n);
    std::vector<Com<ID3D12Resource>> res(g_n);

    Com<ID3D12Device4> d4;
    Com<ID3D12Device8> d8;
    Com<ID3D12Device10> d10;
    if (heap_version >= 1 &&
        (FAILED(g.d12->QueryInterface(__uuidof(ID3D12Device4), (void**)&d4)) || !d4)) {
        p.unsupported("ID3D12Device4 unavailable");
        return false;
    }
    if (placed_version >= 1 &&
        (FAILED(g.d12->QueryInterface(__uuidof(ID3D12Device8), (void**)&d8)) || !d8)) {
        p.unsupported("ID3D12Device8 unavailable");
        return false;
    }
    if (placed_version >= 2 &&
        (FAILED(g.d12->QueryInterface(__uuidof(ID3D12Device10), (void**)&d10)) || !d10)) {
        p.unsupported("ID3D12Device10 unavailable");
        return false;
    }

    /* A texture needs MORE heap than its logical bytes — tiling and placement
     * alignment push a 64 MiB render target over a 64 MiB heap, which is
     * E_INVALIDARG and reads exactly like "the framework refuses placed
     * textures". It does not: the same texture places fine in a 128 MiB heap.
     * Give textures room, and measure against the heap the app asked for
     * rather than the resource's logical size, so a correct implementation
     * still reads 1.0 either way. */
    const uint64_t heap_size = texture ? g_payload * 2 : g_payload;
    D3D12_HEAP_DESC hd{};
    hd.SizeInBytes = heap_size;
    hd.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
    hd.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    /* ALLOW_ALL_BUFFERS_AND_TEXTURES (0) for textures: the ALLOW_ONLY_* tiers
     * are what a heap-tier-1 device needs, and restricting the heap is a second
     * reason a placed create can be refused — not what this is measuring. */
    hd.Flags = flags | (texture ? D3D12_HEAP_FLAG_ALLOW_ALL_BUFFERS_AND_TEXTURES
                                : D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS);
    D3D12_RESOURCE_DESC rd = texture ? tex_desc() : buf_desc(g_payload);
    const D3D12_RESOURCE_DESC1 rd1 = desc1_of(rd);

    for (int i = 0; i < g_n; i++) {
        HRESULT hr = heap_version >= 1
            ? d4->CreateHeap1(&hd, nullptr, __uuidof(ID3D12Heap), (void**)&heaps[i])
            : g.d12->CreateHeap(&hd, __uuidof(ID3D12Heap), (void**)&heaps[i]);
        if (unimpl(p, hr))
            return false;
        if (FAILED(hr) || !heaps[i])
            return false;

        if (placed_version == 1)
            hr = d8->CreatePlacedResource1(heaps[i].ptr(), 0, &rd1,
                                           D3D12_RESOURCE_STATE_COMMON, nullptr,
                                           __uuidof(ID3D12Resource),
                                           (void**)&res[i]);
        else if (placed_version == 2)
            hr = d10->CreatePlacedResource2(heaps[i].ptr(), 0, &rd1,
                                            kLayoutCommon, nullptr,
                                            0, nullptr, __uuidof(ID3D12Resource),
                                            (void**)&res[i]);
        else
            hr = g.d12->CreatePlacedResource(heaps[i].ptr(), 0, &rd,
                                             D3D12_RESOURCE_STATE_COMMON, nullptr,
                                             __uuidof(ID3D12Resource),
                                             (void**)&res[i]);
        if (unimpl(p, hr))
            return false;
        if (FAILED(hr) || !res[i]) {
            p.say(hr_str(texture ? "CreatePlacedResource(texture)"
                                 : "CreatePlacedResource(buffer)", hr));
            return false;
        }
    }
    p.expect((uint64_t)g_n * heap_size, 0, flags != D3D12_HEAP_FLAG_NONE);
    p.mark();
    if (!texture && touch12_bufs(res, g_payload))
        p.mark_resident();
    return true;
}

/* D3D12's whole point for placed resources: two resources placed at the same
 * heap offset ALIAS — same bytes, and the app aliases them deliberately to
 * reuse memory. `dup` buffers are placed at offset 0 of each heap, so a correct
 * implementation shows N shm objects (one per heap) no matter how large `dup`
 * is. A fresh backing per placed create shows N*dup, which is unbounded
 * RESIDENT memory as soon as the app writes them, and is what the COPIES
 * verdict flags. */
bool c12_heap_alias(Probe& p, int dup) {
    std::vector<Com<ID3D12Heap>> heaps(g_n);
    std::vector<Com<ID3D12Resource>> res;
    D3D12_HEAP_DESC hd{};
    hd.SizeInBytes = g_payload;
    hd.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
    hd.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    hd.Flags = D3D12_HEAP_FLAG_SHARED | D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
    D3D12_RESOURCE_DESC rd = buf_desc(g_payload);
    for (int i = 0; i < g_n; i++) {
        HRESULT hr = g.d12->CreateHeap(&hd, __uuidof(ID3D12Heap), (void**)&heaps[i]);
        if (unimpl(p, hr))
            return false;
        if (FAILED(hr) || !heaps[i])
            return false;
        for (int k = 0; k < dup; k++) {
            Com<ID3D12Resource> r;
            hr = g.d12->CreatePlacedResource(heaps[i].ptr(), 0, &rd,
                                             D3D12_RESOURCE_STATE_COMMON, nullptr,
                                             __uuidof(ID3D12Resource), (void**)&r);
            if (unimpl(p, hr))
                return false;
            if (FAILED(hr) || !r) {
                p.say(hr_str("CreatePlacedResource(alias)", hr));
                return false;
            }
            res.push_back(r);
        }
    }
    /* dup placements of one heap offset are the SAME bytes, so all but the
     * first are re-wraps — if the implementation aliases at all. */
    p.expect((uint64_t)g_n * g_payload,
             (uint64_t)g_n * (dup - 1) * g_payload, true);
    p.mark();
    if (touch12_bufs(res, g_payload))
        p.mark_resident();
    return true;
}

/* A shared heap with NOTHING placed in it: isolates the heap's own allocation
 * from the placed resource's, so the doubling can be attributed to one or the
 * other rather than to the pair. */
bool c12_heap_only(Probe& p, D3D12_HEAP_FLAGS flags) {
    std::vector<Com<ID3D12Heap>> heaps(g_n);
    D3D12_HEAP_DESC hd{};
    hd.SizeInBytes = g_payload;
    hd.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
    hd.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    hd.Flags = flags | D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
    for (int i = 0; i < g_n; i++) {
        HRESULT hr = g.d12->CreateHeap(&hd, __uuidof(ID3D12Heap), (void**)&heaps[i]);
        if (unimpl(p, hr))
            return false;
        if (FAILED(hr) || !heaps[i])
            return false;
    }
    p.expect((uint64_t)g_n * g_payload, 0, flags != D3D12_HEAP_FLAG_NONE);
    p.mark();
    return true;
}

/* == D3D12 export / import ================================================ */

bool c12_export(Probe& p, int per_res) {
    std::vector<Com<ID3D12Resource>> v(g_n);
    OwnedHandles handles(p);
    D3D12_RESOURCE_DESC rd = buf_desc(g_payload);
    for (int i = 0; i < g_n; i++) {
        const HRESULT created = committed(D3D12_HEAP_TYPE_DEFAULT, rd,
                                          D3D12_HEAP_FLAG_SHARED, &v[i]);
        if (unimpl(p, created) || FAILED(created) || !v[i])
            return false;
        for (int k = 0; k < per_res; k++) {
            HANDLE h = nullptr;
            if (!handles.export12(v[i].ptr(), h))
                return false;
        }
    }
    p.expect((uint64_t)g_n * g_payload, 0, true);
    p.mark();
    if (touch12_bufs(v, g_payload))
        p.mark_resident();
    return true;
}

bool c12_open(Probe& p, int opens) {
    std::vector<Com<ID3D12Resource>> prod(g_n), opened;
    OwnedHandles handles(p);
    D3D12_RESOURCE_DESC rd = buf_desc(g_payload);
    for (int i = 0; i < g_n; i++) {
        const HRESULT created = committed(D3D12_HEAP_TYPE_DEFAULT, rd,
                                          D3D12_HEAP_FLAG_SHARED, &prod[i]);
        if (unimpl(p, created) || FAILED(created) || !prod[i])
            return false;
        HANDLE h = nullptr;
        if (!handles.export12(prod[i].ptr(), h))
            return false;
        for (int k = 0; k < opens; k++) {
            Com<ID3D12Resource> o;
            HRESULT hr = g.d12->OpenSharedHandle(h, __uuidof(ID3D12Resource),
                                                 (void**)&o);
            if (unimpl(p, hr))
                return false;
            if (FAILED(hr) || !o)
                return false;
            opened.push_back(o);
        }
    }
    p.expect((uint64_t)g_n * g_payload, (uint64_t)g_n * opens * g_payload, true);
    p.mark();
    /* Touch through the OPENED views: if an import copied instead of aliasing,
     * the duplicate pages become resident here. */
    if (touch12_bufs(opened, g_payload))
        p.mark_resident();
    return true;
}

bool c_xapi_11_to_12(Probe& p) {
    std::vector<Com<ID3D11Texture2D>> prod(g_n);
    std::vector<Com<ID3D12Resource>> opened(g_n);
    D3D11_TEXTURE2D_DESC td = t2d(D3D11_RESOURCE_MISC_SHARED);
    for (int i = 0; i < g_n; i++) {
        const HRESULT created = g.d11->CreateTexture2D(&td, nullptr, &prod[i]);
        if (unimpl(p, created) || FAILED(created) || !prod[i])
            return false;
        HANDLE h = nullptr;
        if (!borrowed_handle(p, prod[i].ptr(), h))
            return false;
        HRESULT hr = g.d12->OpenSharedHandle(h, __uuidof(ID3D12Resource),
                                             (void**)&opened[i]);
        if (unimpl(p, hr))
            return false;
        if (FAILED(hr) || !opened[i]) {
            p.say("D3D12 could not open the D3D11 handle");
            return false;
        }
    }
    /* No residency touch: the opened resources are TEXTURES, and the copy
     * helper here writes buffers. */
    p.expect((uint64_t)g_n * g_payload, (uint64_t)g_n * g_payload, true);
    p.mark();
    return true;
}

bool c_xapi_12_to_11(Probe& p) {
    std::vector<Com<ID3D12Resource>> prod(g_n);
    std::vector<Com<ID3D11Texture2D>> opened(g_n);
    OwnedHandles handles(p);
    D3D12_RESOURCE_DESC rd = tex_desc();
    for (int i = 0; i < g_n; i++) {
        const HRESULT created = committed(D3D12_HEAP_TYPE_DEFAULT, rd,
                                          D3D12_HEAP_FLAG_SHARED, &prod[i]);
        if (unimpl(p, created) || FAILED(created) || !prod[i])
            return false;
        HANDLE h = nullptr;
        if (!handles.export12(prod[i].ptr(), h))
            return false;
        HRESULT hr = g.d11->OpenSharedResource(h, __uuidof(ID3D11Texture2D),
                                               (void**)&opened[i]);
        if (unimpl(p, hr))
            return false;
        if (FAILED(hr) || !opened[i]) {
            p.say("D3D11 could not open the D3D12 handle");
            return false;
        }
    }
    p.expect((uint64_t)g_n * g_payload, (uint64_t)g_n * g_payload, true);
    p.mark();
    return true;
}

/* The Neptune import path: the caller already owns the pages, so an imported
 * heap — with or without a buffer placed over it — should cost nothing beyond
 * the caller's own payload.
 *
 * `place` splits the two halves apart, the same way "CreateHeap only" does for
 * the native path: with place=false nothing is placed, so whatever the import
 * costs is the heap reservation alone. Neither half declares a re-wrap: the
 * placed buffer maps the CALLER's fd (counted once by the census), and any
 * heap reservation D3DMetal makes is separate memory of its own. */
bool c_heap_import(Probe& p, bool place) {
    std::vector<int> fds;
    std::vector<Com<ID3D12Heap>> heaps;
    std::vector<Com<ID3D12Resource>> res;
    const GUID iid_heap = __uuidof(ID3D12Heap);
    bool ok = true;

    for (int i = 0; i < g_n && ok; i++) {
        const int fd = dmn_share_anon_file((size_t)g_payload);
        if (fd < 0) {
            ok = false;
            break;
        }
        fds.push_back(fd);
        Com<ID3D12Heap> heap;
        HRESULT hr = (HRESULT)dmn_open_existing_heap_from_fd(
            g.d12.ptr(), fd, 0, g_payload, D3D12_HEAP_TYPE_DEFAULT,
            D3D12_HEAP_FLAG_NONE, &iid_heap, (void**)&heap);
        if (unimpl(p, hr) || FAILED(hr) || !heap) {
            p.say(hr_str("dmn_open_existing_heap_from_fd", hr));
            ok = false;
            break;
        }
        heaps.push_back(heap);

        if (!place)
            continue;
        D3D12_RESOURCE_DESC rd = buf_desc(g_payload);
        Com<ID3D12Resource> r;
        hr = g.d12->CreatePlacedResource(heap.ptr(), 0, &rd,
                                         D3D12_RESOURCE_STATE_COMMON, nullptr,
                                         __uuidof(ID3D12Resource), (void**)&r);
        if (unimpl(p, hr) || FAILED(hr) || !r) {
            p.say(hr_str("CreatePlacedResource on the imported heap", hr));
            ok = false;
            break;
        }
        res.push_back(r);
    }
    if (ok) {
        p.expect((uint64_t)g_n * g_payload, 0, true);
        p.mark();
        if (place && touch12_bufs(res, g_payload))
            p.mark_resident();
    }
    res.clear();
    heaps.clear();
    for (int fd : fds) {
        if (close(fd) != 0) {
            p.say("closing imported heap fd failed");
            p.cleanup_ok = false;
        }
    }
    return ok;
}

/* == Fences =============================================================== */
/* A fence's own payload is one page, so there is no ratio to take — these hold
 * N of them and report the absolute cost, which is where a per-fence shadow
 * buffer or a leaked helper allocation shows up. */

bool c12_fence(Probe& p, bool shared, bool export_handle) {
    std::vector<Com<ID3D12Fence>> v(g_n);
    OwnedHandles handles(p);
    for (int i = 0; i < g_n; i++) {
        HRESULT hr = g.d12->CreateFence(0, shared ? D3D12_FENCE_FLAG_SHARED
                                                  : D3D12_FENCE_FLAG_NONE,
                                        __uuidof(ID3D12Fence), (void**)&v[i]);
        if (unimpl(p, hr))
            return false;
        if (FAILED(hr) || !v[i])
            return false;
        if (export_handle) {
            HANDLE h = nullptr;
            if (!handles.export12(v[i].ptr(), h))
                return false;
        }
    }
    p.expect((uint64_t)g_n * 16384, 0, shared);
    p.mark();
    return true;
}

bool c11_fence(Probe& p, bool shared) {
    if (!g.d11_5) {
        p.unsupported("ID3D11Device5 unavailable");
        return false;
    }
    std::vector<Com<ID3D11Fence>> v(g_n);
    for (int i = 0; i < g_n; i++) {
        HRESULT hr = g.d11_5->CreateFence(0, shared ? D3D11_FENCE_FLAG_SHARED
                                                    : D3D11_FENCE_FLAG_NONE,
                                          __uuidof(ID3D11Fence), (void**)&v[i]);
        if (unimpl(p, hr))
            return false;
        if (FAILED(hr) || !v[i])
            return false;
    }
    p.expect((uint64_t)g_n * 16384, 0, shared);
    p.mark();
    return true;
}

/* == Reporting ============================================================ */

const char* verdict_of(const Row& r) {
    if (r.copies)
        return "COPIES";
    if (r.missing_shm)
        return "UNSHARED";
    switch (r.residency) {
    case Residency::Deferred: return "deferred";
    case Residency::Blocked:  return "blocked";
    case Residency::Failed:   return "MEASURE-FAIL";
    case Residency::Rejected: return "expected-rejection";
    case Residency::Untouched: return r.marked ? "untouched" : "MEASURE-FAIL";
    case Residency::Measured: break;
    }
    if (!r.marked || !r.expected || r.resident <= 0)
        return "MEASURE-FAIL";
    if (!r.wants_shm)
        return r.rslope >= g_max_resident ? "pool" : "ok";
    /* A host-wide spike alone cannot establish a doubling. Require the
     * original reservation corroboration as well as the resident threshold. */
    if (r.rslope >= g_max_resident)
        return r.slope >= g_max_resident ? "RAM-DOUBLE" : "noisy";
    return r.slope >= g_max_ratio ? "reserve2x" : "ok";
}

bool baseline_workload() {
    return !g_scaled && g_n == 16 && g_payload == (64ull << 20) &&
           g_max_ratio == 1.75 && g_max_resident == 1.60;
}

/* Validate the table against the actual registry. The offline checker also
 * has an independent list of the exact API/case pairs in the baseline. */
bool complete_table() {
    if (g_rows.size() != g_cases.size())
        return false;
    for (size_t i = 0; i < g_cases.size(); ++i) {
        const CaseDef& c = g_cases[i];
        const Row& r = g_rows[i];
        const Residency expected = c.negative_control() ? Residency::Rejected :
                                   c.needs_resident ? Residency::Measured : Residency::Untouched;
        if (r.group != c.group || r.name != c.name || r.residency != expected ||
            r.marked == c.negative_control())
            return false;
    }
    return true;
}

int report() {
    printf("\n" T_TAG ": ==== bytes of backing per path ====\n");
    printf(T_TAG ": device %s, %d x %.0f MiB held per case\n",
           dmn_test_metal_device_name(), g_n, mib((int64_t)g_payload));
    printf(T_TAG ": rsvd = reservation slope over two payloads, "
           "res = resident bytes per payload byte\n");
    printf(T_TAG ": %-8s %-34s %8s %8s %5s %5s %4s  %s\n", "group", "case",
           "residMB", "shmobjMB", "rsvd", "res", "#obj", "verdict");
    int findings = 0, measured = 0, deferred = 0, failed = 0, blocked = 0;
    for (const Row& r : g_rows) {
        const char* v = verdict_of(r);
        measured += r.residency == Residency::Measured;
        deferred += !strcmp(v, "deferred");
        failed += !strcmp(v, "MEASURE-FAIL");
        blocked += !strcmp(v, "blocked");
        findings += !strcmp(v, "RAM-DOUBLE") || !strcmp(v, "COPIES") ||
                    !strcmp(v, "UNSHARED");
        char rs[32] = "-", rr[32] = "-";
        if (r.marked && r.group != "fence")
            snprintf(rs, sizeof rs, "%.2f", r.slope);
        if (r.residency == Residency::Measured)
            snprintf(rr, sizeof rr, "%.2f", r.rslope);
        printf(T_TAG ": %-8s %-34s %+8.0f %+8.0f %5s %5s %4d  %s%s%s\n",
               r.group.c_str(), r.name.c_str(), mib(r.resident),
               mib(r.shm_obj), rs, rr, r.shm_objs, v,
               r.note.empty() ? "" : " — ", r.note.c_str());
    }
    printf(T_TAG ": residency measured=%d deferred=%d failed=%d blocked=%d\n",
           measured, deferred, failed, blocked);
    if (fflush(stdout) != 0 || ferror(stdout))
        return 1;
    if (failed || findings) {
        fprintf(stderr, T_TAG ": FAIL — %d measurement failure(s), %d backing or aliasing failure(s)\n",
                failed, findings);
        return 1;
    }
    if (blocked) {
        fprintf(stderr, T_TAG ": BLOCKED — %d unsupported path(s)\n", blocked);
        return 2;
    }
    if (deferred)
        return incomplete("host memory pressure deferred measurements");
    if (!baseline_workload() || g_report || !g_only.empty())
        return incomplete("scaled, filtered, nonstandard or report-only workload");
    if (measured != 16 || !complete_table()) {
        fprintf(stderr, T_TAG ": FAIL — incomplete or inconsistent case evidence\n");
        return 1;
    }
    return 0;
}

void register_cases() {
    using D = D3D12_HEAP_FLAGS;
    constexpr D kNone = D3D12_HEAP_FLAG_NONE, kShared = D3D12_HEAP_FLAG_SHARED;

    run_case("d3d11", "CreateTexture2D (control)",
             [](Probe& p) { return c11_tex(p, 0); }, true);
    run_case("d3d11", "CreateTexture2D SHARED",
             [](Probe& p) { return c11_tex(p, D3D11_RESOURCE_MISC_SHARED); }, true);
    run_case("d3d11", "CreateTexture2D KEYEDMUTEX", [](Probe& p) {
        return c11_tex(p, D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX);
    }, true);
    run_case("d3d11", "CreateTexture2D1 SHARED", c11_tex1);
    run_case("d3d11", "CreateBuffer (control)",
             [](Probe& p) { return c11_buf(p, 0); });
    run_case("d3d11", "CreateBuffer SHARED",
             [](Probe& p) { return c11_buf(p, D3D11_RESOURCE_MISC_SHARED); });
    run_case("d3d11", "CreateTexture3D (control)",
             [](Probe& p) { return c11_tex3d(p, 0); });
    run_case("d3d11", "CreateTexture3D SHARED", [](Probe& p) {
        return c11_tex3d(p, D3D11_RESOURCE_MISC_SHARED);
    });
    run_case("d3d11", "GetSharedHandle x1",
             [](Probe& p) { return c11_export(p, false, 1); });
    run_case("d3d11", "CreateSharedHandle x1",
             [](Probe& p) { return c11_export(p, true, 1); });
    run_case("d3d11", "CreateSharedHandle x4",
             [](Probe& p) { return c11_export(p, true, 4); });
    run_case("d3d11", "OpenSharedResource x1",
             [](Probe& p) { return c11_open(p, 1, false); });
    run_case("d3d11", "OpenSharedResource x4",
             [](Probe& p) { return c11_open(p, 4, false); });
    run_case("d3d11", "OpenSharedResource1 x1",
             [](Probe& p) { return c11_open(p, 1, true); });

    run_case("d3d12", "CreateCommittedResource buf (ctl)",
             [](Probe& p) { return c12_committed(p, kNone, false); }, true);
    run_case("d3d12", "CreateCommittedResource buf SHARED",
             [](Probe& p) { return c12_committed(p, kShared, false); }, true);
    run_case("d3d12", "CreateCommittedResource tex (ctl)",
             [](Probe& p) { return c12_committed(p, kNone, true); });
    run_case("d3d12", "CreateCommittedResource tex SHARED",
             [](Probe& p) { return c12_committed(p, kShared, true); });
    run_case("d3d12", "CreateCommittedResource1 SHARED",
             [](Probe& p) { return c12_committed_v(p, 1, kShared); });
    run_case("d3d12", "CreateCommittedResource2 SHARED",
             [](Probe& p) { return c12_committed_v(p, 2, kShared); });
    run_case("d3d12", "CreateCommittedResource3 SHARED",
             [](Probe& p) { return c12_committed_v(p, 3, kShared); });
    run_case("d3d12", "CreateHeap only (control)",
             [](Probe& p) { return c12_heap_only(p, kNone); });
    run_case("d3d12", "CreateHeap only SHARED",
             [](Probe& p) { return c12_heap_only(p, kShared); });
    run_case("d3d12", "CreateHeap +placed buf (control)",
             [](Probe& p) { return c12_heap_placed(p, kNone, false, 0, 0); }, true);
    run_case("d3d12", "CreateHeap +placed buf SHARED",
             [](Probe& p) { return c12_heap_placed(p, kShared, false, 0, 0); }, true);
    run_case("d3d12", "CreateHeap +placed tex (control)",
             [](Probe& p) { return c12_heap_placed(p, kNone, true, 0, 0); });
    run_case("d3d12", "CreateHeap +placed tex SHARED",
             [](Probe& p) { return c12_heap_placed(p, kShared, true, 0, 0); });
    run_case("d3d12", "CreateHeap1 +placed buf SHARED",
             [](Probe& p) { return c12_heap_placed(p, kShared, false, 1, 0); }, true);
    run_case("d3d12", "CreatePlacedResource1 SHARED",
             [](Probe& p) { return c12_heap_placed(p, kShared, false, 0, 1); }, true);
    run_case("d3d12", "CreatePlacedResource2 SHARED",
             [](Probe& p) { return c12_heap_placed(p, kShared, false, 0, 2); }, true);
    run_case("d3d12", "placed x4 same offset (alias)",
             [](Probe& p) { return c12_heap_alias(p, 4); }, true);
    run_case("d3d12", "CreateSharedHandle x1",
             [](Probe& p) { return c12_export(p, 1); }, true);
    run_case("d3d12", "CreateSharedHandle x4",
             [](Probe& p) { return c12_export(p, 4); }, true);
    run_case("d3d12", "OpenSharedHandle x1",
             [](Probe& p) { return c12_open(p, 1); }, true);
    run_case("d3d12", "OpenSharedHandle x4",
             [](Probe& p) { return c12_open(p, 4); }, true);

    run_case("xapi", "d3d11 tex -> d3d12 open", c_xapi_11_to_12);
    run_case("xapi", "d3d12 tex -> d3d11 open", c_xapi_12_to_11);

    run_case("import", "heap_from_fd only",
             [](Probe& p) { return c_heap_import(p, false); });
    run_case("import", "heap_from_fd +placed buf",
             [](Probe& p) { return c_heap_import(p, true); }, true);

    run_case("fence", "d3d12 CreateFence (control)",
             [](Probe& p) { return c12_fence(p, false, false); });
    run_case("fence", "d3d12 CreateFence SHARED",
             [](Probe& p) { return c12_fence(p, true, false); });
    run_case("fence", "d3d12 CreateFence SHARED +export",
             [](Probe& p) { return c12_fence(p, true, true); });
    run_case("fence", "d3d11 CreateFence (control)",
             [](Probe& p) { return c11_fence(p, false); });
    run_case("fence", "d3d11 CreateFence SHARED",
             [](Probe& p) { return c11_fence(p, true); });
}

bool valid_registry() {
    std::set<std::pair<std::string, std::string>> ids;
    unsigned resident = 0, rejected = 0;
    for (const CaseDef& c : g_cases) {
        if (!ids.emplace(c.group, c.name).second || (c.negative_control() && c.needs_resident))
            return false;
        resident += c.needs_resident;
        rejected += c.negative_control();
    }
    return ids.size() == 44 && resident == 16 && rejected == 1;
}

int initialize() {
    if (dmn_init(nullptr) != DMN_SUCCESS) {
        fprintf(stderr, T_TAG ": dmn_init FAILED\n");
        return 1;
    }
    if (FAILED(make_d3d11_device(g.d11, g.ctx11, D3D11_CREATE_DEVICE_BGRA_SUPPORT)) ||
        !g.d11 || !g.ctx11) {
        fprintf(stderr, T_TAG ": D3D11CreateDevice FAILED\n");
        return 1;
    }
    g.d11->QueryInterface(__uuidof(ID3D11Device1), (void**)&g.d11_1);
    g.d11->QueryInterface(__uuidof(ID3D11Device3), (void**)&g.d11_3);
    g.d11->QueryInterface(__uuidof(ID3D11Device5), (void**)&g.d11_5);
    if (FAILED(make_d3d12_device(g.d12)) || !g.d12) {
        fprintf(stderr, T_TAG ": D3D12CreateDevice FAILED\n");
        return 1;
    }
    if (FAILED(make_d3d12_queue(g.d12.ptr(), g.q12)) || !g.q12 ||
        FAILED(g.d12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                             __uuidof(ID3D12CommandAllocator),
                                             (void**)&g.alloc12)) || !g.alloc12 ||
        FAILED(g.d12->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                        g.alloc12.ptr(), nullptr,
                                        __uuidof(ID3D12GraphicsCommandList),
                                        (void**)&g.list12)) || !g.list12 ||
        FAILED(g.d12->CreateFence(0, D3D12_FENCE_FLAG_NONE,
                                  __uuidof(ID3D12Fence), (void**)&g.fence12)) || !g.fence12 ||
        FAILED(g.list12->Close())) {
        fprintf(stderr, T_TAG ": D3D12 submission setup FAILED\n");
        return 1;
    }
    if (!warm_copy_source()) {
        fprintf(stderr, T_TAG ": D3D12 upload warmup FAILED\n");
        return 1;
    }
    return 0;
}

int run_resident(const CaseDef& c) {
    g_do_touch = true;
    Probe p;
    p.base_shm = shm_census();
    p.base = metal_alloc();
    if (!settle_host(p.base_host)) {
        fprintf(stderr, T_TAG ": %s/%s host baseline unavailable or unsettled\n",
                c.group.c_str(), c.name.c_str());
        return 1;
    }
    if (int rc = guard(p.base_host, "resident", c.id()))
        return rc;
    const bool ran = c.fn(p);
    if (!ran || !p.cleanup_ok || !p.marked || !p.touched || p.resident <= 0 || !p.expected ||
        p.missing_shm() || p.copies(g_payload)) {
        fprintf(stderr, T_TAG ": %s/%s did not measure residency: %s\n",
                c.group.c_str(), c.name.c_str(),
                p.note.empty() ? "creation, backing or GPU completion failed" : p.note.c_str());
        return p.blocked && p.cleanup_ok ? 2 : 1;
    }
    if (printf("%s%lld\n", kResidentPrefix, (long long)p.resident) < 0)
        return 1;
    return fflush(stdout) == 0 && !ferror(stdout) ? 0 : 1;
}

bool read_options() {
    auto integer = [](const char* name, int& value) {
        const char* text = getenv(name);
        if (!text)
            return true;
        const char* end = text + strlen(text);
        const auto parsed = std::from_chars(text, end, value);
        return parsed.ec == std::errc{} && parsed.ptr == end;
    };
    auto threshold = [](const char* name, double& value) {
        const char* text = getenv(name);
        if (!text)
            return true;
        char* end = nullptr;
        value = strtod(text, &end);
        return !*end && std::isfinite(value) && value > 1.0;
    };
    int mb = 64;
    if (!integer("DMN_FP_MB", mb) || mb < 4 || mb > 2047 ||
        !integer("DMN_FP_N", g_n) || g_n < 2 ||
        !threshold("DMN_FP_MAX", g_max_ratio) ||
        !threshold("DMN_FP_MAX_RESIDENT", g_max_resident))
        return false;
    g_payload = (uint64_t)mb << 20;
    if (const char* e = getenv("DMN_FP_ONLY"))
        g_only = e;
    g_report = getenv("DMN_FP_REPORT") != nullptr;
    return true;
}

#include "shared_footprint_controls.h"

} /* namespace */

int main(int argc, char** argv) {
    register_cases();
    EXPECT(valid_registry(), "invalid footprint registration");
    if (argc == 2 && !strcmp(argv[1], "--self-test"))
        return self_test();
    const bool internal = argc == 2 && !strcmp(argv[1], "--resident-child");
    const char* name = getenv("DMN_FP_CASE");
    EXPECT(argc == 1 || (internal && name), "invalid footprint arguments");
    EXPECT(read_options(), "invalid footprint workload or thresholds");
    const CaseDef* child = name ? resident_case(getenv("DMN_FP_GROUP"), name) : nullptr;
    EXPECT(!name || (child && child->needs_resident), "expected a unique GPU-touch case");
    const Identity id = child ? child->id() : Identity{};
    if (!internal) {
        printf(T_TAG ": workload n=%d payload_mib=%llu max=%.2f max_resident=%.2f\n",
               g_n, (unsigned long long)(g_payload >> 20), g_max_ratio, g_max_resident);
        if (child && getenv("MESON_TEST_ITERATION"))
            return incomplete("standalone resident selection in registered test");
        if (int rc = preflight(id))
            return rc;
    }
    if (int rc = guard(sample_memory(), "before-init", id))
        return rc;
    if (int rc = initialize())
        return rc;
    if (int rc = guard(sample_memory(), "after-init", id))
        return rc;
    if (child) {
        if (!internal && (!baseline_workload() || g_report || !g_only.empty()))
            return incomplete("nonstandard standalone workload");
        return run_resident(*child);
    }
    for (const CaseDef& c : g_cases) {
        if (g_only.empty() || c.group.find(g_only) != std::string::npos ||
            c.name.find(g_only) != std::string::npos)
            measure_case(c);
    }
    const int rc = report();
    if (!rc) {
        T_PASS();
        if (fflush(stdout) != 0 || ferror(stdout))
            return 1;
    }
    return rc;
}
