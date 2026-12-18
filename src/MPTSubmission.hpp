// SPDX-License-Identifier: BSD-2-Clause
#pragma once

#include <IOKit/IOLib.h>
#include <libkern/OSByteOrder.h>
#include <stdint.h>
#include <string.h>

#include "MPTCommandSlots.hpp"
#include "MPTRequestPoster.hpp"
#include "MPTQueues.hpp"

class OSObject;

enum class MPTSubmitResult : uint8_t {
    success,
    noCommandSlot,
    invalidRequest
};

// Joins the already-prepared request frame, SMID table, and MMIO poster.
// The caller must gate this method and keep its per-task DMA mapping alive.
template <typename QueueStorage, typename Registers>
class MPTSubmission {
public:
    MPTSubmission(QueueStorage &queues, MPTCommandSlots &slots,
                  MPTRequestPoster<Registers> &poster)
        : queues_(queues), slots_(slots), poster_(poster) {}

    MPTSubmitResult submit(OSObject *task, uint16_t deviceHandle,
                           const MPI2_SCSI_IO_REQUEST &request,
                           uint8_t msixIndex, uint16_t &smid) {
        smid = 0;
        if (!task || !deviceHandle ||
            request.Function != MPI2_FUNCTION_SCSI_IO_REQUEST ||
            OSSwapLittleToHostInt16(request.DevHandle) != deviceHandle) {
            return MPTSubmitResult::invalidRequest;
        }
        if (!slots_.acquire(task, smid)) return MPTSubmitResult::noCommandSlot;

        const MPTSubmitResult result = postAcquired(smid, deviceHandle, request, msixIndex);
        if (result != MPTSubmitResult::success) {
            slots_.cancel(smid);
            smid = 0;
        }
        return result;
    }

    MPTSubmitResult postAcquired(uint16_t smid, uint16_t deviceHandle,
                                 const MPI2_SCSI_IO_REQUEST &request,
                                 uint8_t msixIndex) {
        if (!deviceHandle || request.Function != MPI2_FUNCTION_SCSI_IO_REQUEST ||
            OSSwapLittleToHostInt16(request.DevHandle) != deviceHandle) {
            return MPTSubmitResult::invalidRequest;
        }

        MPI2_SCSI_IO_REQUEST *frame = queues_.requestFrame(smid);
        MPI2_REQUEST_DESCRIPTOR_UNION descriptor{};
        if (!frame || !slots_.makeRequestDescriptor(smid, deviceHandle,
                                                     msixIndex, descriptor)) {
            return MPTSubmitResult::invalidRequest;
        }

        memset(frame, 0, queues_.requestFrameSizeBytes());
        memcpy(frame, &request, sizeof(request));
        __sync_synchronize();
        if (!queues_.syncForDevice(frame, queues_.requestFrameSizeBytes()))
            return MPTSubmitResult::invalidRequest;
        poster_.post(descriptor);
        return MPTSubmitResult::success;
    }

private:
    QueueStorage &queues_;
    MPTCommandSlots &slots_;
    MPTRequestPoster<Registers> &poster_;
};
