/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * dmn_dxbc_drop_nested_interface_calls reads a container the guest built.
 * A header whose total size or chunk count would take a read past the
 * buffer must be rejected, not followed.  Each container below is placed
 * against an inaccessible page so a read past it faults.
 *
 * Prints "DXBCCONTAINER: PASS" and exits 0 on success.
 */

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <sys/mman.h>
#include <unistd.h>

#define T_TAG "DXBCCONTAINER"
#include "common/check.h"

extern "C" int dmn_dxbc_drop_nested_interface_calls(const void* container, size_t size,
                                                    void** out);

namespace {

/* The header alone: magic, digest, version, total size, chunk count. */
const size_t kSize = 32;

void build(unsigned char* c, uint32_t total, uint32_t chunks) {
    memset(c, 0, kSize);
    memcpy(c, "DXBC", 4);
    const uint32_t one = 1;
    memcpy(c + 20, &one, 4);
    memcpy(c + 24, &total, 4);
    memcpy(c + 28, &chunks, 4);
}

} // namespace

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);
    const size_t page = (size_t)getpagesize();
    unsigned char* pages = (unsigned char*)mmap(nullptr, 2 * page,
        PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    EXPECT(pages != MAP_FAILED, "mmap failed");
    EXPECT(mprotect(pages + page, page, PROT_NONE) == 0, "mprotect failed");
    unsigned char* c = pages + page - kSize;
    struct { const char* name; uint32_t total, chunks; } cases[] = {
        {"total below the header", 24, 1000},
        {"total of zero", 0, 1},
        {"chunk table past the total", 32, 1},
    };
    for (const auto& k : cases) {
        build(c, k.total, k.chunks);
        void* out = nullptr;
        const int r = dmn_dxbc_drop_nested_interface_calls(c, kSize, &out);
        printf(T_TAG ": %s -> %d\n", k.name, r);
        EXPECT(r == 0 && !out, "malformed container was not rejected");
    }
    T_PASS();
    return 0;
}
