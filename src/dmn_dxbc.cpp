/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * DXBC shader bytecode the framework's converter cannot take.
 *
 * HLSL interfaces compile to function bodies (label fbN ... ret, after the
 * shader's own code) and fcall instructions which pick a body by the class
 * instance bound at draw time.  The framework translates an fcall in the
 * shader's own code.  One inside a function body -- a method of one
 * interface calling through another -- it turns into something its Metal
 * converter dereferences a null pointer on when the pipeline is built, which
 * takes the process down (libmetalirconverter, llvm::Value::getName).
 *
 * Nothing at this level can inline such a call: which body it reaches is
 * decided per draw.  The shader is instead given to the framework with the
 * inner calls removed, each instruction replaced by no-ops of the same
 * length, so the container keeps its size and its other chunks.  What the
 * removed call would have computed is then whatever the temporaries held: a
 * wrong value in one shader, where the alternative is no process.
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
constexpr uint32_t kNopToken = (1u << 24) | kOpNop;

uint32_t rd32(const uint8_t *p) {
    uint32_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}

constexpr uint32_t fourcc(char a, char b, char c, char d) {
    return (uint32_t)(uint8_t)a | ((uint32_t)(uint8_t)b << 8) |
           ((uint32_t)(uint8_t)c << 16) | ((uint32_t)(uint8_t)d << 24);
}

/* Walk the instructions of a shader chunk's tokens [0, count).  With `fix`
 * the nested interface calls are overwritten; returns how many there are, or
 * -1 for a token stream which does not parse. */
int nested_interface_calls(uint8_t *fix, const uint8_t *tokens, uint32_t count) {
    if (count < 2)
        return -1;
    const uint32_t declared = rd32(tokens + 4);     /* after the version token */
    if (declared < 2 || declared > count)
        return -1;
    int found = 0;
    bool in_body = false;
    for (uint32_t i = 2; i < declared;) {
        const uint32_t tok = rd32(tokens + 4 * (size_t)i);
        const uint32_t op = tok & 0x7ff;
        uint32_t len;
        if (op == kOpCustomData) {
            if (i + 1 >= declared)
                return -1;
            len = rd32(tokens + 4 * (size_t)(i + 1));
        } else {
            len = (tok >> 24) & 0x7f;
        }
        if (len == 0 || len > declared - i)
            return -1;
        if (op == kOpLabel) {
            in_body = true;
        } else if (op == kOpInterfaceCall && in_body) {
            found++;
            if (fix) {
                for (uint32_t k = 0; k < len; k++)
                    memcpy(fix + 4 * (size_t)(i + k), &kNopToken, sizeof(kNopToken));
            }
        }
        i += len;
    }
    return found;
}

/* The shader chunk of a container: its tokens' offset and count. */
bool shader_chunk(const uint8_t *p, size_t size, size_t *tokens, uint32_t *count) {
    if (size < 32 || rd32(p) != fourcc('D', 'X', 'B', 'C'))
        return false;
    const uint32_t total = rd32(p + 24), chunks = rd32(p + 28);
    if (total < 32 || total > size || chunks > (total - 32) / 4)
        return false;
    for (uint32_t c = 0; c < chunks; c++) {
        const uint32_t off = rd32(p + 32 + 4 * (size_t)c);
        if (off > total || total - off < 8)
            return false;
        const uint32_t tag = rd32(p + off), bytes = rd32(p + off + 4);
        if (bytes > total - off - 8)
            return false;
        if (tag == fourcc('S', 'H', 'E', 'X') || tag == fourcc('S', 'H', 'D', 'R')) {
            *tokens = (size_t)off + 8;
            *count = bytes / 4;
            return true;
        }
    }
    return false;
}

} // namespace

extern "C" int dmn_dxbc_drop_nested_interface_calls(const void *container, size_t size,
                                                    void **out) {
    const uint8_t *p = static_cast<const uint8_t *>(container);
    size_t tokens;
    uint32_t count;
    if (!p || !out || !shader_chunk(p, size, &tokens, &count))
        return 0;
    if (nested_interface_calls(nullptr, p + tokens, count) <= 0)
        return 0;
    uint8_t *copy = static_cast<uint8_t *>(malloc(size));
    if (!copy)
        return 0;
    memcpy(copy, p, size);
    /* Walk the copy: the instructions overwritten are those of the bytes
     * the framework is given. */
    nested_interface_calls(copy + tokens, copy + tokens, count);
    *out = copy;
    return 1;
}
