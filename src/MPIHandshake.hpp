// SPDX-License-Identifier: BSD-2-Clause
#pragma once

#include <IOKit/IOLib.h>
#include <libkern/OSByteOrder.h>
#include <stdint.h>
#include <string.h>

#include "vendor/mpi2/mpi2_type.h"
#include "vendor/mpi2/mpi2.h"

enum class MPIHandshakeResult : uint8_t {
    success,
    unavailable,
    wrongState,
    busy,
    timeout,
    badReply,
    replyTooLarge,
    firmwareFault
};

// Synchronous MPI2 doorbell handshake, ported from FreeBSD mps_request_sync.
// Use only before IOC Init or for IOC commands that the firmware permits in
// handshake mode. This is not the operational request-queue transport.
template <typename Registers>
class MPIHandshake {
public:
    explicit MPIHandshake(Registers &registers) : registers_(registers) {}

    MPIHandshakeResult transact(const void *request, size_t requestBytes,
                                void *reply, size_t replyCapacity,
                                size_t &replyBytes, unsigned timeoutMs = 5000) {
        replyBytes = 0;
        if (!request || !reply || requestBytes < 4 || (requestBytes & 3) ||
            replyCapacity < 8 || (replyCapacity & 3) ||
            requestBytes / 4 > 0xFF) return MPIHandshakeResult::badReply;

        uint32_t doorbell = registers_.read(MPI2_DOORBELL_OFFSET);
        if (doorbell == UINT32_MAX) return MPIHandshakeResult::unavailable;
        if (doorbell & MPI2_DOORBELL_USED) return MPIHandshakeResult::busy;
        if ((doorbell & MPI2_IOC_STATE_MASK) != MPI2_IOC_STATE_READY) {
            return MPIHandshakeResult::wrongState;
        }

        memset(reply, 0, replyCapacity);
        // Bound the entire handshake, not each doorbell phase independently.
        // A per-phase timeout multiplied by request words can keep the
        // framework's synchronous Start RPC blocked for a minute or more.
        unsigned remainingMs = timeoutMs;
        registers_.write(MPI2_HOST_INTERRUPT_STATUS_OFFSET, 0);
        registers_.write(MPI2_DOORBELL_OFFSET,
            (MPI2_FUNCTION_HANDSHAKE << MPI2_DOORBELL_FUNCTION_SHIFT) |
            (static_cast<uint32_t>(requestBytes / 4) <<
             MPI2_DOORBELL_ADD_DWORDS_SHIFT));

        if (!waitInterrupt(MPI2_HIS_IOC2SYS_DB_STATUS, true, remainingMs)) {
            return failure_;
        }
        doorbell = registers_.read(MPI2_DOORBELL_OFFSET);
        if (doorbell == UINT32_MAX) return MPIHandshakeResult::unavailable;
        if (!(doorbell & MPI2_DOORBELL_USED)) return MPIHandshakeResult::badReply;
        registers_.write(MPI2_HOST_INTERRUPT_STATUS_OFFSET, 0);
        if (!waitInterrupt(MPI2_HIS_SYS2IOC_DB_STATUS, false, remainingMs)) {
            return failure_;
        }

        const auto *requestBytesPtr = static_cast<const uint8_t *>(request);
        for (size_t offset = 0; offset < requestBytes; offset += 4) {
            const uint32_t word = OSReadLittleInt32(requestBytesPtr, offset);
            registers_.write(MPI2_DOORBELL_OFFSET, word);
            if (!waitInterrupt(MPI2_HIS_SYS2IOC_DB_STATUS, false, remainingMs)) {
                return failure_;
            }
        }

        auto *reply16 = static_cast<uint16_t *>(reply);
        for (unsigned index = 0; index < 2; ++index) {
            if (!waitInterrupt(MPI2_HIS_IOC2SYS_DB_STATUS, true, remainingMs)) {
                return failure_;
            }
            reply16[index] = OSSwapHostToLittleInt16(static_cast<uint16_t>(
                registers_.read(MPI2_DOORBELL_OFFSET) & MPI2_DOORBELL_DATA_MASK));
            registers_.write(MPI2_HOST_INTERRUPT_STATUS_OFFSET, 0);
        }

        const auto *reply8 = static_cast<const uint8_t *>(reply);
        const size_t messageWords = reply8[2];
        if (messageWords < 2) return MPIHandshakeResult::badReply;
        const size_t totalHalfWords = messageWords * 2;
        const size_t writableHalfWords = replyCapacity / sizeof(uint16_t);
        const size_t consumeHalfWords = totalHalfWords > writableHalfWords
            ? writableHalfWords : totalHalfWords;
        for (size_t index = 2; index < consumeHalfWords; ++index) {
            if (!waitInterrupt(MPI2_HIS_IOC2SYS_DB_STATUS, true, remainingMs)) {
                return failure_;
            }
            reply16[index] = OSSwapHostToLittleInt16(static_cast<uint16_t>(
                registers_.read(MPI2_DOORBELL_OFFSET) & MPI2_DOORBELL_DATA_MASK));
            registers_.write(MPI2_HOST_INTERRUPT_STATUS_OFFSET, 0);
        }
        for (size_t index = consumeHalfWords; index < totalHalfWords; ++index) {
            if (!waitInterrupt(MPI2_HIS_IOC2SYS_DB_STATUS, true, remainingMs)) {
                return failure_;
            }
            (void)registers_.read(MPI2_DOORBELL_OFFSET);
            registers_.write(MPI2_HOST_INTERRUPT_STATUS_OFFSET, 0);
        }
        replyBytes = messageWords * 4;

        if (!waitInterrupt(MPI2_HIS_IOC2SYS_DB_STATUS, true, remainingMs)) {
            return failure_;
        }
        doorbell = registers_.read(MPI2_DOORBELL_OFFSET);
        registers_.write(MPI2_HOST_INTERRUPT_STATUS_OFFSET, 0);
        if (doorbell == UINT32_MAX) return MPIHandshakeResult::unavailable;
        if (doorbell & MPI2_DOORBELL_USED) return MPIHandshakeResult::badReply;
        if (replyBytes > replyCapacity) return MPIHandshakeResult::replyTooLarge;
        return MPIHandshakeResult::success;
    }

private:
    bool waitInterrupt(uint32_t mask, bool set, unsigned &remainingMs) {
        while (remainingMs) {
            const uint32_t status = registers_.read(MPI2_HOST_INTERRUPT_STATUS_OFFSET);
            const uint32_t doorbell = registers_.read(MPI2_DOORBELL_OFFSET);
            if (status == UINT32_MAX || doorbell == UINT32_MAX) {
                failure_ = MPIHandshakeResult::unavailable;
                return false;
            }
            if ((doorbell & MPI2_IOC_STATE_MASK) == MPI2_IOC_STATE_FAULT) {
                failure_ = MPIHandshakeResult::firmwareFault;
                return false;
            }
            if (((status & mask) != 0) == set) return true;
            IOSleep(1);
            --remainingMs;
        }
        failure_ = MPIHandshakeResult::timeout;
        return false;
    }

    Registers &registers_;
    MPIHandshakeResult failure_ = MPIHandshakeResult::timeout;
};
