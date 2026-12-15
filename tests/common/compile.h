/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Exercise the full D3DCompile signature and check the returned container
 * before handing bytecode to either D3D runtime.
 */

#pragma once

#include <cstdio>
#include <cstring>
#include <string_view>

#include <d3dcompiler.h>
#include "com.h"

static inline bool t_compile_dxbc(const char* tag, std::string_view source,
                                  const char* name, const char* entry,
                                  const char* target, Com<ID3DBlob>& code) {
    Com<ID3DBlob> errors;
    HRESULT hr = D3DCompile(source.data(), source.size(), name, nullptr, nullptr,
                            entry, target, 0, 0, &code, &errors);
    if (FAILED(hr) || !code || !code->GetBufferPointer() ||
        code->GetBufferSize() <= 4 || memcmp(code->GetBufferPointer(), "DXBC", 4)) {
        fprintf(stderr, "%s: D3DCompile(%s) failed hr=0x%08x%s\n", tag, target,
                (unsigned)hr, FAILED(hr) ? "" : " (missing or invalid DXBC)");
        if (errors && errors->GetBufferPointer())
            fwrite(errors->GetBufferPointer(), 1, errors->GetBufferSize(), stderr);
        return false;
    }
    printf("%s: D3DCompile: OK (%zu bytes of DXBC) %s\n",
           tag, code->GetBufferSize(), target);
    return true;
}
