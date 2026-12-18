// SPDX-License-Identifier: BSD-2-Clause
#pragma once

#include <IOKit/IOLib.h>
#include <os/log.h>
#include <stdint.h>

#include "MPIHandshake.hpp"
#include "MPTQueues.hpp"

static_assert(sizeof(MPI2_IOC_INIT_REQUEST) == 72, "IOC Init request layout");
static_assert(sizeof(MPI2_IOC_INIT_REPLY) == 20, "IOC Init reply layout");

enum class IOCInitResult : uint8_t {
    success,
    wrongState,
    queueAllocationFailed,
    handshakeFailed,
    firmwareRejected,
    transitionTimeout
};

// Moves an already-READY IOC into operational state. Any ambiguous error after
// sending IOC_INIT retains its DMA pages: the IOC may have started using them.
template <typename Registers, typename QueueStorage>
class IOCInitializer {
public:
    IOCInitializer(Registers &registers, QueueStorage &queues)
        : registers_(registers), queues_(queues) {}

    IOCInitResult initialize(const MPI2_IOC_FACTS_REPLY &facts) {
        const uint32_t doorbell = registers_.read(MPI2_DOORBELL_OFFSET);
        if (doorbell == UINT32_MAX ||
            (doorbell & MPI2_IOC_STATE_MASK) != MPI2_IOC_STATE_READY ||
            (doorbell & MPI2_DOORBELL_USED)) {
            os_log(OS_LOG_DEFAULT, "H200 MPI_INIT: precondition doorbell=%08x", doorbell);
            return IOCInitResult::wrongState;
        }
        const int queueResult = queues_.allocate(facts);
        if (queueResult != 0) {
            os_log(OS_LOG_DEFAULT, "H200 MPI_INIT: queue allocation failed stage=%d credits=%u requestWords=%u replyWords=%u postDepth=%u",
                queueResult, facts.RequestCredit, facts.IOCRequestFrameSize, facts.ReplyFrameSize,
                facts.MaxReplyDescriptorPostQueueDepth);
            return IOCInitResult::queueAllocationFailed;
        }
        if (!queues_.addressesFit32Bits()) {
            os_log(OS_LOG_DEFAULT, "H200 MPI_INIT: queue DMA address exceeds 32 bits");
            queues_.release();
            return IOCInitResult::queueAllocationFailed;
        }

        MPI2_IOC_INIT_REQUEST request{};
        queues_.prepareInit(facts, request);
        os_log(OS_LOG_DEFAULT,
            "H200 MPI_INIT: queues req=%08x free=%08x post=%08x reqWords=%u freeDepth=%u postDepth=%u firstFree=%08x",
            static_cast<uint32_t>(queues_.requestAddress()),
            static_cast<uint32_t>(queues_.freeAddress()),
            static_cast<uint32_t>(queues_.postAddress()),
            queues_.requestFrameSizeWords(), queues_.freeQueueDepth(),
            queues_.postQueueDepth(), queues_.firstReplyFrameAddress());
        MPIHandshake<Registers> handshake(registers_);
        bool gotSuccessReply = false;
        for (unsigned attempt = 0; attempt < 5; ++attempt) {
            MPI2_IOC_INIT_REPLY reply{};
            size_t replyBytes = 0;
            const auto handshakeResult = handshake.transact(
                &request, sizeof(request), &reply, sizeof(reply), replyBytes);
            if (handshakeResult != MPIHandshakeResult::success ||
                replyBytes < sizeof(reply) || reply.Function != MPI2_FUNCTION_IOC_INIT) {
                os_log(OS_LOG_DEFAULT, "H200 MPI_INIT: handshake=%u replyBytes=%u function=%u doorbell=%08x",
                    static_cast<unsigned>(handshakeResult), static_cast<unsigned>(replyBytes),
                    reply.Function, registers_.read(MPI2_DOORBELL_OFFSET));
                retainForRecovery_ = true;
                return IOCInitResult::handshakeFailed;
            }

            if ((OSSwapLittleToHostInt16(reply.IOCStatus) & MPI2_IOCSTATUS_MASK) ==
                MPI2_IOCSTATUS_SUCCESS) {
                gotSuccessReply = true;
                break;
            }

            const uint32_t state = registers_.read(MPI2_DOORBELL_OFFSET);
            os_log(OS_LOG_DEFAULT, "H200 MPI_INIT: firmware status=%04x logInfo=%08x doorbell=%08x attempt=%u",
                OSSwapLittleToHostInt16(reply.IOCStatus), OSSwapLittleToHostInt32(reply.IOCLogInfo),
                state, attempt);
            if (state == UINT32_MAX ||
                (state & MPI2_IOC_STATE_MASK) != MPI2_IOC_STATE_READY) {
                retainForRecovery_ = true;
                return IOCInitResult::firmwareRejected;
            }
            if (attempt != 4) IOSleep(1);
        }
        if (!gotSuccessReply) {
            queues_.release();
            return IOCInitResult::firmwareRejected;
        }

        bool operational = false;
        for (unsigned elapsed = 0; elapsed < 10000; ++elapsed) {
            const uint32_t state = registers_.read(MPI2_DOORBELL_OFFSET);
            if (state == UINT32_MAX) break;
            if ((state & MPI2_IOC_STATE_MASK) == MPI2_IOC_STATE_OPERATIONAL) {
                operational = true;
                break;
            }
            if ((state & MPI2_IOC_STATE_MASK) == MPI2_IOC_STATE_FAULT) break;
            IOSleep(1);
        }
        if (!operational) {
            os_log(OS_LOG_DEFAULT, "H200 MPI_INIT: operational transition timeout doorbell=%08x",
                registers_.read(MPI2_DOORBELL_OFFSET));
            retainForRecovery_ = true;
            return IOCInitResult::transitionTimeout;
        }

        // The IOC resets both indices during IOC_INIT. The free ring is full
        // except for its mandatory empty slot; the post ring starts at zero.
        // Clear any status latched by the handshake/IOC_INIT transition before
        // entering the operational request-queue path, as FreeBSD mps does at
        // the end of its synchronous handshake transactions.
        registers_.write(MPI2_HOST_INTERRUPT_STATUS_OFFSET, 0);
        registers_.write(MPI2_REPLY_FREE_HOST_INDEX_OFFSET,
                         queues_.freeQueueDepth() - 1);
        registers_.write(MPI2_REPLY_POST_HOST_INDEX_OFFSET, 0);
        os_log(OS_LOG_DEFAULT,
            "H200 MPI_INIT: operational queues HIS=%08x free=%u/%u post=%u/%u readback=%u/%u",
            registers_.read(MPI2_HOST_INTERRUPT_STATUS_OFFSET),
            queues_.freeQueueDepth() - 1, queues_.freeQueueDepth(), 0,
            queues_.postQueueDepth(),
            registers_.read(MPI2_REPLY_FREE_HOST_INDEX_OFFSET),
            registers_.read(MPI2_REPLY_POST_HOST_INDEX_OFFSET));
        initialized_ = true;
        retainForRecovery_ = false;
        return IOCInitResult::success;
    }

    bool initialized() const { return initialized_; }
    bool retainsDmaForRecovery() const { return retainForRecovery_; }

    // Caller may free the DMA pool only after a reset has been independently
    // confirmed to have stopped all bus mastering by the IOC.
    bool releaseAfterConfirmedReset() {
        const uint32_t state = registers_.read(MPI2_DOORBELL_OFFSET) &
                               MPI2_IOC_STATE_MASK;
        // RESET is transitional; only READY proves the IOC has completed its
        // reset sequence and can no longer consume the old queue addresses.
        if (state != MPI2_IOC_STATE_READY) {
            return false;
        }
        queues_.release();
        initialized_ = false;
        retainForRecovery_ = false;
        return true;
    }

private:
    Registers &registers_;
    QueueStorage &queues_;
    bool initialized_ = false;
    bool retainForRecovery_ = false;
};
