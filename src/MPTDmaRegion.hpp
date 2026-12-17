// SPDX-License-Identifier: BSD-2-Clause
#pragma once

#include <stdint.h>
#include <stddef.h>

// CPU and device addresses for one independently mapped DMA allocation.
// MPI regions with a base-address/stride contract must each occupy one
// contiguous device-address range. This descriptor keeps that requirement
// explicit instead of deriving device addresses from a shared arena.
struct MPTDmaRegion {
    void *cpuAddress = nullptr;
    uint64_t deviceAddress = 0;
    size_t length = 0;

    bool valid() const {
        return cpuAddress != nullptr && deviceAddress != 0 && length != 0;
    }

    bool contains(const void *pointer, size_t byteCount = 1) const {
        if (!valid() || !pointer || byteCount == 0) return false;
        const uintptr_t start = reinterpret_cast<uintptr_t>(cpuAddress);
        const uintptr_t value = reinterpret_cast<uintptr_t>(pointer);
        return value >= start && value - start <= length &&
               byteCount <= length - (value - start);
    }

    uint64_t deviceAddressFor(const void *pointer, size_t byteCount = 1) const {
        if (!contains(pointer, byteCount)) return 0;
        return deviceAddress + (reinterpret_cast<uintptr_t>(pointer) -
                                reinterpret_cast<uintptr_t>(cpuAddress));
    }
};
