// SPDX-License-Identifier: BSD-2-Clause
#pragma once

#include <stdint.h>
#include <stddef.h>
#include <string.h>

#include <libkern/OSByteOrder.h>

#include "vendor/mpi2/mpi2_type.h"
#include "vendor/mpi2/mpi2.h"
#include "vendor/mpi2/mpi2_init.h"

enum class MPTTaskManagementResult : uint8_t {
    success,
    invalidArgument,
    malformedReply,
    rejected
};

class MPTTaskManagement {
public:
    static constexpr uint64_t kMaximumLogicalUnitNumber = 0xFFFFFF;

    static bool buildHighPriorityDescriptor(
        uint16_t smid, MPI2_REQUEST_DESCRIPTOR_UNION &descriptor) {
        if (!smid) return false;
        memset(&descriptor, 0, sizeof(descriptor));
        descriptor.HighPriority.RequestFlags =
            MPI2_REQ_DESCRIPT_FLAGS_HIGH_PRIORITY;
        descriptor.HighPriority.SMID = OSSwapHostToLittleInt16(smid);
        return true;
    }

    static bool encodeLUN(uint64_t lun, uint8_t bytes[8]) {
        if (!bytes || lun > kMaximumLogicalUnitNumber) return false;
        memset(bytes, 0, 8);
        if (lun <= 0xFF) {
            bytes[1] = static_cast<uint8_t>(lun);
        } else if (lun <= 0x3FFF) {
            bytes[0] = static_cast<uint8_t>(0x40 | (lun >> 8));
            bytes[1] = static_cast<uint8_t>(lun);
        } else {
            bytes[0] = 0xD2; // extended flat-space addressing, 3-byte value
            bytes[1] = static_cast<uint8_t>(lun >> 16);
            bytes[2] = static_cast<uint8_t>(lun >> 8);
            bytes[3] = static_cast<uint8_t>(lun);
        }
        return true;
    }

    static bool build(MPI2_SCSI_TASK_MANAGE_REQUEST &request,
                      uint16_t deviceHandle, uint8_t taskType, uint64_t lun,
                      uint16_t taskSMID = 0) {
        const bool validType =
            taskType == MPI2_SCSITASKMGMT_TASKTYPE_ABORT_TASK ||
            taskType == MPI2_SCSITASKMGMT_TASKTYPE_ABRT_TASK_SET ||
            taskType == MPI2_SCSITASKMGMT_TASKTYPE_TARGET_RESET ||
            taskType == MPI2_SCSITASKMGMT_TASKTYPE_LOGICAL_UNIT_RESET ||
            taskType == MPI2_SCSITASKMGMT_TASKTYPE_CLEAR_TASK_SET ||
            taskType == MPI2_SCSITASKMGMT_TASKTYPE_QUERY_TASK ||
            taskType == MPI2_SCSITASKMGMT_TASKTYPE_CLR_ACA ||
            taskType == MPI2_SCSITASKMGMT_TASKTYPE_QRY_TASK_SET ||
            taskType == MPI2_SCSITASKMGMT_TASKTYPE_QRY_ASYNC_EVENT;
        if (!deviceHandle || !validType ||
            (taskType == MPI2_SCSITASKMGMT_TASKTYPE_ABORT_TASK && !taskSMID)) {
            return false;
        }
        memset(&request, 0, sizeof(request));
        request.DevHandle = OSSwapHostToLittleInt16(deviceHandle);
        request.Function = MPI2_FUNCTION_SCSI_TASK_MGMT;
        request.TaskType = taskType;
        if (taskType == MPI2_SCSITASKMGMT_TASKTYPE_TARGET_RESET) {
            request.MsgFlags = MPI2_SCSITASKMGMT_MSGFLAGS_LINK_RESET;
            lun = 0;
        }
        if (!encodeLUN(lun, request.LUN)) return false;
        request.TaskMID = OSSwapHostToLittleInt16(taskSMID);
        return true;
    }

    static MPTTaskManagementResult decodeReply(
        const void *frame, size_t capacity,
        MPI2_SCSI_TASK_MANAGE_REPLY &reply) {
        if (!frame || capacity < sizeof(reply))
            return MPTTaskManagementResult::malformedReply;
        memcpy(&reply, frame, sizeof(reply));
        const size_t messageBytes = static_cast<size_t>(reply.MsgLength) * 4;
        if (reply.Function != MPI2_FUNCTION_SCSI_TASK_MGMT ||
            messageBytes < sizeof(reply) || messageBytes > capacity) {
            return MPTTaskManagementResult::malformedReply;
        }
        if ((OSSwapLittleToHostInt16(reply.IOCStatus) & MPI2_IOCSTATUS_MASK) !=
                MPI2_IOCSTATUS_SUCCESS ||
            (reply.ResponseCode != MPI2_SCSITASKMGMT_RSP_TM_COMPLETE &&
             reply.ResponseCode != MPI2_SCSITASKMGMT_RSP_TM_SUCCEEDED)) {
            return MPTTaskManagementResult::rejected;
        }
        return MPTTaskManagementResult::success;
    }

    static MPTTaskManagementResult decodeReplyFor(
        const void *frame, size_t capacity, uint16_t deviceHandle,
        uint8_t taskType, MPI2_SCSI_TASK_MANAGE_REPLY &reply) {
        const auto result = decodeReply(frame, capacity, reply);
        if (result == MPTTaskManagementResult::malformedReply) return result;
        if (OSSwapLittleToHostInt16(reply.DevHandle) != deviceHandle ||
            reply.TaskType != taskType)
            return MPTTaskManagementResult::malformedReply;
        return result;
    }
};
