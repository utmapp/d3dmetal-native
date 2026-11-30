/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * DXBC shader bytecode the framework's converter cannot take.
 *
 * HLSL interfaces compile to function bodies (label fbN ... ret, after the
 * shader's own code) and fcall instructions which pick a body by the class
 * instance bound at draw time.  A label also starts a subroutine (label lN
 * ... ret, the target of call and callc; [call] makes them of the cases of
 * a switch), which comes after the main program like a function body.  The
 * framework translates an fcall in the main program.  One after it, inside
 * a function body -- a method of one interface calling through another --
 * or inside a subroutine, it turns into something its Metal converter
 * dereferences a null pointer on when the pipeline is built, which takes
 * the process down (libmetalirconverter, llvm::Value::getName).
 *
 * Nothing at this level can inline such a call: which body it reaches is
 * decided per draw.  A shader with an interface call after its main
 * program is handed to the framework with every fcall, dcl_function_body,
 * dcl_function_table and dcl_interface, and every function body, replaced
 * by same-length nops.  Its subroutines stay, labels included, for the
 * calls of them in its main program.  The converter's passthrough-GS
 * analysis dies on an interface that is declared and never called (a null
 * callee in InstCombine, under DXIL2AIR::isPassthroughGS), hence the
 * declarations.  The container keeps its size and its other chunks.  What
 * a removed call would have computed is then whatever the temporaries
 * held: a wrong value in one shader, where the alternative is no process.
 * A shader whose interface calls are all in its main program is left as it
 * is, and works.
 */

#include "dmn_dxbc.h"

#include <stdlib.h>
#include <string.h>

namespace {

/* d3d11TokenizedProgramFormat.hpp */
constexpr uint32_t kOpLabel = 44;
constexpr uint32_t kOpCustomData = 53;
constexpr uint32_t kOpNop = 58;
constexpr uint32_t kOpInterfaceCall = 120;
constexpr uint32_t kOpDclFunctionBody = 144;
constexpr uint32_t kOpDclFunctionTable = 145;
constexpr uint32_t kOpDclInterface = 146;
constexpr uint32_t kNopToken = (1u << 24) | kOpNop;
constexpr uint32_t kOperandFunctionBody = 17;  /* label fbN; a subroutine's is 10 */

uint32_t rd32(const uint8_t *p) {
    uint32_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}

constexpr uint32_t fourcc(char a, char b, char c, char d) {
    return (uint32_t)(uint8_t)a | ((uint32_t)(uint8_t)b << 8) |
           ((uint32_t)(uint8_t)c << 16) | ((uint32_t)(uint8_t)d << 24);
}

/* Walk the instructions of a shader chunk's tokens [0, count).  Returns how
 * many interface calls sit after the main program, in function bodies and
 * subroutines, or -1 for a token stream which does not parse.  Each runs
 * from its label to the next label.  With `fix` everything of the
 * interfaces is overwritten: every fcall and interface declaration, and
 * each function body with its label.  A subroutine is kept but for an
 * fcall in it, so that a call of it still finds its label.  `fix` may be
 * `tokens` itself: an instruction is read before it is overwritten. */
int nested_interface_calls(uint8_t *fix, const uint8_t *tokens, uint32_t count) {
    if (count < 2)
        return -1;
    const uint32_t declared = rd32(tokens + 4);     /* after the version token */
    if (declared < 2 || declared > count)
        return -1;
    int found = 0;
    bool past_main = false, in_body = false;
    for (uint32_t i = 2; i < declared;) {
        const uint32_t tok = rd32(tokens + 4 * (size_t)i);
        const uint32_t op = tok & 0x7ff;
        /* customdata gives its length in the next token, and so does a
         * dcl_function_body, dcl_function_table or dcl_interface with bit 31
         * set: one too long for the opcode token's 7-bit length, such as
         * the table of a class with a body for each of 126 call sites. */
        const bool long_form =
            op == kOpCustomData ||
            ((op == kOpDclFunctionBody || op == kOpDclFunctionTable || op == kOpDclInterface) &&
             (tok >> 31));
        /* Anything another parser could read another way is refused, not
         * passed on: an instruction length of 0 outside the long forms (some
         * read the length from the next token then), a label with an
         * extended opcode token before its operand.  A long form's opcode
         * token keeps other bits where the short form has its length (fxc's
         * own), so only the next token counts there. */
        const uint32_t short_len = (tok >> 24) & 0x7f;
        uint32_t len;
        if (long_form) {
            if (i + 1 >= declared)
                return -1;
            len = rd32(tokens + 4 * (size_t)(i + 1));
        } else {
            len = short_len;
        }
        if (len == 0 || len > declared - i)
            return -1;
        if (op == kOpLabel) {
            if (len < 2 || (tok >> 31))
                return -1;
            const uint32_t operand = rd32(tokens + 4 * (size_t)(i + 1));
            past_main = true;
            in_body = ((operand >> 12) & 0xff) == kOperandFunctionBody;
        }
        if (op == kOpInterfaceCall && past_main)
            found++;
        if (fix && (in_body || op == kOpInterfaceCall || op == kOpDclFunctionBody ||
                    op == kOpDclFunctionTable || op == kOpDclInterface)) {
            for (uint32_t k = 0; k < len; k++)
                memcpy(fix + 4 * (size_t)(i + k), &kNopToken, sizeof(kNopToken));
        }
        i += len;
    }
    return found;
}

/* The shader chunk of a container: its tokens' offset and count, and the
 * container's total size.  0: no container with a SHEX/SHDR chunk (a DXIL
 * one has none); -1: a container this cannot read, or one with two shader
 * chunks (which one a converter takes is its own business). */
int shader_chunk(const uint8_t *p, size_t size, size_t *tokens, uint32_t *count,
                 uint32_t *total_out) {
    if (size < 32 || rd32(p) != fourcc('D', 'X', 'B', 'C'))
        return 0;
    const uint32_t total = rd32(p + 24), chunks = rd32(p + 28);
    if (total < 32 || total > size || chunks > (total - 32) / 4)
        return -1;
    int found = 0;
    for (uint32_t c = 0; c < chunks; c++) {
        const uint32_t off = rd32(p + 32 + 4 * (size_t)c);
        if (off > total || total - off < 8)
            return -1;
        const uint32_t tag = rd32(p + off), bytes = rd32(p + off + 4);
        if (bytes > total - off - 8)
            return -1;
        if (tag == fourcc('S', 'H', 'E', 'X') || tag == fourcc('S', 'H', 'D', 'R')) {
            if (found)
                return -1;
            *tokens = (size_t)off + 8;
            *count = bytes / 4;
            found = 1;
        }
    }
    *total_out = total;
    return found;
}

void wr32(uint8_t *p, uint32_t v) {
    memcpy(p, &v, sizeof(v));
}

/* One MD5 block (RFC 1321) into state s. */
void md5_block(uint32_t s[4], const uint8_t *block) {
    static const uint32_t k[64] = {
        0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
        0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
        0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
        0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
        0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
        0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
        0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
        0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391,
    };
    static const uint8_t r[16] = { 7, 12, 17, 22, 5, 9, 14, 20, 4, 11, 16, 23, 6, 10, 15, 21 };
    uint32_t m[16];
    for (int i = 0; i < 16; i++)
        m[i] = rd32(block + 4 * i);
    uint32_t a = s[0], b = s[1], c = s[2], d = s[3];
    for (int i = 0; i < 64; i++) {
        uint32_t f, g;
        if (i < 16) {
            f = (b & c) | (~b & d);
            g = i;
        } else if (i < 32) {
            f = (d & b) | (~d & c);
            g = (5 * i + 1) & 15;
        } else if (i < 48) {
            f = b ^ c ^ d;
            g = (3 * i + 5) & 15;
        } else {
            f = c ^ (b | ~d);
            g = (7 * i) & 15;
        }
        f += a + k[i] + m[g];
        a = d;
        d = c;
        c = b;
        const uint32_t sh = r[(i / 16) * 4 + (i & 3)];
        b += (f << sh) | (f >> (32 - sh));
    }
    s[0] += a;
    s[1] += b;
    s[2] += c;
    s[3] += d;
}

} // namespace

/* The container digest: MD5 of everything after it, whose last block is laid
 * out its own way -- the bit count first and (count >> 2) | 1 last, where
 * MD5 puts the count last -- as fxc and the D3D runtime compute it. */
extern "C" void dmn_dxbc_checksum(const void *container, size_t size, uint8_t digest[16]) {
    if (size < 32) {
        memset(digest, 0, 16);
        return;
    }
    const uint8_t *data = static_cast<const uint8_t *>(container) + 20;
    const uint32_t length = (uint32_t)(size - 20);
    const uint32_t bits = length * 8;
    uint32_t s[4] = { 0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476 };
    uint32_t done = 0;
    for (; length - done >= 64; done += 64)
        md5_block(s, data + done);
    const uint32_t left = length - done;
    uint8_t last[64] = {};
    if (left >= 56) {
        memcpy(last, data + done, left);
        last[left] = 0x80;
        md5_block(s, last);
        memset(last, 0, sizeof(last));
        wr32(last, bits);
    } else {
        wr32(last, bits);
        memcpy(last + 4, data + done, left);
        last[4 + left] = 0x80;
    }
    wr32(last + 60, (bits >> 2) | 1);
    md5_block(s, last);
    for (int i = 0; i < 4; i++)
        wr32(digest + 4 * i, s[i]);
}

extern "C" int dmn_dxbc_drop_nested_interfaces(const void *container, size_t size,
                                               void **out) {
    *out = nullptr;
    if (!container || !size)
        return 0;
    /* Everything is read from a copy of the caller's, which may be memory
     * another process (a guest) writes: what is checked is what the
     * framework is given. */
    uint8_t *copy = static_cast<uint8_t *>(malloc(size));
    if (!copy)
        return -1;
    memcpy(copy, container, size);
    size_t tokens = 0;
    uint32_t count = 0, total = 0;
    const int chunk = shader_chunk(copy, size, &tokens, &count, &total);
    const int nested = chunk > 0 ? nested_interface_calls(nullptr, copy + tokens, count) : 0;
    if (chunk < 0 || nested < 0) {
        free(copy);
        return -1;
    }
    if (nested > 0) {
        nested_interface_calls(copy + tokens, copy + tokens, count);
        /* The framework may key what it translates on the digest: the
         * rewritten bytes must not share the original's. */
        dmn_dxbc_checksum(copy, total, copy + 4);
    }
    *out = copy;
    return chunk > 0 ? 1 : 0;
}
