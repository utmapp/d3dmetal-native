/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * A CPU signal of a D3D11 fence: the MTLSharedEvent behind every D3D11
 * fence, kept from its creation to its destruction (dmn_fence_signal.cpp).
 */

#pragma once

#include <cstdint>

#include <d3d11_4.h>

/* Take the event of a fence just made with `initial`.  False when there is
 * no event to take which is certainly the fence's (the fence then cannot be
 * raised from the CPU); any event an earlier fence of the same identity
 * left is forgotten either way. */
bool dmn_fence_signal_track(ID3D11Fence* fence, uint64_t initial);

/* The fence `identity` (dmn_com_identity) was destroyed, or will not be
 * tracked.  The event is released on the fence reaper, never inline. */
void dmn_fence_signal_forget(void* identity);

/* Raise the fence to `value` from the CPU, never lowering it; raises of
 * one fence are serialized.  E_INVALIDARG for a fence with no event.  The
 * shared slot of a shared fence is the caller's (dmn_fd3d_on_cpu_signal). */
HRESULT dmn_fence_signal_raise(IUnknown* fence, uint64_t value);
