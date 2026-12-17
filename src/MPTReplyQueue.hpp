// SPDX-License-Identifier: BSD-2-Clause
#pragma once

#include <libkern/OSByteOrder.h>
#include <stdint.h>
#include <string.h>

#include "vendor/mpi2/mpi2_type.h"
#include "vendor/mpi2/mpi2.h"

enum class MPTReplyKind : uint8_t { empty, scsiSuccess, addressReply, unsupported };

struct MPTReply {
    MPTReplyKind kind = MPTReplyKind::empty;
    uint16_t smid = 0;
    uint8_t msixIndex = 0;
    uint32_t replyFrameAddress = 0;
    void *frame = nullptr;
};

// Software consumer for the MPI2 reply descriptor post queue. Run from the
// controller workloop after interrupt filtering; caller serializes access.
template <typename QueueStorage>
class MPTReplyQueue {
public:
    explicit MPTReplyQueue(QueueStorage &storage) : storage_(storage) {}

    MPTReply pop() {
        MPTReply result;
        auto *ring = storage_.replyPostQueue();
        const unsigned depth = storage_.postQueueDepth();
        if (!ring || !depth || index_ >= depth) {
            result.kind = MPTReplyKind::unsupported;
            return result;
        }

        auto *ringBytes = reinterpret_cast<volatile void *>(ring);
        const uint64_t raw = OSReadLittleInt64(ringBytes, index_ * sizeof(uint64_t));
        if (raw == UINT64_MAX) return result;
        __sync_synchronize();
        OSWriteLittleInt64(ringBytes, index_ * sizeof(uint64_t), UINT64_MAX);

        MPI2_REPLY_DESCRIPTORS_UNION descriptor{};
        memcpy(&descriptor, &raw, sizeof(descriptor));

        const uint8_t flags = descriptor.Default.ReplyFlags &
                            MPI2_RPY_DESCRIPT_FLAGS_TYPE_MASK;
        result.msixIndex = descriptor.Default.MSIxIndex;
        // The SMID occupies the same offset in the MPI2 descriptor variants.
        // Preserve it for an unsupported descriptor so the caller can fail
        // that task instead of silently leaking its command slot.
        result.smid = OSSwapLittleToHostInt16(
            descriptor.Default.DescriptorTypeDependent1);
        if (flags == MPI2_RPY_DESCRIPT_FLAGS_SCSI_IO_SUCCESS) {
            result.kind = MPTReplyKind::scsiSuccess;
        } else if (flags == MPI2_RPY_DESCRIPT_FLAGS_ADDRESS_REPLY) {
            result.kind = MPTReplyKind::addressReply;
            result.replyFrameAddress = OSSwapLittleToHostInt32(
                descriptor.AddressReply.ReplyFrameAddress);
            if (!storage_.resolveReplyFrame(result.replyFrameAddress, result.frame)) {
                result.kind = MPTReplyKind::unsupported;
                result.frame = nullptr;
            }
        } else {
            result.kind = MPTReplyKind::unsupported;
        }

        // The IOC cannot reuse this descriptor until the updated host index is
        // posted. Mark it unused before exposing that index, as Linux mpt3sas.
        if (++index_ >= depth) index_ = 0;
        return result;
    }

    bool recycle(const MPTReply &reply) {
        if (reply.kind != MPTReplyKind::addressReply || !reply.frame) return false;
        return storage_.recycleReplyFrame(reply.replyFrameAddress);
    }

    unsigned index() const { return index_; }

    uint64_t pendingDescriptor() const {
        auto *ring = storage_.replyPostQueue();
        const unsigned depth = storage_.postQueueDepth();
        if (!ring || !depth || index_ >= depth) return UINT64_MAX;
        auto *ringBytes = reinterpret_cast<volatile void *>(ring);
        return OSReadLittleInt64(ringBytes, index_ * sizeof(uint64_t));
    }

    // The IOC and its new post ring both start at zero after a confirmed reset.
    // The caller must have stopped all consumers and confirmed the IOC reset.
    void resetAfterConfirmedIOCReset() { index_ = 0; }

private:
    QueueStorage &storage_;
    unsigned index_ = 0;
};
