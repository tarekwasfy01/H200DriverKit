// SPDX-License-Identifier: BSD-2-Clause
#pragma once

#include <IOKit/IODMACommand.h>
#include <stdint.h>

#include "KextDataDma.hpp"
#include "MPTDmaLimits.hpp"

static constexpr uint32_t kH200MaxSegmentsPerTask = kMPTMaxSegmentsPerTask;

// Storage that must remain alive from SCSI submission until IOC completion.
// Allocate from the controller's HBA-specific task area with placement new.
struct H200TaskContext {
    KextDataDma dma;
    IODMACommand::Segment64 segments[kH200MaxSegmentsPerTask]{};
    uint64_t requestedBytes = 0;
    uint16_t smid = 0;
    uint16_t deviceHandle = 0;
    uint8_t lunBytes[8]{};
    bool active = false;
    bool timedOut = false;

    H200TaskContext() = default;
    H200TaskContext(const H200TaskContext &) = delete;
    H200TaskContext &operator=(const H200TaskContext &) = delete;

    bool finish(uint64_t realizedBytes) {
        if (!active || realizedBytes > requestedBytes) return false;
        dma.complete();
        active = false;
        smid = 0;
        deviceHandle = 0;
        requestedBytes = 0;
        return true;
    }
};
