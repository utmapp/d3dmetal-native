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

/* A private copy of `size` bytes of shader code to hand the framework in
 * place of the caller's, which may be memory a guest still writes: *out,
 * malloc'd, the caller frees.  A DXBC shader that calls through an
 * interface from inside a function body or a subroutine has, in the copy,
 * every fcall, dcl_function_body, dcl_function_table and dcl_interface,
 * and every function body, replaced by same-length nops (dmn_dxbc.cpp).
 * Returns 1 for a DXBC container with a shader chunk, 0 for anything else
 * (a DXIL container, or not a container), -1 (*out NULL) for a DXBC
 * container this cannot read unambiguously, which the caller refuses, or
 * when there is no memory for the copy. */
int dmn_dxbc_drop_nested_interfaces(const void *container, size_t size,
                                    void **out);

/* The digest of a DXBC container of `size` bytes (its header's total), as
 * its bytes 4..19 hold it. */
void dmn_dxbc_checksum(const void *container, size_t size, uint8_t digest[16]);

#ifdef __cplusplus
}
#endif

#endif /* DMN_DXBC_H */
