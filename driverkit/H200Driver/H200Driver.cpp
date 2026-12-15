#include "H200Driver.h"
#include <PCIDriverKit/IOPCIDevice.h>
#include <PCIDriverKit/IOPCIFamilyDefinitions.h>
#include <DriverKit/IOReturn.h>
#include <DriverKit/OSDictionary.h>
#include <DriverKit/OSBoolean.h>
#include <DriverKit/OSString.h>
#include <DriverKit/OSNumber.h>
#include <DriverKit/IOKitKeys.h>
#include "MPTWriteAuthorization.hpp"
#include <DriverKit/IODispatchQueue.h>
#include <DriverKit/IOInterruptDispatchSource.h>
#include <DriverKit/IOTimerDispatchSource.h>
#include <time.h>
#include "MPTTaskManagement.hpp"
#include "MPTTaskManagementLease.hpp"
#include <os/log.h>
#include <new>
#include "DriverKitScsiTasks.hpp"

struct H200DriverState {
    IOPCIDevice *pci;
    DriverKitPciRegisters registers;
    DriverKitDmaBuffer dma;
    H200DriverKitSession session;
    DriverKitScsiTasks tasks;
    IOInterruptDispatchSource *interrupt = nullptr;
    OSAction *interruptAction = nullptr;
    IOTimerDispatchSource *timer = nullptr;
    OSAction *timerAction = nullptr;
    MPTTaskManagementLease management;
    bool topologyChanged = false;
    uint64_t topologyChangeTime = 0;
    IODispatchQueue *auxiliary = nullptr;
    bool opened = false;
    bool commandChanged = false;
    uint16_t originalCommand = 0;
    bool started = false;
    bool sleeping = false;
    bool debug = false;
    uint64_t writableSASAddress = 0;
    uint32_t nextTaskID = 0;
    explicit H200DriverState(IOPCIDevice *device)
        : pci(device), dma(device), session(registers, dma), tasks(session) {}
};
struct H200Driver_IVars { H200DriverState *state; };

static bool enabledProperty(H200Driver *driver, const char *name) {
    OSContainer *property = nullptr;
    IORegistryPlaneName plane = "IOService";
    bool enabled = driver->SearchProperty(name, plane, 0, &property) == kIOReturnSuccess &&
                   property == kOSBooleanTrue;
    if (property) property->release();
    return enabled;
}

static uint64_t writableAddressProperty(H200Driver *driver) {
    OSContainer *property = nullptr;
    IORegistryPlaneName plane = "IOService";
    uint64_t address = 0;
    if (driver->SearchProperty("H200WritableSASAddress", plane, 0, &property) == kIOReturnSuccess) {
        auto *string = OSDynamicCast(OSString, property);
        if (string) address = MPTParseWritableSASAddress(string->getCStringNoCopy(), string->getLength());
    }
    if (property) property->release();
    return address;
}

bool H200Driver::init() {
    if (!super::init()) return false;
    ivars = static_cast<H200Driver_IVars *>(IOMallocZero(sizeof(H200Driver_IVars)));
    return ivars != nullptr;
}

void H200Driver::free() {
    if (ivars) {
        // Stop() must have quiesced the device before freeing its state.
        if (ivars->state) os_log(OS_LOG_DEFAULT, "H200: state retained after incomplete stop");
        IOFree(ivars, sizeof(H200Driver_IVars));
        ivars = nullptr;
    }
    super::free();
}

kern_return_t IMPL(H200Driver, Start) {
    return Start(provider, SUPERDISPATCH);
}

static void stopOnFault(H200DriverState *state, H200Driver *owner, const char *reason);

static void destroyState(H200DriverState *state, H200Driver *owner) {
    if (!state) return;
    state->started = false;
    if (state->timer) {
        state->timer->Cancel(nullptr);
        state->timer->release();
    }
    if (state->timerAction) state->timerAction->release();
    if (state->interrupt) {
        state->interrupt->Cancel(nullptr);
        state->interrupt->release();
    }
    if (state->interruptAction) state->interruptAction->release();
    if (state->auxiliary) state->auxiliary->release();
    state->started = false;
    if (!state->session.stopAfterQuiesce()) {
        // Never free queues or complete framework buffers while DMA may run.
        os_log(OS_LOG_DEFAULT, "H200: IOC reset unconfirmed; retaining DMA state");
        return;
    }
    state->tasks.failAllAfterConfirmedReset([owner](OSAction *action, SCSIUserParallelResponse response) {
        owner->ParallelTaskCompletion(action, response);
    });
    state->registers.detach();
    if (state->commandChanged) state->pci->ConfigurationWrite16(4, state->originalCommand);
    if (state->opened) state->pci->Close(owner);
    state->~H200DriverState();
    IOFree(state, sizeof(H200DriverState));
}

kern_return_t IMPL(H200Driver, Stop) {
    auto *state = ivars ? ivars->state : nullptr;
    if (ivars) ivars->state = nullptr;
    destroyState(state, this);
    return Stop(provider, SUPERDISPATCH);
}

// Called on the controller's serial queue after the map has been rebuilt.
static bool reconcileTargets(H200Driver *owner, H200DriverState *state,
                             const SASDeviceRecord previous[128]) {
    const auto *current = state->session.targets();
    for (unsigned id = 1; id < 128; ++id) {
        if (previous[id].eligibleSCSITarget() &&
            (!current[id].eligibleSCSITarget() || previous[id].sasAddress != current[id].sasAddress) &&
            owner->UserDestroyTargetForID(id) != kIOReturnSuccess) return false;
    }
    OSDictionary *properties = OSDictionary::withCapacity(1);
    if (!properties) return false;
    bool ok = true;
    for (unsigned id = 1; id < 128; ++id) {
        if (current[id].eligibleSCSITarget() &&
            (!previous[id].eligibleSCSITarget() || previous[id].sasAddress != current[id].sasAddress) &&
            owner->UserCreateTargetForID(id, properties) != kIOReturnSuccess) {
            ok = false;
            break;
        }
    }
    properties->release();
    return ok;
}

static void completeQuiescedTasks(H200DriverState *state, H200Driver *owner) {
    state->tasks.failAllAfterConfirmedReset([owner](OSAction *action, SCSIUserParallelResponse response) {
        owner->ParallelTaskCompletion(action, response);
    });
}

kern_return_t IMPL(H200Driver, SetPowerState) {
    auto *state = ivars ? ivars->state : nullptr;
    if (state && state->started && powerFlags != kIOServicePowerCapabilityOn) {
        state->started = false;
        state->registers.write(MPI2_HOST_INTERRUPT_MASK_OFFSET, UINT32_MAX);
        if (state->session.stopAfterQuiesce(true)) {
            completeQuiescedTasks(state, this);
            state->sleeping = true;
            os_log(OS_LOG_DEFAULT, "H200: controller quiesced for power transition");
        } else {
            os_log(OS_LOG_DEFAULT, "H200: power transition reset unconfirmed; DMA retained");
        }
    } else if (state && state->sleeping && powerFlags == kIOServicePowerCapabilityOn) {
        uint32_t id = 0, subsystem = 0;
        uint16_t command = UINT16_MAX;
        state->pci->ConfigurationRead32(0, &id);
        state->pci->ConfigurationRead32(0x2c, &subsystem);
        state->pci->ConfigurationRead16(4, &command);
        uint32_t doorbell = state->registers.read(MPI2_DOORBELL_OFFSET);
        if (id == 0x00721000 && subsystem == 0x1f1c1028 && command != UINT16_MAX &&
            doorbell != UINT32_MAX && !(doorbell & MPI2_DOORBELL_USED) &&
            (doorbell & MPI2_IOC_STATE_MASK) == MPI2_IOC_STATE_READY &&
            ((doorbell & MPI2_DOORBELL_WHO_INIT_MASK) >> MPI2_DOORBELL_WHO_INIT_SHIFT) != MPI2_WHOINIT_PCI_PEER) {
            SASDeviceRecord previous[128];
            memcpy(previous, state->session.targets(), sizeof(previous));
            state->pci->ConfigurationWrite16(4, command | 0x0006);
            state->topologyChanged = false;
            bool ok = state->session.start(true) == MPTSessionResult::success;
            if (ok) ok = reconcileTargets(this, state, previous);
            if (ok) {
                state->registers.write(MPI2_HOST_INTERRUPT_MASK_OFFSET,
                    UINT32_MAX & ~static_cast<uint32_t>(MPI2_HIM_REPLY_INT_MASK));
                state->started = true;
                ok = state->timer->WakeAtTime(kIOTimerClockUptimeRaw,
                    clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + 1000000000ULL, 0) == kIOReturnSuccess;
            }
            if (!ok) {
                state->started = false;
                state->registers.write(MPI2_HOST_INTERRUPT_MASK_OFFSET, UINT32_MAX);
                if (state->session.stopAfterQuiesce(true)) completeQuiescedTasks(state, this);
                os_log(OS_LOG_DEFAULT, "H200: resume failed; controller remains stopped");
            } else {
                os_log(OS_LOG_DEFAULT, "H200: controller resumed");
            }
        } else {
            os_log(OS_LOG_DEFAULT, "H200: controller not ready on wake");
        }
        state->sleeping = false;
    }
    return SetPowerState(powerFlags, SUPERDISPATCH);
}

// The framework must receive every required constraint before controller
// initialization returns. Each task currently uses one contiguous DMA SGE.
static OSDictionary *makeHBAConstraints() {
    struct Constraint { const char *key; uint64_t value; };
    const Constraint values[] = {
        {kIOMaximumSegmentCountReadKey, 1},
        {kIOMaximumSegmentCountWriteKey, 1},
        {kIOMaximumSegmentByteCountReadKey, MPI2_SGE_LENGTH_MASK},
        {kIOMaximumSegmentByteCountWriteKey, MPI2_SGE_LENGTH_MASK},
        {kIOMinimumSegmentAlignmentByteCountKey, 4},
        {kIOMaximumSegmentAddressableBitCountKey, 64},
        {kIOMinimumHBADataAlignmentMaskKey, 0xFFFFFFFFFFFFFFFCULL},
    };
    OSDictionary *constraints = OSDictionary::withCapacity(sizeof(values) / sizeof(values[0]));
    if (!constraints) return nullptr;
    for (const auto &value : values) {
        OSNumber *number = OSNumber::withNumber(value.value, 64);
        bool ok = number && constraints->setObject(value.key, number);
        if (number) number->release();
        if (!ok) { constraints->release(); return nullptr; }
    }
    return constraints;
}

kern_return_t IMPL(H200Driver, UserInitializeController) {
    if (!ivars || ivars->state) return kIOReturnNotReady;
    if (!enabledProperty(this, "H200EnableControllerBringup") &&
        !enabledProperty(this, "H200EnableIOCFacts")) return kIOReturnUnsupported;
    OSDictionary *constraints = makeHBAConstraints();
    if (!constraints) return kIOReturnNoMemory;
    kern_return_t constraintsResult = UserReportHBAConstraints(constraints);
    constraints->release();
    if (constraintsResult != kIOReturnSuccess) return constraintsResult;
    auto *pci = OSDynamicCast(IOPCIDevice, GetProvider());
    if (!pci || pci->Open(this) != kIOReturnSuccess) return kIOReturnNotOpen;
    uint32_t id = 0, subsystem = 0;
    pci->ConfigurationRead32(0, &id);
    pci->ConfigurationRead32(0x2c, &subsystem);
    if (id != 0x00721000 || subsystem != 0x1f1c1028) {
        pci->Close(this);
        return kIOReturnNoDevice;
    }
    void *memory = IOMallocZero(sizeof(H200DriverState));
    if (!memory) { pci->Close(this); return kIOReturnNoMemory; }
    auto *state = new (memory) H200DriverState(pci);
    state->opened = true;
    if (!state->registers.attach(pci)) {
        destroyState(state, this);
        return kIOReturnNoDevice;
    }
    if (!enabledProperty(this, "H200EnableControllerBringup")) {
        if (enabledProperty(this, "H200EnableIOCFacts")) {
            MPI2_IOC_FACTS_REPLY facts{};
            auto result = IOCFactsReader<DriverKitPciRegisters>(state->registers).read(facts);
            os_log(OS_LOG_DEFAULT, "H200: IOCFacts result=%u status=%04x firmware=%08x credits=%u",
                static_cast<unsigned>(result), facts.IOCStatus, facts.FWVersion.Word, facts.RequestCredit);
        }
        destroyState(state, this);
        return kIOReturnUnsupported;
    }
    // Never reset an already operational controller or one owned by a peer.
    uint32_t doorbell = state->registers.read(MPI2_DOORBELL_OFFSET);
    if (doorbell == UINT32_MAX || (doorbell & MPI2_DOORBELL_USED) ||
        (doorbell & MPI2_IOC_STATE_MASK) != MPI2_IOC_STATE_READY ||
        ((doorbell & MPI2_DOORBELL_WHO_INIT_MASK) >> MPI2_DOORBELL_WHO_INIT_SHIFT) == MPI2_WHOINIT_PCI_PEER) {
        os_log(OS_LOG_DEFAULT, "H200: IOC is not an unowned READY controller");
        destroyState(state, this);
        return kIOReturnNotReady;
    }
    IODispatchQueue *queue = nullptr;
    kern_return_t ret = CopyDispatchQueue(kIOServiceDefaultQueueName, &queue);
    if (ret == kIOReturnSuccess)
        ret = pci->ConfigureInterrupts(kIOInterruptTypePCIMessaged, 1, 1);
    if (ret == kIOReturnSuccess)
        ret = IOInterruptDispatchSource::Create(pci, 0, queue, &state->interrupt);
    if (queue) queue->release();
    if (ret == kIOReturnSuccess)
        ret = CreateActionInterruptOccurred(0, &state->interruptAction);
    if (ret == kIOReturnSuccess)
        ret = state->interrupt->SetHandler(state->interruptAction);
    if (ret != kIOReturnSuccess) {
        destroyState(state, this);
        return ret;
    }
    uint16_t command = 0;
    pci->ConfigurationRead16(4, &command);
    if (command == UINT16_MAX) { destroyState(state, this); return kIOReturnNoDevice; }
    state->originalCommand = command;
    state->commandChanged = true;
    pci->ConfigurationWrite16(4, command | 0x0006);
    state->registers.write(MPI2_HOST_INTERRUPT_MASK_OFFSET, UINT32_MAX);
    const auto result = state->session.start();
    if (result != MPTSessionResult::success) {
        os_log(OS_LOG_DEFAULT, "H200: controller startup failed %u", static_cast<unsigned>(result));
        destroyState(state, this);
        return kIOReturnError;
    }
    state->debug = enabledProperty(this, "H200Debug");
    state->writableSASAddress = writableAddressProperty(this);
    state->session.config().setEventCallback([](const MPI2_EVENT_NOTIFICATION_REPLY *event, void *context) {
        auto *s = static_cast<H200DriverState *>(context);
        const uint16_t code = OSSwapLittleToHostInt16(event->Event);
        os_log(OS_LOG_DEFAULT, "H200: SAS event=%04x", code);
        if (code == MPI2_EVENT_SAS_DEVICE_STATUS_CHANGE || code == MPI2_EVENT_SAS_TOPOLOGY_CHANGE_LIST) {
            if (!s->topologyChanged) s->topologyChangeTime = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            s->topologyChanged = true;
        }
    }, state);
    ivars->state = state;
    os_log(OS_LOG_DEFAULT, "H200: IOC initialized, credits=%u writeTargetConfigured=%u",
           state->session.facts().RequestCredit, state->writableSASAddress != 0);
    if (state->debug) {
        const auto &facts = state->session.facts();
        os_log(OS_LOG_DEFAULT, "H200: facts firmware=%08x requestWords=%u replyWords=%u highCredits=%u",
            facts.FWVersion.Word, facts.IOCRequestFrameSize, facts.ReplyFrameSize, facts.HighPriorityCredit);
        for (unsigned targetID = 1; targetID < 128; ++targetID) {
            const auto &target = state->session.targets()[targetID];
            if (target.eligibleSCSITarget())
                os_log(OS_LOG_DEFAULT, "H200: target=%u handle=%04x sas=%016llx sata=%u",
                    targetID, target.handle, static_cast<unsigned long long>(target.sasAddress), target.sataDevice);
        }
    }
    return kIOReturnSuccess;
}

kern_return_t IMPL(H200Driver, UserStartController) {
    auto *state = ivars ? ivars->state : nullptr;
    if (!state || !state->session.running()) return kIOReturnNotReady;
    // The framework creates targets on AuxiliaryQueue. Install a dedicated queue
    // before issuing synchronous target creation requests.
    kern_return_t ret = IODispatchQueue::Create("H200Auxiliary", 0, 0, &state->auxiliary);
    if (ret != kIOReturnSuccess) return ret;
    ret = SetDispatchQueue("AuxiliaryQueue", state->auxiliary);
    if (ret != kIOReturnSuccess) return ret;
    IODispatchQueue *queue = nullptr;
    ret = CopyDispatchQueue(kIOServiceDefaultQueueName, &queue);
    if (ret == kIOReturnSuccess) ret = IOTimerDispatchSource::Create(queue, &state->timer);
    if (queue) queue->release();
    if (ret == kIOReturnSuccess) ret = CreateActionTimerOccurred(0, &state->timerAction);
    if (ret == kIOReturnSuccess) ret = state->timer->SetHandler(state->timerAction);
    if (ret == kIOReturnSuccess) ret = state->timer->SetEnableWithCompletion(true, nullptr);
    if (ret == kIOReturnSuccess) ret = state->timer->WakeAtTime(kIOTimerClockUptimeRaw,
        clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + 1000000000ULL, 0);
    if (ret != kIOReturnSuccess) return ret;
    ret = state->interrupt->SetEnableWithCompletion(true, nullptr);
    if (ret != kIOReturnSuccess) return ret;
    state->registers.write(MPI2_HOST_INTERRUPT_MASK_OFFSET,
        UINT32_MAX & ~static_cast<uint32_t>(MPI2_HIM_REPLY_INT_MASK));
    state->started = true;
    OSDictionary *properties = OSDictionary::withCapacity(1);
    if (!properties) return kIOReturnNoMemory;
    for (unsigned id = 1; id < 128; ++id) {
        if (!state->session.targets()[id].eligibleSCSITarget()) continue;
        ret = UserCreateTargetForID(id, properties);
        if (ret != kIOReturnSuccess) {
            os_log(OS_LOG_DEFAULT, "H200: target %u creation failed %x", id, ret);
            break;
        }
    }
    properties->release();
    return ret;
}

// Called only on the default serial queue. A reset is required before
// completing tasks whose DMA ownership is uncertain.
static void stopOnFault(H200DriverState *state, H200Driver *owner, const char *reason) {
    if (!state || !state->started) return;
    state->started = false;
    state->registers.write(MPI2_HOST_INTERRUPT_MASK_OFFSET, UINT32_MAX);
    os_log(OS_LOG_DEFAULT, "H200: stopping I/O: %{public}s", reason);
    if (!state->session.stopAfterQuiesce()) {
        os_log(OS_LOG_DEFAULT, "H200: reset unconfirmed; DMA mappings retained");
        return;
    }
    state->management.resetAfterConfirmedIOCReset();
    state->tasks.failAllAfterConfirmedReset([owner](OSAction *action, SCSIUserParallelResponse response) {
        owner->ParallelTaskCompletion(action, response);
    });
}

void IMPL(H200Driver, InterruptOccurred) {
    auto *state = ivars ? ivars->state : nullptr;
    if (!state || !state->started) return;
    auto &session = state->session;
    for (unsigned budget = 0; budget < session.queues().postQueueDepth(); ++budget) {
        MPTReply reply = session.replies().pop();
        if (reply.kind == MPTReplyKind::empty) break;
        state->registers.write(MPI2_REPLY_POST_HOST_INDEX_OFFSET, session.replies().index());
        if (state->debug)
            os_log(OS_LOG_DEFAULT, "H200: reply kind=%u smid=%u index=%u",
                static_cast<unsigned>(reply.kind), reply.smid, session.replies().index());
        bool ok = session.config().isAsyncReply(reply)
            ? session.config().consumeAsyncReply(reply)
            : state->tasks.finish(reply, [this](OSAction *action, SCSIUserParallelResponse response) {
                ParallelTaskCompletion(action, response);
            });
        if (!ok) {
            stopOnFault(state, this, "invalid reply");
            break;
        }
    }
}

void IMPL(H200Driver, TimerOccurred) {
    auto *state = ivars ? ivars->state : nullptr;
    if (!state || !state->started) return;
    const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (state->topologyChanged) {
        if (now - state->topologyChangeTime > 10000000000ULL) {
            stopOnFault(state, this, "topology drain timeout");
            return;
        }
        if (!state->session.slots().activeCount() && state->session.config().idleForPolledConfig()) {
            SASDeviceRecord previous[128];
            memcpy(previous, state->session.targets(), sizeof(previous));
            state->topologyChanged = false;
            if (!state->session.refreshTopologyAfterDrain()) {
                stopOnFault(state, this, "topology discovery failed");
                return;
            }
            if (!reconcileTargets(this, state, previous)) {
                stopOnFault(state, this, "target reconciliation failed");
                return;
            }
            os_log(OS_LOG_DEFAULT, "H200: SAS topology refreshed");
        }
    }
    if (state->tasks.hasExpired(now)) {
        stopOnFault(state, this, "SCSI timeout");
        return;
    }
    if (state->timer->WakeAtTime(kIOTimerClockUptimeRaw, now + 1000000000ULL, 0) != kIOReturnSuccess)
        stopOnFault(state, this, "watchdog scheduling failed");
}

kern_return_t IMPL(H200Driver, UserReportHBAHighestLogicalUnitNumber) { *value = 0x3fff; return kIOReturnSuccess; }
kern_return_t IMPL(H200Driver, UserDoesHBASupportSCSIParallelFeature) { *result = false; return kIOReturnSuccess; }
kern_return_t IMPL(H200Driver, UserInitializeTargetForID) {
    auto *state = ivars ? ivars->state : nullptr;
    return state && targetID > 0 && targetID < 128 &&
        state->session.targets()[targetID].eligibleSCSITarget() ? kIOReturnSuccess : kIOReturnNoDevice;
}
kern_return_t IMPL(H200Driver, UserDoesHBAPerformAutoSense) { *result = true; return kIOReturnSuccess; }
kern_return_t IMPL(H200Driver, UserDoesHBASupportMultiPathing) { *result = false; return kIOReturnSuccess; }
// Task management is serialized with submission and reply consumption on the
// default queue. While waiting, drain normal completions and event ACKs too.
static kern_return_t manageTask(H200Driver *owner, H200DriverState *state,
                                uint8_t type, uint64_t target, uint64_t lun,
                                uint64_t tag, uint32_t *response) {
    *response = kSCSIServiceResponse_FUNCTION_REJECTED;
    if (!state || !state->started || !state->management.available() ||
        !target || target >= 128 || !state->session.targets()[target].eligibleSCSITarget())
        return kIOReturnSuccess;
    uint8_t lunBytes[8]{};
    if (!MPTTaskManagement::encodeLUN(lun, lunBytes)) return kIOReturnSuccess;
    const uint16_t taskSMID = type == MPI2_SCSITASKMGMT_TASKTYPE_ABORT_TASK
        ? state->tasks.findSMID(target, lunBytes, tag) : 0;
    if (type == MPI2_SCSITASKMGMT_TASKTYPE_ABORT_TASK && !taskSMID)
        return kIOReturnSuccess;
    const uint16_t handle = state->session.targets()[target].handle;
    MPI2_SCSI_TASK_MANAGE_REQUEST request{};
    MPI2_REQUEST_DESCRIPTOR_UNION descriptor{};
    const uint16_t smid = state->session.taskManagementSMID();
    auto *frame = state->session.queues().requestFrame(smid);
    if (!frame || !MPTTaskManagement::build(request, handle, type, lun, taskSMID) ||
        !MPTTaskManagement::buildHighPriorityDescriptor(smid, descriptor) ||
        !state->management.begin()) return kIOReturnSuccess;
    memset(frame, 0, state->session.queues().requestFrameSizeBytes());
    memcpy(frame, &request, sizeof(request));
    MPTRequestPoster<DriverKitPciRegisters>(state->registers).post(descriptor);
    if (state->debug)
        os_log(OS_LOG_DEFAULT, "H200: task management type=%02x target=%llu smid=%u",
            type, static_cast<unsigned long long>(target), taskSMID);
    const uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    bool acknowledged = false, succeeded = false;
    while (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start < 10000000000ULL) {
        if (acknowledged && (!succeeded || type == MPI2_SCSITASKMGMT_TASKTYPE_CLR_ACA ||
            !state->tasks.hasMatching(target,
                type == MPI2_SCSITASKMGMT_TASKTYPE_TARGET_RESET ? nullptr : lunBytes, taskSMID))) {
            if (succeeded) *response = kSCSIServiceResponse_TASK_COMPLETE;
            return kIOReturnSuccess;
        }
        MPTReply reply = state->session.replies().pop();
        if (reply.kind == MPTReplyKind::empty) { IOSleep(1); continue; }
        state->registers.write(MPI2_REPLY_POST_HOST_INDEX_OFFSET, state->session.replies().index());
        bool ok = true;
        if (reply.kind == MPTReplyKind::addressReply && reply.smid == smid && !acknowledged) {
            MPI2_SCSI_TASK_MANAGE_REPLY decoded{};
            auto result = MPTTaskManagement::decodeReplyFor(reply.frame,
                state->session.queues().replyFrameSizeBytes(), handle, type, decoded);
            ok = result != MPTTaskManagementResult::malformedReply &&
                state->session.replies().recycle(reply) && state->management.acceptReply();
            if (ok) {
                state->registers.write(MPI2_REPLY_FREE_HOST_INDEX_OFFSET,
                    state->session.queues().freeQueueIndex());
                acknowledged = true;
                succeeded = result == MPTTaskManagementResult::success;
            }
        } else if (state->session.config().isAsyncReply(reply)) {
            ok = state->session.config().consumeAsyncReply(reply);
        } else {
            ok = state->tasks.finish(reply, [owner](OSAction *action, SCSIUserParallelResponse result) {
                owner->ParallelTaskCompletion(action, result);
            });
        }
        if (!ok) break;
    }
    state->management.abandonPending();
    stopOnFault(state, owner, "task management timeout or invalid reply");
    return kIOReturnSuccess;
}

kern_return_t IMPL(H200Driver, UserAbortTaskRequest) {
    return manageTask(this, ivars->state, MPI2_SCSITASKMGMT_TASKTYPE_ABORT_TASK, t, l, q, response);
}
kern_return_t IMPL(H200Driver, UserAbortTaskSetRequest) {
    return manageTask(this, ivars->state, MPI2_SCSITASKMGMT_TASKTYPE_ABRT_TASK_SET, t, l, 0, response);
}
kern_return_t IMPL(H200Driver, UserClearACARequest) {
    return manageTask(this, ivars->state, MPI2_SCSITASKMGMT_TASKTYPE_CLR_ACA, t, l, 0, response);
}
kern_return_t IMPL(H200Driver, UserClearTaskSetRequest) {
    return manageTask(this, ivars->state, MPI2_SCSITASKMGMT_TASKTYPE_CLEAR_TASK_SET, t, l, 0, response);
}
kern_return_t IMPL(H200Driver, UserLogicalUnitResetRequest) {
    return manageTask(this, ivars->state, MPI2_SCSITASKMGMT_TASKTYPE_LOGICAL_UNIT_RESET, t, l, 0, response);
}
kern_return_t IMPL(H200Driver, UserTargetResetRequest) {
    return manageTask(this, ivars->state, MPI2_SCSITASKMGMT_TASKTYPE_TARGET_RESET, t, 0, 0, response);
}
kern_return_t IMPL(H200Driver, UserReportInitiatorIdentifier) { *id = 0; return kIOReturnSuccess; }
kern_return_t IMPL(H200Driver, UserReportHighestSupportedDeviceID) { *id = 127; return kIOReturnSuccess; }
kern_return_t IMPL(H200Driver, UserReportMaximumTaskCount) {
    auto *state = ivars ? ivars->state : nullptr;
    *count = state && state->session.slots().capacity() ? state->session.slots().capacity() : 1;
    return kIOReturnSuccess;
}
kern_return_t IMPL(H200Driver, UserDoesHBAPerformDeviceManagement) { *result = true; return kIOReturnSuccess; }
kern_return_t IMPL(H200Driver, UserProcessParallelTask) {
    auto *state = ivars ? ivars->state : nullptr;
    const bool allowWrites = state && state->writableSASAddress &&
        request.fTargetID > 0 && request.fTargetID < 128 &&
        state->session.targets()[request.fTargetID].sasAddress == state->writableSASAddress;
    if (state && state->debug && request.fCommandSize)
        os_log(OS_LOG_DEFAULT, "H200: submit target=%llu opcode=%02x bytes=%llu",
            static_cast<unsigned long long>(request.fTargetID), request.fCommandDescriptorBlock[0],
            static_cast<unsigned long long>(request.fRequestedTransferCount));
    if (!state || !state->started || state->topologyChanged ||
        !state->tasks.submit(request, completion, allowWrites)) {
        *response = kSCSIServiceResponse_SERVICE_DELIVERY_OR_TARGET_FAILURE;
        return kIOReturnSuccess;
    }
    *response = kSCSIServiceResponse_Request_In_Process;
    return kIOReturnSuccess;
}
kern_return_t IMPL(H200Driver, UserGetDMASpecification) {
    *maxTransferSize = MPI2_SGE_LENGTH_MASK;
    *alignment = 4;
    *numAddressBits = 64;
    *segmentType = kDMAOutputSegmentHost64;
    return kIOReturnSuccess;
}
kern_return_t IMPL(H200Driver, UserMapHBAData) {
    auto *state = ivars ? ivars->state : nullptr;
    if (!state || state->nextTaskID == UINT32_MAX) return kIOReturnNotReady;
    *uniqueTaskID = ++state->nextTaskID;
    return kIOReturnSuccess;
}
kern_return_t IMPL(H200Driver, UserMapBundledParallelTaskCommandAndResponseBuffers) { return kIOReturnUnsupported; }
void IMPL(H200Driver, ParallelTaskCompletion) {}
void IMPL(H200Driver, BundledParallelTaskCompletion) {}
void IMPL(H200Driver, UserProcessBundledParallelTasks) {}
