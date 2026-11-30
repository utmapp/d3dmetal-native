/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * DXBC shader bytecode the framework's converter cannot take
 * (see dmn_dxbc.cpp).
 */

#ifndef DMN_DXBC_H
#define DMN_DXBC_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* For a DXBC container whose shader calls through an interface from inside a
 * function body, make a copy with those calls removed.  Returns 1 and a
 * malloc'd container of the same size in *out (caller frees) when it rewrote
 * the shader, 0 to keep the input: nothing to remove, or not a container
 * this reads. */
int dmn_dxbc_drop_nested_interface_calls(const void *container, size_t size,
                                         void **out);

#ifdef __cplusplus
}
#endif

#endif /* DMN_DXBC_H */
