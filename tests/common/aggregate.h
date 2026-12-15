/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Check an explicit WIDL result before using the convenience overload,
 * which dereferences the pointer returned by the virtual method.
 */

#pragma once

#include <cstdint>
#include <cstring>
#include <type_traits>

template <typename T>
struct GuardedOutput {
    static_assert(std::is_trivially_copyable_v<T>);
    static_assert(alignof(T) <= alignof(uint64_t) && sizeof(T) % sizeof(uint64_t) == 0,
                  "guards must immediately surround the output");

    static constexpr uint64_t guard = 0x13d527a946be08fcULL;
    uint64_t before = guard;
    T value;
    uint64_t after = guard;

    GuardedOutput() { std::memset(&value, 0xa5, sizeof(value)); }

    bool valid(const T* returned) const {
        return returned == &value && before == guard && after == guard;
    }
};
