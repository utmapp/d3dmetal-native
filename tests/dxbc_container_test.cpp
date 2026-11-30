/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * dmn_dxbc_drop_nested_interfaces reads a container the guest built.
 * A header whose total size or chunk count would take a read past the
 * buffer must be rejected, not followed.  Each container below is placed
 * against an inaccessible page so a read past it faults.
 *
 * On the shaders of d3d11_interface_call_test.cpp, a shader with an
 * interface call inside a function body or a subroutine comes back with no
 * fcall, function body, dcl_function_body, dcl_function_table or
 * dcl_interface left, every other declaration (dcl_stream of a geometry
 * shader among them) and every subroutine and call of one kept, and its
 * other chunks unchanged, and a digest of its own which the container
 * checksum validates; a shader whose interface calls are all in its main
 * program is left alone.  The checksum reproduces fxc's digest of every
 * shader there.
 *
 * Prints "DXBCCONTAINER: PASS" and exits 0 on success.
 */

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <initializer_list>

#include <sys/mman.h>
#include <unistd.h>

#define T_TAG "DXBCCONTAINER"
#include "common/check.h"
#include "d3d11_interface_call_shaders.h"

extern "C" int dmn_dxbc_drop_nested_interfaces(const void* container, size_t size,
                                               void** out);
extern "C" void dmn_dxbc_checksum(const void* container, size_t size, uint8_t digest[16]);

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

uint32_t rd32(const unsigned char* p) {
    uint32_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}

/* The SHEX/SHDR chunk of a well-formed container: its byte offset and
 * size, the chunk header included. */
bool code_chunk(const unsigned char* c, size_t* off, size_t* size) {
    const uint32_t chunks = rd32(c + 28);
    for (uint32_t i = 0; i < chunks; i++) {
        const uint32_t o = rd32(c + 32 + 4 * i);
        if (!memcmp(c + o, "SHEX", 4) || !memcmp(c + o, "SHDR", 4)) {
            *off = o;
            *size = 8 + rd32(c + o + 4);
            return true;
        }
    }
    return false;
}

/* Instructions with this opcode in the code chunk of a container; for a
 * label, those whose operand is of this type. */
int count_op(const unsigned char* c, uint32_t op, uint32_t operand_type = ~0u) {
    size_t off, size;
    if (!code_chunk(c, &off, &size))
        return -1;
    const unsigned char* t = c + off + 8;
    const uint32_t declared = rd32(t + 4);
    int n = 0;
    for (uint32_t i = 2; i < declared;) {
        const uint32_t tok = rd32(t + 4 * i), op_i = tok & 0x7ff;
        /* customdata, and a long dcl_function_body/table or dcl_interface
         * (bit 31), give their length in the next token */
        const bool long_form = op_i == 53 || (op_i >= 144 && op_i <= 146 && (tok >> 31));
        const uint32_t len = long_form ? rd32(t + 4 * (i + 1)) : (tok >> 24) & 0x7f;
        if (!len)
            return -1;
        if ((tok & 0x7ff) == op &&
            (operand_type == ~0u || ((rd32(t + 4 * (i + 1)) >> 12) & 0xff) == operand_type))
            n++;
        i += len;
    }
    return n;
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
        const int r = dmn_dxbc_drop_nested_interfaces(c, kSize, &out);
        printf(T_TAG ": %s -> %d\n", k.name, r);
        EXPECT(r == -1 && !out, "malformed container was not refused");
    }

    /* d3d11TokenizedProgramFormat.hpp */
    enum : uint32_t {
        kCall = 4, kLabel = 44, kFcall = 120, kDclStream = 143, kDclFunctionBody = 144,
        kDclFunctionTable = 145, kDclInterface = 146,
        /* operand types */
        kSubroutine = 10, kFunctionBody = 17,
    };
    static const struct { const char* name; const unsigned char* code; size_t size; bool nested; }
        shaders[] = {
        { "ps1", g_ifc_ps1, sizeof(g_ifc_ps1), false }, { "ps4", g_ifc_ps4, sizeof(g_ifc_ps4), true },
        { "vs2", g_ifc_vs2, sizeof(g_ifc_vs2), true },  { "gs1", g_ifc_gs1, sizeof(g_ifc_gs1), false },
        { "gs2", g_ifc_gs2, sizeof(g_ifc_gs2), true },  { "cs2", g_ifc_cs2, sizeof(g_ifc_cs2), true },
        { "sub", g_ifc_sub, sizeof(g_ifc_sub), false },
        { "sub_fcall", g_ifc_sub_fcall, sizeof(g_ifc_sub_fcall), true },
        { "sub_nested", g_ifc_sub_nested, sizeof(g_ifc_sub_nested), true },
        { "long", g_ifc_long, sizeof(g_ifc_long), true },
    };
    for (const auto& s : shaders) {
        void* out = nullptr;
        const int r = dmn_dxbc_drop_nested_interfaces(s.code, s.size, &out);
        printf(T_TAG ": %s -> %d\n", s.name, r);
        /* Every shader comes back as a copy of its own, rewritten or not:
         * the framework is given what was checked. */
        EXPECT(r == 1 && out && out != (const void*)s.code, "no private copy");
        if (!s.nested) {
            EXPECT(!memcmp(out, s.code, s.size), "a shader left alone was changed");
            free(out);
            continue;
        }
        const unsigned char* o = static_cast<const unsigned char*>(out);
        for (uint32_t op : { kFcall, kDclFunctionBody, kDclFunctionTable, kDclInterface })
            EXPECT(count_op(o, op) == 0, "an interface instruction is left");
        EXPECT(count_op(o, kLabel, kFunctionBody) == 0, "a function body is left");
        EXPECT(count_op(o, kDclStream) == count_op(s.code, kDclStream),
               "dcl_stream was not kept");
        EXPECT(count_op(o, kLabel, kSubroutine) == count_op(s.code, kLabel, kSubroutine) &&
               count_op(o, kCall) == count_op(s.code, kCall),
               "a subroutine or a call of one was not kept");
        size_t off, size;
        EXPECT(code_chunk(s.code, &off, &size), "no code chunk");
        EXPECT(!memcmp(o, s.code, 4) && !memcmp(o + 20, s.code + 20, off + 16 - 20) &&
               !memcmp(o + off + size, s.code + off + size, s.size - off - size),
               "the rewrite changed more than the code tokens and the digest");
        uint8_t digest[16];
        dmn_dxbc_checksum(o, s.size, digest);
        EXPECT(!memcmp(o + 4, digest, 16), "the rewritten container's digest does not validate");
        EXPECT(memcmp(o + 4, s.code + 4, 16), "the rewritten container kept the original digest");
        free(out);
    }
    /* What another parser could read another way is refused: a second
     * shader chunk, an instruction of length 0, a label with an extended
     * opcode token.  Each is made from the nested ps4 (so before, it was
     * passed on or only its first chunk rewritten). */
    {
        std::vector<unsigned char> v(g_ifc_ps4, g_ifc_ps4 + sizeof(g_ifc_ps4));
        size_t off, size;
        EXPECT(code_chunk(v.data(), &off, &size), "no code chunk");
        const auto refused = [](std::vector<unsigned char>& b, const char* what) {
            void* out = nullptr;
            const int r = dmn_dxbc_drop_nested_interfaces(b.data(), b.size(), &out);
            printf(T_TAG ": %s -> %d\n", what, r);
            EXPECT(r == -1 && !out, what);
            free(out);
        };
        /* A second chunk entry naming the same SHEX chunk. */
        {
            std::vector<unsigned char> b = v;
            const uint32_t chunks = rd32(b.data() + 28);
            /* Every chunk entry naming the code chunk. */
            const uint32_t o32 = (uint32_t)off;
            for (uint32_t k = 0; k < chunks; k++)
                memcpy(b.data() + 32 + 4 * k, &o32, 4);
            EXPECT(chunks > 1, "ps4 has one chunk");
            refused(b, "two shader chunks");
        }
        unsigned char* t = v.data() + off + 8;
        const uint32_t declared = rd32(t + 4);
        uint32_t first = 2, label = 0;
        for (uint32_t i = 2; i < declared;) {
            const uint32_t tok = rd32(t + 4 * i), op = tok & 0x7ff;
            const bool lf = op == 53 || (op >= 144 && op <= 146 && (tok >> 31));
            const uint32_t len = lf ? rd32(t + 4 * (i + 1)) : (tok >> 24) & 0x7f;
            if (op == 44 && !label)
                label = i;
            i += len;
        }
        {
            std::vector<unsigned char> b = v;
            unsigned char* bt = b.data() + off + 8;
            const uint32_t tok = rd32(bt + 4 * first) & ~(0x7fu << 24);
            memcpy(bt + 4 * first, &tok, 4);
            refused(b, "an instruction of length 0");
        }
        if (label) {
            std::vector<unsigned char> b = v;
            unsigned char* bt = b.data() + off + 8;
            const uint32_t tok = rd32(bt + 4 * label) | 0x80000000u;
            memcpy(bt + 4 * label, &tok, 4);
            refused(b, "a label with an extended opcode token");
        }
    }

    /* Both ways of laying out the last block: (size - 20) % 64 is 60 for
     * vs1, below 56 for the others. */
    static const struct { const char* name; const unsigned char* code; size_t size; } fxc[] = {
        { "vs", g_ifc_vs, sizeof(g_ifc_vs) },     { "ps1", g_ifc_ps1, sizeof(g_ifc_ps1) },
        { "ps2", g_ifc_ps2, sizeof(g_ifc_ps2) },  { "ps3", g_ifc_ps3, sizeof(g_ifc_ps3) },
        { "ps4", g_ifc_ps4, sizeof(g_ifc_ps4) },  { "vs1", g_ifc_vs1, sizeof(g_ifc_vs1) },
        { "vs2", g_ifc_vs2, sizeof(g_ifc_vs2) },  { "gs1", g_ifc_gs1, sizeof(g_ifc_gs1) },
        { "gs2", g_ifc_gs2, sizeof(g_ifc_gs2) },  { "cs2", g_ifc_cs2, sizeof(g_ifc_cs2) },
        { "sub", g_ifc_sub, sizeof(g_ifc_sub) },  { "sub_nested", g_ifc_sub_nested, sizeof(g_ifc_sub_nested) },
        { "long", g_ifc_long, sizeof(g_ifc_long) },
    };
    for (const auto& f : fxc) {
        uint8_t digest[16];
        dmn_dxbc_checksum(f.code, f.size, digest);
        printf(T_TAG ": %s digest %s\n", f.name, memcmp(f.code + 4, digest, 16) ? "differs" : "matches");
        EXPECT(!memcmp(f.code + 4, digest, 16), "the checksum is not fxc's");
    }
    T_PASS();
    return 0;
}
