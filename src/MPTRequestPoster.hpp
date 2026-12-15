// SPDX-License-Identifier: BSD-2-Clause
#pragma once

#include <IOKit/IOLib.h>
#include <libkern/OSByteOrder.h>

#include "vendor/mpi2/mpi2_type.h"
#include "vendor/mpi2/mpi2.h"

// Request descriptors are posted as two consecutive 32-bit MMIO writes;
// callers serialize this operation with the controller workloop gate.
template <typename Registers>
class MPTRequestPoster {
public:
    explicit MPTRequestPoster(Registers &registers) : registers_(registers) {}

    void post(const MPI2_REQUEST_DESCRIPTOR_UNION &descriptor) {
        const auto *bytes = reinterpret_cast<const volatile void *>(&descriptor);
        const uint32_t low = OSReadLittleInt32(bytes, 0);
        const uint32_t high = OSReadLittleInt32(bytes, 4);
        __sync_synchronize();
        registers_.write(MPI2_REQUEST_DESCRIPTOR_POST_LOW_OFFSET, low);
        registers_.write(MPI2_REQUEST_DESCRIPTOR_POST_HIGH_OFFSET, high);
    }

private:
    Registers &registers_;
};
