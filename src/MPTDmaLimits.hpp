// SPDX-License-Identifier: BSD-2-Clause
#pragma once

#include <stdint.h>
#include "vendor/mpi2/mpi2_type.h"
#include "vendor/mpi2/mpi2.h"

static constexpr unsigned kMPTChainBufferBytes = 4096;
static constexpr unsigned kMPTMaxSegmentsPerTask =
    kMPTChainBufferBytes / sizeof(MPI2_SGE_SIMPLE64);
static_assert(sizeof(MPI2_SGE_SIMPLE64) == 12, "MPI2 SGE layout mismatch");

// Each multi-segment request uses exactly one chain buffer. Without a chain
// credit the only safe request is a single inline SGE.
constexpr unsigned MPTMaxSegmentsForChainDepth(uint8_t depth) {
    return depth ? kMPTMaxSegmentsPerTask : 1;
}
