// SPDX-License-Identifier: BSD-2-Clause
#pragma once

#include <stdint.h>
#include <stddef.h>

#include "vendor/mpi2/mpi2_type.h"
#include "vendor/mpi2/mpi2.h"
#include "vendor/mpi2/mpi2_init.h"
#include <libkern/OSByteOrder.h>

inline bool MPTScsiIOCStatusAllowsCompletion(uint16_t iocStatus) {
    return iocStatus == MPI2_IOCSTATUS_SUCCESS ||
           iocStatus == MPI2_IOCSTATUS_SCSI_RECOVERED_ERROR ||
           iocStatus == MPI2_IOCSTATUS_SCSI_DATA_UNDERRUN;
}

inline bool MPTScsiStateAllowsCompletion(uint8_t scsiState) {
    return (scsiState & (MPI2_SCSI_STATE_NO_SCSI_STATUS |
                         MPI2_SCSI_STATE_TERMINATED |
                         MPI2_SCSI_STATE_AUTOSENSE_FAILED)) == 0;
}

struct MPTScsiCompletion {
    uint8_t scsiStatus = 0;
    uint8_t scsiState = 0;
    uint16_t iocStatus = 0;
    uint32_t iocLogInfo = 0;
    uint32_t transferCount = 0;
    uint32_t senseCount = 0;
    uint32_t responseInfo = 0;
};

inline bool MPTDecodeScsiReply(const void *frame, size_t frameCapacity,
                               MPTScsiCompletion &completion) {
    completion = {};
    if (!frame || frameCapacity < sizeof(MPI2_SCSI_IO_REPLY)) return false;
    const auto *reply = static_cast<const MPI2_SCSI_IO_REPLY *>(frame);
    const size_t messageBytes = static_cast<size_t>(reply->MsgLength) * 4;
    if (reply->Function != MPI2_FUNCTION_SCSI_IO_REQUEST ||
        messageBytes < sizeof(MPI2_SCSI_IO_REPLY) || messageBytes > frameCapacity) {
        return false;
    }
    completion.scsiStatus = reply->SCSIStatus;
    completion.scsiState = reply->SCSIState;
    completion.iocStatus = OSSwapLittleToHostInt16(reply->IOCStatus) &
                           MPI2_IOCSTATUS_MASK;
    completion.iocLogInfo = OSSwapLittleToHostInt32(reply->IOCLogInfo);
    completion.transferCount = OSSwapLittleToHostInt32(reply->TransferCount);
    completion.senseCount = OSSwapLittleToHostInt32(reply->SenseCount);
    completion.responseInfo = OSSwapLittleToHostInt32(reply->ResponseInfo);
    return true;
}

// An address reply must identify the request and fit the buffers that were
// actually submitted. An untrustworthy reply cannot release its DMA mapping.
inline bool MPTScsiReplyMatchesRequest(const void *frame, size_t frameCapacity,
                                      uint16_t deviceHandle, uint64_t dataBytes,
                                      size_t senseBytes) {
    MPTScsiCompletion completion{};
    if (!deviceHandle || !MPTDecodeScsiReply(frame, frameCapacity, completion))
        return false;
    const auto *reply = static_cast<const MPI2_SCSI_IO_REPLY *>(frame);
    return OSSwapLittleToHostInt16(reply->DevHandle) == deviceHandle &&
        completion.transferCount <= dataBytes && completion.senseCount <= senseBytes;
}
