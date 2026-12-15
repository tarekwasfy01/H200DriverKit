// SPDX-License-Identifier: BSD-2-Clause
#pragma once

#include <stddef.h>
#include <stdint.h>
#include "vendor/mpi2/mpi2_type.h"
#include "vendor/mpi2/mpi2.h"

// The request descriptor is posted through the last 32-bit register used.
static constexpr size_t kMPTMinimumRegisterWindow =
    MPI2_REQUEST_DESCRIPTOR_POST_HIGH_OFFSET + sizeof(uint32_t);

constexpr bool MPTRegisterWindowFits(size_t bytes) {
    return bytes >= kMPTMinimumRegisterWindow;
}
