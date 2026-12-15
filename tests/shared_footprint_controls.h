/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * CPU-only controls for shared-footprint-test --self-test. Included after the
 * case harness so these exercise the same selectors, gates and cleanup paths.
 */

#pragma once

int sampling_controls() {
    constexpr uint64_t mib = 1ull << 20;
    const HostMemory base{1024 * mib, 4096 * mib, 100, 50};
    HostBaseline baseline{base};
    EXPECT(!baseline.observe(base) && !baseline.observe(base) && !baseline.observe(base),
           "cached snapshots settled the baseline");
    HostMemory fresh = base;
    ++fresh.faults;
    EXPECT(!baseline.observe(fresh), "baseline settled too soon");
    fresh.used += 32 * mib;
    ++fresh.faults;
    EXPECT(!baseline.observe(fresh) && !baseline.stable, "baseline ignored a large change");
    for (unsigned i = 1; i <= 3; ++i) {
        ++fresh.zero_fill;
        EXPECT(baseline.observe(fresh) == (i == 3), "fresh baseline samples miscounted");
    }

    /* Replay the observed false zero, then a repeated positive snapshot,
     * followed by a late increase that must restart the stability check. */
    ResidentPeak peak{base};
    for (int i = 0; i < 3; ++i)
        EXPECT(!peak.observe(base), "unchanged snapshot counted as a measurement");
    fresh = base;
    fresh.used += 960 * mib;
    ++fresh.faults;
    EXPECT(!peak.observe(fresh) && peak.peak == 960 * mib, "delayed rise missed");
    for (int i = 0; i < 3; ++i)
        EXPECT(!peak.observe(fresh), "cached positive snapshot counted as stable");
    ++fresh.zero_fill;
    EXPECT(!peak.observe(fresh) && peak.stable == 1, "zero-fill change missed");
    fresh.used += 64 * mib;
    ++fresh.faults;
    EXPECT(!peak.observe(fresh) && !peak.stable, "late rise did not restart sampling");
    for (unsigned i = 1; i <= 3; ++i) {
        ++fresh.faults;
        EXPECT(peak.observe(fresh) == (i == 3), "wrong plateau length");
    }
    EXPECT(peak.peak == 1024 * mib && peak.repeats == 6, "wrong peak or repeat count");

    ResidentPeak flat{base}, rising{base};
    for (unsigned i = 1; i <= 32; ++i) {
        fresh = base;
        fresh.faults += i;
        EXPECT(!flat.observe(fresh), "fresh but zero reading accepted");
        fresh.used += i * 16 * mib;
        EXPECT(!rising.observe(fresh), "unsettled measurement accepted");
    }
    return 0;
}

int self_test() {
    if (sampling_controls())
        return 1;
    int resident = 0, negative = 0;
    for (const CaseDef& c : g_cases) {
        EXPECT(resident_case(c.group.c_str(), c.name.c_str()) == &c,
               "duplicate group and case");
        resident += c.needs_resident;
        negative += c.negative_control();
    }
    EXPECT(g_cases.size() == 44 && resident == 16 && negative == 1,
           "footprint case counts");
    for (const char* name : {"CreateSharedHandle x1", "CreateSharedHandle x4"}) {
        const auto* a = resident_case("d3d11", name);
        const auto* b = resident_case("d3d12", name);
        EXPECT(a && !a->needs_resident && b && b->needs_resident,
               "wrong export selected");
        EXPECT(!resident_case(nullptr, name), "ambiguous export accepted");
    }
    EXPECT(resident_case(nullptr, "heap_from_fd +placed buf"), "unique case rejected");
    EXPECT(!resident_case("d3d12", "unknown"), "unknown case accepted");
    g_cases.push_back(g_cases.front());
    EXPECT(!resident_case(g_cases.front().group.c_str(), g_cases.front().name.c_str()),
           "duplicate identity accepted");
    g_cases.pop_back();

    int64_t bytes = -1;
    for (const char* bad : {"", "RESIDENT_BYTES ", "RESIDENT_BYTES 1",
                            "RESIDENT_BYTES 0\n", "RESIDENT_BYTES 000\n",
                            "RESIDENT_BYTES -1\n", "RESIDENT_BYTES +1\n",
                            "RESIDENT_BYTES 12x\n", "xRESIDENT_BYTES 1\n",
                            "RESIDENT_BYTES 9223372036854775808\n",
                            "RESIDENT_BYTES 1\nRESIDENT_BYTES 2\n",
                            "RESIDENT_BYTES 1\nRESIDENT_BYTES bad\n"})
        EXPECT(child_result(0, bad, &bytes) == Residency::Failed && bytes == -1,
               "bad resident output accepted");
    const char* valid = "diagnostic\nRESIDENT_BYTES 123\n";
    EXPECT(child_result(0, valid, &bytes) == Residency::Measured && bytes == 123,
           "valid resident output rejected");
    EXPECT(child_result(W_EXITCODE(1, 0), valid, &bytes) == Residency::Failed,
           "failed child accepted");
    EXPECT(child_result(W_EXITCODE(2, 0), "", &bytes) == Residency::Blocked &&
           child_result(W_EXITCODE(2, 0), valid, &bytes) == Residency::Failed,
           "misclassified unsupported operation");
    const int skip = W_EXITCODE(T_SKIP_CODE, 0);
    EXPECT(child_result(skip, "SHFP: INCOMPLETE — pressure\n", &bytes) == Residency::Deferred &&
           child_result(skip, "", &bytes) == Residency::Failed &&
           child_result(skip, "SHFP: INCOMPLETE\nRESIDENT_BYTES 1\n", &bytes) == Residency::Failed,
           "misclassified pressure deferral");

    /* Use an actual signal wait status. Only the child signals itself. */
    char shell[] = "/bin/sh", option[] = "-c", command[] = "kill -TERM $$";
    char* argv[] = {shell, option, command, nullptr};
    char* env[] = {nullptr};
    pid_t child = 0;
    EXPECT(!posix_spawn(&child, shell, nullptr, nullptr, argv, env), "spawn control");
    pid_t waited;
    int status = 0;
    do {
        waited = waitpid(child, &status, 0);
    } while (waited == -1 && errno == EINTR);
    EXPECT(waited == child && WIFSIGNALED(status) &&
           child_result(status, valid, &bytes) == Residency::Failed,
           "abnormal child termination");

    Preflight samples;
    EXPECT(!samples.ready({55, 100}) && !samples.ready({55, 100}) &&
           !samples.ready({56, 100}) && !samples.ready({54, 100}) &&
           !samples.ready({55, 100}) && samples.ready({55, 100}),
           "preflight did not require three consecutive quiet samples");
    for (const char* stage : {"before-init", "after-init", "resident"}) {
        EXPECT(guard({60, 100}, stage, {}) == 0, "60% boundary rejected");
        EXPECT(guard({61, 100}, stage, {}) == T_SKIP_CODE, "pressure did not defer");
    }
    EXPECT(guard({0, 100}, "resident", {}) == 1 && guard({55, 0}, "resident", {}) == 1,
           "missing host counters accepted");

    Probe probe;
    auto* nonnull = reinterpret_cast<ID3D11Texture3D*>(&probe); // never dereferenced
    EXPECT(shared_3d_rejected(E_INVALIDARG, nullptr) &&
           !shared_3d_rejected(E_INVALIDARG, nonnull) &&
           !shared_3d_rejected(E_FAIL, nullptr) &&
           !shared_3d_rejected(S_OK, nullptr) && !shared_3d_rejected(S_OK, nonnull),
           "wrong shared 3D rejection");

    struct FakeHandle {
        dmn_result result = DMN_SUCCESS;
        int closes = 0;
    } first, second, bad_close{DMN_ERROR_INVALID_ARGUMENT}, last;
    auto close_handle = [](void* ptr) {
        auto& h = *static_cast<FakeHandle*>(ptr);
        ++h.closes;
        return h.result;
    };
    {
        OwnedHandles handles(probe, close_handle);
        EXPECT(handles.take(S_OK, &first) && !handles.take(S_OK, nullptr) &&
               !handles.take(E_FAIL, &second), "wrong export result");
    }
    EXPECT(probe.cleanup_ok && first.closes == 1 && second.closes == 1,
           "owned handles leaked or closed twice on export failure");
    {
        OwnedHandles handles(probe, close_handle);
        EXPECT(handles.take(S_OK, &bad_close) && handles.take(S_OK, &last),
               "valid handle rejected");
    }
    EXPECT(!probe.cleanup_ok && bad_close.closes == 1 && last.closes == 1,
           "failed close hidden or remaining handle leaked");

    Row r;
    r.marked = r.wants_shm = true;
    r.expected = 1ull << 30;
    r.residency = Residency::Measured;
    r.slope = r.rslope = 1;
    EXPECT(!strcmp(verdict_of(r), "MEASURE-FAIL"), "zero resident bytes accepted");
    r.resident = r.expected;
    EXPECT(!strcmp(verdict_of(r), "ok"), "valid measurement rejected");
    r.copies = true;
    EXPECT(!strcmp(verdict_of(r), "COPIES"), "duplicate backing accepted");
    r.copies = false;
    r.missing_shm = true;
    EXPECT(!strcmp(verdict_of(r), "UNSHARED"), "missing shared backing accepted");
    r.missing_shm = false;
    r.slope = r.rslope = 2;
    EXPECT(!strcmp(verdict_of(r), "RAM-DOUBLE"), "resident doubling accepted");
    puts(T_TAG ": CPU controls passed");
    return 0;
}
