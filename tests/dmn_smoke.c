/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Smoke test (pure C): initialize the library, which dlopens
 * D3DMetal.framework and runs the GFXT_Initialize handshake. Then verify
 * that the framework's exported GFXTOSInterface::Instance static holds
 * our singleton (proving D3DMetal accepted the interface).
 */

#include <dlfcn.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "d3dmetal_native.h"

/* Test builds only. Zero means the pointer is not the host we supplied. */
extern uint32_t dmn_test_gfxt_host_version(const void* instance);

static bool same_binary(const char* path, const char* canonical) {
    char resolved[PATH_MAX];
    return path && realpath(path, resolved) && !strcmp(resolved, canonical);
}

static bool check_handshake(void* handle, const char* binary) {
    void* initialize = dlsym(handle, "GFXT_Initialize");
    Dl_info image;
    if (!initialize || !dladdr(initialize, &image)) {
        fprintf(stderr, "SMOKE: cannot locate GFXT_Initialize image\n");
        return false;
    }
    if (!same_binary(image.dli_fname, binary)) {
        fprintf(stderr, "SMOKE: GFXT_Initialize in %s, expected %s\n",
                image.dli_fname, binary);
        return false;
    }
    printf("SMOKE: GFXT_Initialize image: %s\n", image.dli_fname);

    void** instance = (void**)dlsym(handle, "_ZN15GFXTOSInterface8InstanceE");
    if (!instance) {
        fprintf(stderr, "SMOKE: GFXTOSInterface::Instance not found: %s\n",
                dlerror());
        return false;
    }
    void* host = *instance;
    uint32_t version = dmn_test_gfxt_host_version(host);
    if (!host || version != 5) {
        fprintf(stderr, "SMOKE: expected our version 5 host, got %p (version %u)\n",
                host, version);
        return false;
    }
    /* The address of the static slot is distinct from the host it holds. */
    if (dmn_test_gfxt_host_version(instance) || dmn_test_gfxt_host_version(NULL)) {
        fprintf(stderr, "SMOKE: accepted an unrelated or NULL host\n");
        return false;
    }
    printf("SMOKE: GFXTOSInterface::Instance = %p (exact match, version %u)\n",
           host, version);

    if (dmn_init(NULL) != DMN_SUCCESS || !dmn_is_initialized() ||
        !same_binary(dmn_framework_path(), binary) || *instance != host ||
        dmn_test_gfxt_host_version(*instance) != version) {
        fprintf(stderr, "SMOKE: repeated initialization changed state\n");
        return false;
    }
    printf("SMOKE: repeated initialization preserved the image and host\n");
    return true;
}

int main(int argc, char** argv) {
    const char* expected = getenv("DMN_SMOKE_EXPECT_BINARY");
    if (expected && expected[0] != '/') {
        fprintf(stderr, "SMOKE: DMN_SMOKE_EXPECT_BINARY must be absolute\n");
        return 1;
    }
    if (argc == 2 && !strcmp(argv[1], "--retry")) {
        /* /dev/null is a file, so this path cannot exist. An explicit
         * failure must take precedence over any valid environment path. */
        const dmn_options missing = {
            .struct_size = sizeof(dmn_options),
            .framework_path = "/dev/null/D3DMetal",
        };
        dmn_result result = dmn_init(&missing);
        if (result != DMN_ERROR_FRAMEWORK_NOT_FOUND || dmn_is_initialized() ||
            dmn_framework_path()) {
            fprintf(stderr, "SMOKE: missing path left unexpected state (%d)\n",
                    (int)result);
            return 1;
        }
        printf("SMOKE: missing explicit path rejected, retrying\n");
    } else if (argc != 1) {
        fprintf(stderr, "Usage: %s [--retry]\n", argv[0]);
        return 1;
    }

    /* Set the executable-path override before init so D3DMetal's handshake
     * (which reads the path for its per-app profile matcher) goes through
     * the override; the name matches no profile, like any test binary. */
    if (dmn_set_executable_path("/smoke/dmn-smoke.exe") != DMN_SUCCESS) {
        fprintf(stderr, "SMOKE: dmn_set_executable_path FAILED\n");
        return 1;
    }

    const dmn_options options = {
        .struct_size = sizeof(dmn_options),
        .framework_path = expected,
    };
    dmn_result res = dmn_init(expected ? &options : NULL);
    if (res != DMN_SUCCESS) {
        fprintf(stderr, "SMOKE: dmn_init FAILED (%d)\n", (int)res);
        return 1;
    }
    printf("SMOKE: dmn_init: OK\n");

    if (dmn_set_executable_path(NULL) != DMN_SUCCESS) {
        fprintf(stderr, "SMOKE: dmn_set_executable_path(NULL) FAILED\n");
        return 1;
    }

    if (!dmn_is_initialized()) {
        fprintf(stderr, "SMOKE: dmn_is_initialized FAILED\n");
        return 1;
    }

    const char* path = dmn_framework_path();
    printf("SMOKE: framework: %s\n", path ? path : "(null)");
    char binary[PATH_MAX];
    if (!path || !realpath(path, binary)) {
        fprintf(stderr, "SMOKE: cannot resolve framework binary\n");
        return 1;
    }
    if (expected && !same_binary(expected, binary)) {
        fprintf(stderr, "SMOKE: loaded %s, expected %s\n", binary, expected);
        return 1;
    }

    /* Inspect the already-loaded image and only its own exports. */
    void* handle = dlopen(path, RTLD_NOW | RTLD_LOCAL | RTLD_NOLOAD | RTLD_FIRST);
    if (!handle) {
        fprintf(stderr, "SMOKE: re-dlopen FAILED: %s\n", dlerror());
        return 1;
    }

    bool ok = check_handshake(handle, binary);
    dlclose(handle);
    if (!ok)
        return 1;

    printf("SMOKE: PASS\n");
    return 0;
}
