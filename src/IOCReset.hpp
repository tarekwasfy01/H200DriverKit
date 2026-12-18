// SPDX-License-Identifier: BSD-2-Clause
#pragma once

#include <stdint.h>

#include "vendor/mpi2/mpi2_type.h"
#include "vendor/mpi2/mpi2.h"
#include "vendor/mpi2/mpi2_ioc.h"

enum class IOCResetResult : uint8_t {
    success,
    unavailable,
    handshakeTimeout,
    readyTimeout,
    fault
};

enum class IOCFaultRecoveryResult : uint8_t {
    notFaulted,
    recovered,
    unavailable,
    busy,
    peerOwned,
    resetFailed
};

enum class IOCDiagnosticResetResult : uint8_t {
    success, unavailable, unsafeState, unlockTimeout, resetTimeout, notReady
};

// Based on FreeBSD mps_diag_unlock/mps_diag_reset (BSD-2-Clause, LSI/Avago).
// Only use for an unowned, faulted IOC before publishing DMA addresses.
template <typename Registers>
IOCDiagnosticResetResult MPIDiagnosticResetFaultToReady(
    Registers &registers, unsigned unlockAttempts = 20, unsigned readyTimeoutMs = 10000) {
    const uint32_t initial = registers.read(MPI2_DOORBELL_OFFSET);
    if (initial == UINT32_MAX) return IOCDiagnosticResetResult::unavailable;
    const uint32_t owner = (initial & MPI2_DOORBELL_WHO_INIT_MASK) >> MPI2_DOORBELL_WHO_INIT_SHIFT;
    if ((initial & MPI2_IOC_STATE_MASK) != MPI2_IOC_STATE_FAULT ||
        (initial & MPI2_DOORBELL_USED) || owner == MPI2_WHOINIT_PCI_PEER)
        return IOCDiagnosticResetResult::unsafeState;
    registers.write(MPI2_HOST_INTERRUPT_STATUS_OFFSET, 0);
    static constexpr uint8_t sequence[] = {0x00, 0x0f, 0x04, 0x0b, 0x02, 0x07, 0x0d};
    uint32_t diagnostic = 0;
    bool unlocked = false;
    for (unsigned attempt = 0; attempt < unlockAttempts; ++attempt) {
        for (auto value : sequence) registers.write(MPI2_WRITE_SEQUENCE_OFFSET, value);
        for (unsigned ms = 0; ms < 100; ++ms) registers.pauseOneMillisecond();
        diagnostic = registers.read(MPI2_HOST_DIAGNOSTIC_OFFSET);
        if (diagnostic == UINT32_MAX) return IOCDiagnosticResetResult::unavailable;
        if (diagnostic & MPI2_DIAG_DIAG_WRITE_ENABLE) { unlocked = true; break; }
    }
    if (!unlocked) return IOCDiagnosticResetResult::unlockTimeout;
    // Recheck ownership immediately before issuing the reset.
    const uint32_t current = registers.read(MPI2_DOORBELL_OFFSET);
    if (current == UINT32_MAX || (current & MPI2_DOORBELL_USED) ||
        ((current & MPI2_DOORBELL_WHO_INIT_MASK) >> MPI2_DOORBELL_WHO_INIT_SHIFT) == MPI2_WHOINIT_PCI_PEER ||
        (current & MPI2_IOC_STATE_MASK) != MPI2_IOC_STATE_FAULT) {
        registers.write(MPI2_WRITE_SEQUENCE_OFFSET, 0);
        return current == UINT32_MAX ? IOCDiagnosticResetResult::unavailable : IOCDiagnosticResetResult::unsafeState;
    }
    registers.write(MPI2_HOST_DIAGNOSTIC_OFFSET, diagnostic | MPI2_DIAG_RESET_ADAPTER);
    for (unsigned ms = 0; ms < 256; ++ms) registers.pauseOneMillisecond();
    IOCDiagnosticResetResult result = IOCDiagnosticResetResult::resetTimeout;
    for (unsigned ms = 0; ms < readyTimeoutMs; ++ms) {
        diagnostic = registers.read(MPI2_HOST_DIAGNOSTIC_OFFSET);
        if (diagnostic == UINT32_MAX) { result = IOCDiagnosticResetResult::unavailable; break; }
        if (!(diagnostic & MPI2_DIAG_RESET_ADAPTER)) {
            const uint32_t doorbell = registers.read(MPI2_DOORBELL_OFFSET);
            if (doorbell == UINT32_MAX) { result = IOCDiagnosticResetResult::unavailable; break; }
            const uint32_t state = doorbell & MPI2_IOC_STATE_MASK;
            if (state == MPI2_IOC_STATE_READY && !(doorbell & MPI2_DOORBELL_USED)) {
                result = IOCDiagnosticResetResult::success; break;
            }
            if (state == MPI2_IOC_STATE_FAULT) { result = IOCDiagnosticResetResult::notReady; break; }
        }
        registers.pauseOneMillisecond();
    }
    registers.write(MPI2_WRITE_SEQUENCE_OFFSET, 0);
    return result;
}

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

// Recover only a confirmed FAULT state. READY is already safe; OPERATIONAL,
// RESET, and transitional states are left untouched. A PCI peer owner or a
// busy doorbell blocks the reset. The caller must still keep PCI bus mastering
// disabled until a later IOC_INIT has established new queue DMA mappings.
template <typename Registers>
IOCFaultRecoveryResult MPIRecoverFaultedIOCToReady(
    Registers &registers, uint16_t *faultCode = nullptr,
    unsigned ackTimeoutMs = 5000, unsigned readyTimeoutMs = 10000) {
    const uint32_t doorbell = registers.read(MPI2_DOORBELL_OFFSET);
    if (doorbell == UINT32_MAX) return IOCFaultRecoveryResult::unavailable;
    if (doorbell & MPI2_DOORBELL_USED) return IOCFaultRecoveryResult::busy;
    const uint32_t owner = (doorbell & MPI2_DOORBELL_WHO_INIT_MASK) >>
                           MPI2_DOORBELL_WHO_INIT_SHIFT;
    if (owner == MPI2_WHOINIT_PCI_PEER) return IOCFaultRecoveryResult::peerOwned;
    if ((doorbell & MPI2_IOC_STATE_MASK) != MPI2_IOC_STATE_FAULT)
        return IOCFaultRecoveryResult::notFaulted;
    if (faultCode)
        *faultCode = static_cast<uint16_t>(doorbell & MPI2_DOORBELL_FAULT_CODE_MASK);
    return MPIMessageUnitResetToReady(registers, ackTimeoutMs, readyTimeoutMs) ==
            IOCResetResult::success
        ? IOCFaultRecoveryResult::recovered
        : IOCFaultRecoveryResult::resetFailed;
}
