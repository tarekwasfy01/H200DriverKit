// SPDX-License-Identifier: BSD-2-Clause
#pragma once
#include <SCSIControllerDriverKit/IOUserSCSIParallelInterfaceController.h>
#include <time.h>
#include "DriverKitDmaBuffer.hpp"
#include "DriverKitPciRegisters.hpp"
#include "MPTControllerSession.hpp"
#include "MPTScsiRequest.hpp"
#include "MPTScsiReply.hpp"
#include "MPTReadOnlyPolicy.hpp"

using H200DriverKitSession = MPTControllerSession<DriverKitPciRegisters, DriverKitDmaBuffer>;
static constexpr uint64_t kH200DiagnosticTransferBytes = 4096;

// All calls must run on one serial DriverKit dispatch queue. The framework owns
// the DMA segment in fBufferIOVMAddr until the completion action is invoked.
class DriverKitScsiTasks {
    struct Task {
        OSAction *action = nullptr;
        uint64_t identifier = 0;
        uint64_t requested = 0;
        uint16_t handle = 0;
        SCSITargetIdentifier target = 0;
        uint64_t tag = 0;
        uint64_t deadline = 0;
        uint8_t opcode = 0;
        uint8_t lun[8]{};
    };
public:
    explicit DriverKitScsiTasks(H200DriverKitSession &session) : session_(session) {}
    DriverKitScsiTasks(const DriverKitScsiTasks &) = delete;
    DriverKitScsiTasks &operator=(const DriverKitScsiTasks &) = delete;

    bool submit(const SCSIUserParallelTask &request, OSAction *action) {
        if (!session_.running() || !action || request.version != kScsiUserParallelTaskCurrentVersion1 ||
            request.fTargetID == 0 || request.fTargetID >= 128 ||
            request.fRequestedTransferCount > kH200DiagnosticTransferBytes ||
            session_.slots().activeCount() != 0 ||
            (request.fRequestedTransferCount && !request.fBufferIOVMAddr)) return false;
        const auto &target = session_.targets()[request.fTargetID];
        // Initial hardware builds are strictly read-only. The target property
        // never widens the CDB policy; unknown/vendor commands fail closed.
        if (!target.eligibleSCSITarget() ||
            !MPTReadOnlyTransferAllowed(request.fCommandDescriptorBlock, request.fCommandSize,
                request.fTransferDirection, request.fRequestedTransferCount))
            return false;
        MPTScsiDmaSegment segments[kMPT2MaximumSGLSegments]{};
        uint32_t segmentCount = 0;
        if (!MPTSplitContiguousSCSIDMA(request.fBufferIOVMAddr,
                request.fRequestedTransferCount, segments,
                kMPT2MaximumSGLSegments, segmentCount)) return false;
        uint16_t smid = 0;
        // Reserve a stable table entry before acquiring the SMID.
        Task *task = nullptr;
        for (auto &entry : tasks_) if (!entry.action) { task = &entry; break; }
        if (!task || !session_.slots().acquire(task, smid)) return false;
        auto &queues = session_.queues();
        MPI2_SCSI_IO_REQUEST frame{};
        auto built = MPTScsiRequestBuilder::build(frame, target.handle,
            request.fCommandDescriptorBlock, request.fCommandSize, request.fLogicalUnitBytes,
            static_cast<uint8_t>(request.fTaskAttribute), request.fTransferDirection,
            request.fRequestedTransferCount, queues.senseBufferAddress(smid),
            static_cast<uint8_t>(queues.senseBufferSize()),
            segmentCount ? segments : nullptr, segmentCount, queues.chainBuffer(smid),
            queues.chainBufferAddress(smid), queues.chainBufferSize());
        if (built != ScsiRequestBuildResult::success) {
            session_.slots().cancel(smid);
            return false;
        }
        if (request.fRequestedTransferCount &&
            !queues.syncForDevice(queues.chainBuffer(smid), queues.chainBufferSize())) {
            session_.slots().cancel(smid);
            return false;
        }
        action->retain();
        *task = {};
        task->action = action;
        task->identifier = request.fControllerTaskIdentifier;
        task->requested = request.fRequestedTransferCount;
        task->handle = target.handle;
        task->target = request.fTargetID;
        task->tag = request.fTaskTagIdentifier;
        task->opcode = request.fCommandSize ? request.fCommandDescriptorBlock[0] : 0;
        memcpy(task->lun, request.fLogicalUnitBytes, sizeof(task->lun));
        const uint64_t timeoutMs = request.fTimeoutInMilliSec ? request.fTimeoutInMilliSec : 60000;
        const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        const uint64_t duration = timeoutMs * 1000000ULL;
        task->deadline = now > UINT64_MAX - duration ? UINT64_MAX : now + duration;
        if (session_.submission().postAcquired(smid, target.handle, frame, 0) !=
            MPTSubmitResult::success) {
            task->action->release();
            *task = {};
            session_.slots().cancel(smid);
            return false;
        }
        os_log(OS_LOG_DEFAULT,
            "H200 diagnostic submit smid=%u task=%llu target=%llu bytes=%llu dma=%016llx",
            smid, static_cast<unsigned long long>(task->identifier),
            static_cast<unsigned long long>(task->target),
            static_cast<unsigned long long>(task->requested),
            static_cast<unsigned long long>(request.fBufferIOVMAddr));
        return true;
    }

    bool hasExpired(uint64_t now) const {
        for (const auto &task : tasks_)
            if (task.action && now >= task.deadline) return true;
        return false;
    }

    uint16_t findSMID(uint64_t target, const uint8_t lun[8], uint64_t tag) const {
        const auto &slots = session_.slots();
        for (uint16_t smid = slots.firstSMID(); smid <= slots.lastSMID(); ++smid) {
            void *candidate = slots.taskForSMID(smid);
            for (const auto &task : tasks_)
                if (candidate == &task && task.action && task.target == target &&
                    task.tag == tag && !memcmp(task.lun, lun, 8)) return smid;
        }
        return 0;
    }

    bool hasMatching(uint64_t target, const uint8_t *lun, uint16_t smid = 0) const {
        const auto &slots = session_.slots();
        if (smid) return slots.taskForSMID(smid) != nullptr;
        for (const auto &task : tasks_)
            if (task.action && task.target == target && (!lun || !memcmp(task.lun, lun, 8)))
                return true;
        return false;
    }

    // The caller handles event/ACK descriptors and updates the post index.
    // A false return requires controller recovery. Keep the action and DMA
    // ownership until a confirmed reset if a reply is malformed.
    template<class Complete>
    bool finish(const MPTReply &reply, Complete complete) {
        if (reply.kind != MPTReplyKind::scsiSuccess && reply.kind != MPTReplyKind::addressReply)
            return false;
        auto *task = static_cast<Task *>(session_.slots().taskForSMID(reply.smid));
        bool validTask = false;
        for (auto &entry : tasks_) if (&entry == task) { validTask = true; break; }
        if (!validTask || !task->action) return false;
        SCSIUserParallelResponse response{};
        MPTScsiCompletion diagnostic{};
        response.version = kScsiUserParallelTaskResponseCurrentVersion1;
        response.fTargetID = task->target;
        response.fControllerTaskIdentifier = task->identifier;
        response.fServiceResponse = kSCSIServiceResponse_TASK_COMPLETE;
        response.fCompletionStatus = kSCSITaskStatus_GOOD;
        response.fBytesTransferred = task->requested;
        if (reply.kind == MPTReplyKind::addressReply) {
            MPTScsiCompletion decoded{};
            auto &queues = session_.queues();
            if (!MPTScsiReplyMatchesRequest(reply.frame, queues.replyFrameSizeBytes(),
                    task->handle, task->requested, queues.senseBufferSize()) ||
                !MPTDecodeScsiReply(reply.frame, queues.replyFrameSizeBytes(), decoded)) return false;
            diagnostic = decoded;
            response.fBytesTransferred = decoded.transferCount;
            if (!MPTScsiIOCStatusAllowsCompletion(decoded.iocStatus) ||
                !MPTScsiStateAllowsCompletion(decoded.scsiState)) {
                response.fServiceResponse = kSCSIServiceResponse_SERVICE_DELIVERY_OR_TARGET_FAILURE;
                response.fCompletionStatus = kSCSITaskStatus_DeliveryFailure;
                response.fBytesTransferred = 0;
            } else {
                switch (decoded.scsiStatus) {
                    case MPI2_SCSI_STATUS_GOOD: response.fCompletionStatus = kSCSITaskStatus_GOOD; break;
                    case MPI2_SCSI_STATUS_CHECK_CONDITION: response.fCompletionStatus = kSCSITaskStatus_CHECK_CONDITION; break;
                    case MPI2_SCSI_STATUS_BUSY: response.fCompletionStatus = kSCSITaskStatus_BUSY; break;
                    case MPI2_SCSI_STATUS_RESERVATION_CONFLICT: response.fCompletionStatus = kSCSITaskStatus_RESERVATION_CONFLICT; break;
                    case MPI2_SCSI_STATUS_TASK_SET_FULL: response.fCompletionStatus = kSCSITaskStatus_TASK_SET_FULL; break;
                    default:
                        response.fServiceResponse = kSCSIServiceResponse_SERVICE_DELIVERY_OR_TARGET_FAILURE;
                        response.fCompletionStatus = kSCSITaskStatus_DeliveryFailure;
                        response.fBytesTransferred = 0;
                }
                if ((decoded.scsiState & MPI2_SCSI_STATE_AUTOSENSE_VALID) && decoded.senseCount) {
                    if (!queues.syncForCPU(queues.senseBuffer(reply.smid), decoded.senseCount))
                        return false;
                    response.fSenseLength = static_cast<uint8_t>(decoded.senseCount);
                    memcpy(response.fSenseBuffer, queues.senseBuffer(reply.smid), decoded.senseCount);
                }
            }
            if (!session_.replies().recycle(reply)) return false;
            session_.registers().write(MPI2_REPLY_FREE_HOST_INDEX_OFFSET, queues.freeQueueIndex());
        }
        void *released = nullptr;
        if (!session_.slots().complete(reply.smid, released) || released != task) return false;
        OSAction *action = task->action;
        os_log(OS_LOG_DEFAULT,
            "H200 diagnostic complete smid=%u task=%llu target=%llu opcode=%02x scsi=%02x state=%02x ioc=%04x transferred=%u sense=%u response=%08x kind=%u",
            reply.smid, static_cast<unsigned long long>(task->identifier),
            static_cast<unsigned long long>(task->target), task->opcode,
            diagnostic.scsiStatus, diagnostic.scsiState, diagnostic.iocStatus,
            diagnostic.transferCount, diagnostic.senseCount, diagnostic.responseInfo,
            static_cast<unsigned>(reply.kind));
        *task = {};
        complete(action, response);
        action->release();
        return true;
    }

    // The platform must first confirm the IOC reset and stop DMA.
    template<class Complete>
    void failAllAfterConfirmedReset(Complete complete) {
        for (auto &task : tasks_) {
            if (!task.action) continue;
            SCSIUserParallelResponse response{};
            response.version = kScsiUserParallelTaskResponseCurrentVersion1;
            response.fTargetID = task.target;
            response.fControllerTaskIdentifier = task.identifier;
            response.fServiceResponse = kSCSIServiceResponse_SERVICE_DELIVERY_OR_TARGET_FAILURE;
            response.fCompletionStatus = kSCSITaskStatus_DeliveryFailure;
            OSAction *action = task.action;
            task = {};
            complete(action, response);
            action->release();
        }
    }
private:
    H200DriverKitSession &session_;
    Task tasks_[MPTRequestSlotLayout::kMaximumNormalCredits]{};
};
