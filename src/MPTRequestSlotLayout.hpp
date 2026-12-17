// SPDX-License-Identifier: BSD-2-Clause
#pragma once

#include <stdint.h>

#include "vendor/mpi2/mpi2_type.h"
#include "vendor/mpi2/mpi2.h"
#include "vendor/mpi2/mpi2_ioc.h"

struct MPTRequestSlotLayout {
    static constexpr unsigned kMaximumNormalCredits = 64;

    unsigned normalCreditCount = 0;
    unsigned highPriorityCreditCount = 0;
    unsigned totalFrameCount = 0;
    unsigned normalTaskCount = 0;
    uint16_t taskManagementSMID = 0;
    uint16_t eventAckSMID = 0;
    uint16_t firstNormalSMID = 0;

    static bool make(const MPI2_IOC_FACTS_REPLY &facts,
                     MPTRequestSlotLayout &layout,
                     unsigned maxNormal = kMaximumNormalCredits) {
        layout = {};
        const unsigned normal = facts.RequestCredit < maxNormal
            ? facts.RequestCredit : maxNormal;
        if (normal < 2 || !facts.HighPriorityCredit) return false;

        // FreeBSD mps assigns high-priority credits the lowest SMIDs. Reserve
        // one for TM, then normal credits, with the last normal SMID for ACKs.
        layout.normalCreditCount = normal;
        layout.highPriorityCreditCount = 1;
        layout.totalFrameCount = normal + layout.highPriorityCreditCount;
        layout.normalTaskCount = normal - 1;
        layout.taskManagementSMID = 1;
        layout.firstNormalSMID = 2;
        layout.eventAckSMID = static_cast<uint16_t>(normal + 1);
        return layout.totalFrameCount <= UINT16_MAX;
    }
};
