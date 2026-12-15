// SPDX-License-Identifier: BSD-2-Clause
#pragma once

#include <IOKit/IODMACommand.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/scsi/SCSITask.h>
#include <libkern/OSByteOrder.h>
#include <stdint.h>

#include "vendor/mpi2/mpi2_type.h"
#include "vendor/mpi2/mpi2.h"

// Per-command DMA mapping for a SCSI task buffer. IOSCSIParallelInterfaceController
// provides each task's IODMACommand; Apple documents that the HBA must prepare
// and complete it without replacing its memory descriptor.
// Chaining is intentionally reported to the caller; silently truncating an
// SGL would let the HBA DMA the wrong ranges.
class KextDataDma {
public:
    KextDataDma() = default;
    KextDataDma(const KextDataDma &) = delete;
    KextDataDma &operator=(const KextDataDma &) = delete;
    ~KextDataDma() { complete(); }

    IOReturn prepare(IODMACommand *taskCommand, UInt64 offset, UInt64 length,
                     UInt8 taskDirection, IODMACommand::Segment64 *segments,
                     UInt32 segmentCapacity, UInt32 &segmentCount) {
        complete();
        segmentCount = 0;
        if (!taskCommand || !segments || !segmentCapacity || !length) {
            return kIOReturnBadArgument;
        }

        IODirection dmaDirection;
        if (taskDirection == kSCSIDataTransfer_FromInitiatorToTarget) {
            // Host memory to HBA.
            dmaDirection = kIODirectionOut;
        } else if (taskDirection == kSCSIDataTransfer_FromTargetToInitiator) {
            // HBA to host memory.
            dmaDirection = kIODirectionIn;
        } else {
            return kIOReturnBadArgument;
        }

        command_ = taskCommand;
        IOReturn result = command_->prepare(offset, length);
        if (result != kIOReturnSuccess) {
            complete();
            return result;
        }
        prepared_ = true;
        direction_ = dmaDirection;

        UInt64 cursor = 0;
        UInt32 capacity = segmentCapacity;
        result = command_->genIOVMSegments(storeSegment, &cursor, segments, &capacity);
        // genIOVMSegments reports kIOReturnOverrun when it reaches the end of
        // the descriptor; that is normal only when the requested length was
        // fully covered. If cursor is short, the caller's SGE array was too small.
        if ((result != kIOReturnSuccess &&
             !(result == kIOReturnOverrun && cursor == length)) ||
            cursor != length || !capacity) {
            complete();
            return (result == kIOReturnSuccess || result == kIOReturnOverrun)
                ? kIOReturnOverrun : result;
        }
        segmentCount = capacity;
        length_ = length;
        return kIOReturnSuccess;
    }

    void complete() {
        if (command_) {
            if (prepared_) command_->complete();
        }
        command_ = nullptr;
        prepared_ = false;
        direction_ = kIODirectionNone;
        length_ = 0;
    }

    IODirection direction() const { return direction_; }
    UInt64 length() const { return length_; }

    static bool encodeSimple64(const IODMACommand::Segment64 &segment,
                               UInt8 taskDirection, bool final,
                               MPI2_SGE_SIMPLE_UNION &sge) {
        if (!segment.fLength || segment.fLength > MPI2_SGE_LENGTH_MASK ||
            (taskDirection != kSCSIDataTransfer_FromInitiatorToTarget &&
             taskDirection != kSCSIDataTransfer_FromTargetToInitiator)) {
            return false;
        }
        UInt32 flags = MPI2_SGE_FLAGS_SIMPLE_ELEMENT |
                       MPI2_SGE_FLAGS_64_BIT_ADDRESSING;
        if (taskDirection == kSCSIDataTransfer_FromTargetToInitiator)
            flags |= MPI2_SGE_FLAGS_IOC_TO_HOST;
        else flags |= MPI2_SGE_FLAGS_HOST_TO_IOC;
        if (final) flags |= MPI2_SGE_FLAGS_LAST_ELEMENT |
                            MPI2_SGE_FLAGS_END_OF_BUFFER |
                            MPI2_SGE_FLAGS_END_OF_LIST;
        sge.FlagsLength = OSSwapHostToLittleInt32(
            (flags << MPI2_SGE_FLAGS_SHIFT) |
            static_cast<UInt32>(segment.fLength & MPI2_SGE_LENGTH_MASK));
        sge.u.Address64.Low = OSSwapHostToLittleInt32(
            static_cast<UInt32>(segment.fIOVMAddr));
        sge.u.Address64.High = OSSwapHostToLittleInt32(
            static_cast<UInt32>(segment.fIOVMAddr >> 32));
        return true;
    }

    static void encodeNullSimple64(UInt8 taskDirection,
                                   MPI2_SGE_SIMPLE_UNION &sge) {
        UInt32 flags = MPI2_SGE_FLAGS_SIMPLE_ELEMENT |
                       MPI2_SGE_FLAGS_LAST_ELEMENT |
                       MPI2_SGE_FLAGS_END_OF_BUFFER |
                       MPI2_SGE_FLAGS_END_OF_LIST |
                       MPI2_SGE_FLAGS_64_BIT_ADDRESSING;
        if (taskDirection == kSCSIDataTransfer_FromTargetToInitiator) {
            flags |= MPI2_SGE_FLAGS_IOC_TO_HOST;
        } else {
            flags |= MPI2_SGE_FLAGS_HOST_TO_IOC;
        }
        sge.FlagsLength = OSSwapHostToLittleInt32(flags << MPI2_SGE_FLAGS_SHIFT);
        sge.u.Address64.Low = 0;
        sge.u.Address64.High = 0;
    }

private:
    static bool storeSegment(IODMACommand *, IODMACommand::Segment64 segment,
                             void *output, UInt32 index) {
        static_cast<IODMACommand::Segment64 *>(output)[index] = segment;
        return true;
    }

    IODMACommand *command_ = nullptr;
    IODirection direction_ = kIODirectionNone;
    UInt64 length_ = 0;
    bool prepared_ = false;
};
