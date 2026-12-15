// SPDX-License-Identifier: BSD-2-Clause
#pragma once

#include <stdint.h>

#include "vendor/mpi2/mpi2_type.h"
#include "vendor/mpi2/mpi2.h"

enum class IOCResetResult : uint8_t {
    success,
    unavailable,
    handshakeTimeout,
    readyTimeout,
    fault
};

// Message Unit Reset and READY confirmation from the FreeBSD mps recovery
// path. Keeping this helper register-only makes timeout recovery simulatable.
template <typename Registers>
IOCResetResult MPIMessageUnitResetToReady(Registers &registers,
                                          unsigned ackTimeoutMs = 5000,
                                          unsigned readyTimeoutMs = 10000) {
    registers.write(MPI2_DOORBELL_OFFSET,
        MPI2_FUNCTION_IOC_MESSAGE_UNIT_RESET << MPI2_DOORBELL_FUNCTION_SHIFT);
    bool acknowledged = false;
    for (unsigned elapsed = 0; elapsed < ackTimeoutMs; ++elapsed) {
        const uint32_t status = registers.read(MPI2_HOST_INTERRUPT_STATUS_OFFSET);
        if (status == UINT32_MAX) return IOCResetResult::unavailable;
        if (!(status & MPI2_HIS_SYS2IOC_DB_STATUS)) {
            acknowledged = true;
            break;
        }
        registers.pauseOneMillisecond();
    }
    if (!acknowledged) return IOCResetResult::handshakeTimeout;

    for (unsigned elapsed = 0; elapsed < readyTimeoutMs; ++elapsed) {
        const uint32_t doorbell = registers.read(MPI2_DOORBELL_OFFSET);
        if (doorbell == UINT32_MAX) return IOCResetResult::unavailable;
        const uint32_t state = doorbell & MPI2_IOC_STATE_MASK;
        if (state == MPI2_IOC_STATE_FAULT) return IOCResetResult::fault;
        if (state == MPI2_IOC_STATE_READY) return IOCResetResult::success;
        registers.pauseOneMillisecond();
    }
    return IOCResetResult::readyTimeout;
}
