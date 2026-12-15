// SPDX-License-Identifier: BSD-2-Clause
#pragma once

#include <stdint.h>
#include "vendor/mpi2/mpi2_type.h"
#include "vendor/mpi2/mpi2.h"
#include "vendor/mpi2/mpi2_ioc.h"

static_assert(sizeof(MPI2_IOC_FACTS_REQUEST) == 12, "MPI2 request layout");
static_assert(sizeof(MPI2_IOC_FACTS_REPLY) == 64, "MPI2 reply layout");
static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__, "Little-endian host required");

enum class FactsResult {
    success,
    unavailable,
    notReady,
    busy,
    timeout,
    fault,
    badReply,
    firmwareError
};

// PIO handshake following FreeBSD mps_request_sync. No DMA or IOC reset.
template <typename Registers>
class IOCFactsReader {
public:
    explicit IOCFactsReader(Registers &registers) : registers(registers) {}

    FactsResult read(MPI2_IOC_FACTS_REPLY &reply) {
        const auto initial = registers.read(MPI2_DOORBELL_OFFSET);
        if (initial == UINT32_MAX) {
            return FactsResult::unavailable;
        }
        if ((initial & MPI2_DOORBELL_USED) ||
            ((initial & MPI2_DOORBELL_WHO_INIT_MASK) >> MPI2_DOORBELL_WHO_INIT_SHIFT) == MPI2_WHOINIT_PCI_PEER) {
            return FactsResult::busy;
        }
        if ((initial & MPI2_IOC_STATE_MASK) != MPI2_IOC_STATE_READY) {
            return FactsResult::notReady;
        }

        clearInterruptStatus();
        constexpr auto requestWords = sizeof(MPI2_IOC_FACTS_REQUEST) / sizeof(uint32_t);
        registers.write(MPI2_DOORBELL_OFFSET,
            (MPI2_FUNCTION_HANDSHAKE << MPI2_DOORBELL_FUNCTION_SHIFT) |
            (requestWords << MPI2_DOORBELL_ADD_DWORDS_SHIFT));

        if (!waitFor(MPI2_HIS_IOC2SYS_DB_STATUS, true)) {
            return failure;
        }
        if (!(registers.read(MPI2_DOORBELL_OFFSET) & MPI2_DOORBELL_USED)) {
            return FactsResult::badReply;
        }
        clearInterruptStatus();
        if (!waitFor(MPI2_HIS_SYS2IOC_DB_STATUS, false)) {
            return failure;
        }

        constexpr uint32_t request[] = {MPI2_FUNCTION_IOC_FACTS << 24, 0, 0};
        static_assert(sizeof(request) == sizeof(MPI2_IOC_FACTS_REQUEST), "Request length");
        for (auto word : request) {
            registers.write(MPI2_DOORBELL_OFFSET, word);
            if (!waitFor(MPI2_HIS_SYS2IOC_DB_STATUS, false)) {
                return failure;
            }
        }

        reply = {};
        auto *bytes = reinterpret_cast<uint8_t *>(&reply);
        unsigned replyWords = 2;
        for (unsigned index = 0; index < replyWords; ++index) {
            if (!waitFor(MPI2_HIS_IOC2SYS_DB_STATUS, true)) {
                return failure;
            }
            const auto word = registers.read(MPI2_DOORBELL_OFFSET) & MPI2_DOORBELL_DATA_MASK;
            clearInterruptStatus();

            const unsigned offset = index * 2;
            if (offset < sizeof(reply)) {
                bytes[offset] = static_cast<uint8_t>(word);
                bytes[offset + 1] = static_cast<uint8_t>(word >> 8);
            }
            if (index == 1 && reply.MsgLength > 0) {
                replyWords = static_cast<unsigned>(reply.MsgLength) * 2;
            }
        }

        if (!waitFor(MPI2_HIS_IOC2SYS_DB_STATUS, true)) {
            return failure;
        }
        const auto end = registers.read(MPI2_DOORBELL_OFFSET);
        clearInterruptStatus();
        if ((end & MPI2_DOORBELL_USED) || reply.Function != MPI2_FUNCTION_IOC_FACTS ||
            replyWords < 10) {
            return FactsResult::badReply;
        }
        if ((reply.IOCStatus & MPI2_IOCSTATUS_MASK) != MPI2_IOCSTATUS_SUCCESS) {
            return FactsResult::firmwareError;
        }
        // Consume extensions on the wire, but require every field used by the probe.
        return replyWords >= 28 ? FactsResult::success : FactsResult::badReply;
    }

private:
    void clearInterruptStatus() {
        registers.write(MPI2_HOST_INTERRUPT_STATUS_OFFSET, 0);
    }

    bool waitFor(uint32_t mask, bool set) {
        for (;;) {
            const auto status = registers.read(MPI2_HOST_INTERRUPT_STATUS_OFFSET);
            const auto doorbell = registers.read(MPI2_DOORBELL_OFFSET);
            if (status == UINT32_MAX || doorbell == UINT32_MAX) {
                failure = FactsResult::unavailable;
                return false;
            }
            if ((doorbell & MPI2_IOC_STATE_MASK) == MPI2_IOC_STATE_FAULT) {
                failure = FactsResult::fault;
                return false;
            }
            if (((status & mask) != 0) == set) {
                return true;
            }
            if (pollsRemaining == 0) {
                failure = FactsResult::timeout;
                return false;
            }
            --pollsRemaining;
            registers.pauseOneMillisecond();
        }
    }

    Registers &registers;
    unsigned pollsRemaining = 2000;
    FactsResult failure = FactsResult::timeout;
};
