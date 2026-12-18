#include "H200Driver.h"
#include <PCIDriverKit/IOPCIDevice.h>
#include <PCIDriverKit/IOPCIFamilyDefinitions.h>
#include <DriverKit/IOReturn.h>
#include <DriverKit/OSDictionary.h>
#include <DriverKit/OSBoolean.h>
#include <DriverKit/OSNumber.h>
#include <DriverKit/IOKitKeys.h>
#include <DriverKit/IODispatchQueue.h>
#include <DriverKit/IOInterruptDispatchSource.h>
#include <DriverKit/IOTimerDispatchSource.h>
#include <time.h>
#include "MPTTaskManagement.hpp"
#include "MPTTaskManagementLease.hpp"
#include "MPTDeviceProfiles.hpp"
#include <os/log.h>
#include <new>
#include <atomic>
#include "DriverKitScsiTasks.hpp"

#ifndef H200_DEXT_BUILD
#define H200_DEXT_BUILD 0
#endif

static uint64_t H200Uptime() { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
struct H200PhaseTimer {
    const char *name;
    uint64_t startedAt;
    explicit H200PhaseTimer(const char *phase) : name(phase), startedAt(H200Uptime()) {
        os_log(OS_LOG_DEFAULT, "H200 phase=%{public}s enter", name);
    }
    ~H200PhaseTimer() {
        os_log(OS_LOG_DEFAULT, "H200 phase=%{public}s return duration_ms=%llu", name,
            static_cast<unsigned long long>((H200Uptime() - startedAt) / 1000000ULL));
    }
};

struct H200DriverState {
    IOPCIDevice *pci;
    DriverKitPciRegisters registers;
    DriverKitDmaBuffer dma;
    H200DriverKitSession session;
    DriverKitScsiTasks tasks;
    IOInterruptDispatchSource *interrupt = nullptr;
    OSAction *interruptAction = nullptr;
    IODispatchQueue *interruptQueue = nullptr;
    IOTimerDispatchSource *timer = nullptr;
    OSAction *timerAction = nullptr;
    OSAction *targetAction = nullptr;
    MPTTaskManagementLease management;
    bool topologyChanged = false;
    bool topologyEnumerated = false;
    bool discoveryTimeoutReported = false;
    uint64_t topologyChangeTime = 0;
    uint64_t discoveryStartTime = 0;
    IODispatchQueue *auxiliary = nullptr;
    bool opened = false;
    bool commandChanged = false;
    uint16_t originalCommand = 0;
    bool started = false;
    bool sleeping = false;
    bool debug = false;
    uint32_t nextTaskID = 0;
    explicit H200DriverState(IOPCIDevice *device)
        : pci(device), dma(device), session(registers, dma), tasks(session) {}
};
struct H200Driver_IVars {
    std::atomic<H200DriverState *> state{nullptr};
    std::atomic<bool> reconcileInFlight{false};
    std::atomic<bool> reconcileFailed{false};
    std::atomic<bool> stopping{false};
    IODispatchQueue *auxiliary = nullptr;
    IODispatchQueue *interruptQueue = nullptr;
};

static bool enabledProperty(H200Driver *driver, const char *name) {
    OSContainer *property = nullptr;
    IORegistryPlaneName plane = "IOService";
    bool enabled = driver->SearchProperty(name, plane, 0, &property) == kIOReturnSuccess &&
                   property == kOSBooleanTrue;
    if (property) property->release();
    return enabled;
}

bool H200Driver::init() {
    os_log(OS_LOG_DEFAULT, "H200: init entered");
    if (!super::init()) {
        os_log(OS_LOG_DEFAULT, "H200: superclass init failed");
        return false;
    }
    ivars = static_cast<H200Driver_IVars *>(IOMallocZero(sizeof(H200Driver_IVars)));
    if (ivars) new (ivars) H200Driver_IVars();
    os_log(OS_LOG_DEFAULT, "H200: init ivars=%{public}s", ivars ? "allocated" : "allocation failed");
    return ivars != nullptr;
}

void H200Driver::free() {
    os_log(OS_LOG_DEFAULT, "H200: free entered ivars=%{public}s", ivars ? "present" : "null");
    if (ivars) {
        // Stop() must have quiesced the device before freeing its state.
        if (ivars->state) {
            // An unconfirmed IOC reset means hardware may still DMA into these
            // mappings. Keep the state and its owning ivars allocation pinned.
            os_log(OS_LOG_DEFAULT, "H200: retaining driver state and DMA mappings after unconfirmed reset");
            ivars = nullptr;
            super::free();
            return;
        }
        if (ivars->auxiliary) ivars->auxiliary->release();
        if (ivars->interruptQueue) ivars->interruptQueue->release();
        ivars->~H200Driver_IVars();
        IOFree(ivars, sizeof(H200Driver_IVars));
        ivars = nullptr;
    }
    super::free();
}

kern_return_t IMPL(H200Driver, Start) {
    const uint64_t startedAt = H200Uptime();
    os_log(OS_LOG_DEFAULT, "H200 phase=Start enter build=%u",
        static_cast<unsigned>(H200_DEXT_BUILD));
    // Let the SCSI family establish its service and invoke the controller
    // callbacks. Dispatch queues belong in UserInitializeController(), where
    // the SCSIControllerDriverKit contract configures them.
    kern_return_t result = Start(provider, SUPERDISPATCH);
    if (result != kIOReturnSuccess) {
        os_log(OS_LOG_DEFAULT, "H200: superclass Start failed 0x%x; unwinding", result);
        Stop(provider, SUPERDISPATCH);
        return result;
    }
    os_log(OS_LOG_DEFAULT, "H200 phase=Start return status=0x%x duration_ms=%llu", result,
        static_cast<unsigned long long>((H200Uptime() - startedAt) / 1000000ULL));
    return result;
}

static void stopOnFault(H200DriverState *state, H200Driver *owner, const char *reason);

template <typename Source>
static void cancelSource(Source *source, OSAction *action) {
    if (source) {
        // Keep the source alive until its last callback has drained. The
        // callbacks use ivars, which Stop has already detached from this state.
        source->retain();
        const auto result = source->Cancel(^{ source->release(); });
        if (result != kIOReturnSuccess) {
            source->release();
            os_log(OS_LOG_DEFAULT, "H200: event source cancellation failed 0x%x", result);
        }
        source->release();
    }
    if (action) action->release();
}

static bool destroyState(H200DriverState *state, H200Driver *owner) {
    if (!state) return true;
    state->started = false;
    if (state->opened)
        state->registers.write(MPI2_HOST_INTERRUPT_MASK_OFFSET, UINT32_MAX);
    if (!state->session.stopAfterQuiesce()) {
        // Do not partially tear down anything while hardware may still DMA.
        // Keep the state reachable so a later Stop can retry reset/quiesce.
        if (owner->ivars) owner->ivars->state = state;
        os_log(OS_LOG_DEFAULT, "H200: IOC reset unconfirmed; retaining DMA state");
        return false;
    }
    cancelSource(state->timer, state->timerAction);
    cancelSource(state->interrupt, state->interruptAction);
    if (state->targetAction) state->targetAction->release();
    if (state->auxiliary) state->auxiliary->release();
    if (state->interruptQueue) state->interruptQueue->release();
    state->tasks.failAllAfterConfirmedReset([owner](OSAction *action, SCSIUserParallelResponse response) {
        owner->ParallelTaskCompletion(action, response);
    });
    state->registers.detach();
    if (state->commandChanged) state->pci->ConfigurationWrite16(4, state->originalCommand);
    if (state->opened) state->pci->Close(owner);
    state->~H200DriverState();
    IOFree(state, sizeof(H200DriverState));
    return true;
}

kern_return_t IMPL(H200Driver, Stop) {
    os_log(OS_LOG_DEFAULT, "H200: Stop entered");
    if (ivars) ivars->stopping.store(true);
    auto *state = ivars ? ivars->state.exchange(nullptr) : nullptr;
    (void)destroyState(state, this);
    const auto result = Stop(provider, SUPERDISPATCH);
    os_log(OS_LOG_DEFAULT, "H200: superclass Stop returned 0x%x", result);
    return result;
}

// Called on the controller's serial queue after the map has been rebuilt.
static bool reconcileTargets(H200Driver *owner, H200DriverState *state,
                             const SASDeviceRecord previous[128]) {
    const auto *current = state->session.targets();
    uint32_t operations[254]{};
    unsigned operationCount = 0;
    for (unsigned id = 1; id < 128; ++id) {
        if (previous[id].eligibleSCSITarget() &&
            (!current[id].eligibleSCSITarget() || previous[id].sasAddress != current[id].sasAddress))
            operations[operationCount++] = 0x80000000U | id;
    }
    for (unsigned id = 1; id < 128; ++id) {
        if (current[id].eligibleSCSITarget() &&
            (!previous[id].eligibleSCSITarget() || previous[id].sasAddress != current[id].sasAddress))
            operations[operationCount++] = id;
    }
    if (!operationCount) return true;
    auto *driverIvars = owner->ivars;
    bool expected = false;
    if (!driverIvars || !driverIvars->reconcileInFlight.compare_exchange_strong(expected, true)) return false;
    driverIvars->reconcileFailed.store(false);
    auto *action = state->targetAction;
    if (!action) {
        driverIvars->reconcileInFlight.store(false);
        return false;
    }
    owner->retain(); // held until the final AuxiliaryQueue callback completes
    os_log(OS_LOG_DEFAULT, "H200: target reconciliation queued operations=%u", operationCount);
    for (unsigned index = 0; index < operationCount; ++index) {
        uint32_t request = operations[index];
        if (index + 1 == operationCount) request |= 0x40000000U;
        owner->AsyncTargetEventHandler(action, request);
    }
    return true;
}

static void completeQuiescedTasks(H200DriverState *state, H200Driver *owner) {
    state->tasks.failAllAfterConfirmedReset([owner](OSAction *action, SCSIUserParallelResponse response) {
        owner->ParallelTaskCompletion(action, response);
    });
}

static SCSIUserParallelResponse makeWriteProtectedResponse(
        const SCSIUserParallelTask &request) {
    SCSIUserParallelResponse response{};
    response.version = kScsiUserParallelTaskResponseCurrentVersion1;
    response.fTargetID = request.fTargetID;
    response.fControllerTaskIdentifier = request.fControllerTaskIdentifier;
    response.fServiceResponse = kSCSIServiceResponse_TASK_COMPLETE;
    response.fCompletionStatus = kSCSITaskStatus_CHECK_CONDITION;
    // Fixed-format sense: DATA PROTECT / WRITE PROTECTED. This is a local
    // policy response; the command is never posted to the SAS2008.
    response.fSenseBuffer[0] = 0x70;
    response.fSenseBuffer[2] = 0x07;
    response.fSenseBuffer[7] = 0x0A;
    response.fSenseBuffer[12] = 0x27;
    response.fSenseBuffer[13] = 0x00;
    response.fSenseLength = 18;
    return response;
}

static bool completeWriteProtectedTaskAsync(H200Driver *owner,
        H200DriverState *state, OSAction *action,
        const SCSIUserParallelTask &request) {
    if (!owner || !state || !action) return false;
    // Queue completion behind the current kernel callback on the controller's
    // default queue. AuxiliaryQueue may be inside UserCreateTargetForID while
    // the SCSI family waits for this very completion.
    IODispatchQueue *defaultQueue = nullptr;
    if (owner->CopyDispatchQueue(kIOServiceDefaultQueueName, &defaultQueue) !=
            kIOReturnSuccess || !defaultQueue) return false;
    const SCSIUserParallelResponse response = makeWriteProtectedResponse(request);
    action->retain();
    owner->retain();
    defaultQueue->DispatchAsync(^{
        owner->ParallelTaskCompletion(action, response);
        action->release();
        owner->release();
    });
    defaultQueue->release();
    return true;
}

kern_return_t IMPL(H200Driver, SetPowerState) {
    os_log(OS_LOG_DEFAULT, "H200: SetPowerState entered flags=%08x", powerFlags);
    auto *state = ivars ? ivars->state.load() : nullptr;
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
        uint32_t id = 0;
        uint16_t command = UINT16_MAX;
        state->pci->ConfigurationRead32(0, &id);
        state->pci->ConfigurationRead16(4, &command);
        uint32_t doorbell = state->registers.read(MPI2_DOORBELL_OFFSET);
        if (MPT2ProfileForPCIIdentity(id) && command != UINT16_MAX &&
            doorbell != UINT32_MAX && !(doorbell & MPI2_DOORBELL_USED) &&
            (doorbell & MPI2_IOC_STATE_MASK) == MPI2_IOC_STATE_READY &&
            ((doorbell & MPI2_DOORBELL_WHO_INIT_MASK) >> MPI2_DOORBELL_WHO_INIT_SHIFT) != MPI2_WHOINIT_PCI_PEER) {
            state->pci->ConfigurationWrite16(4, command | 0x0006);
            state->topologyChanged = false;
            bool ok = state->session.start(true, true) == MPTSessionResult::success;
            if (ok) {
                state->topologyEnumerated = false;
                state->topologyChanged = false;
                state->discoveryTimeoutReported = false;
                state->discoveryStartTime = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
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
    const kern_return_t result = SetPowerState(powerFlags, SUPERDISPATCH);
    os_log(OS_LOG_DEFAULT, "H200: superclass SetPowerState returned 0x%x", result);
    return result;
}

// The framework must receive every required constraint before controller
// initialization returns. DriverKit supplies one contiguous I/O virtual range;
// the request builder may divide that range into smaller MPI SGE entries.
static OSDictionary *makeHBAConstraints() {
    struct Constraint { const char *key; uint64_t value; };
    const Constraint values[] = {
        {kIOMaximumSegmentCountReadKey, 1},
        {kIOMaximumSegmentCountWriteKey, 1},
        {kIOMaximumSegmentByteCountReadKey, kMPT2MaximumSCSITransferBytes},
        {kIOMaximumSegmentByteCountWriteKey, kMPT2MaximumSCSITransferBytes},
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

static kern_return_t setGlobalTransferLimits(IOUserSCSIParallelInterfaceController *driver) {
    OSDictionary *limits = OSDictionary::withCapacity(2);
    if (!limits) return kIOReturnNoMemory;
    OSNumber *readLimit = OSNumber::withNumber(kMPT2MaximumSCSITransferBytes, 64);
    OSNumber *writeLimit = OSNumber::withNumber(kMPT2MaximumSCSITransferBytes, 64);
    const bool inserted = readLimit && writeLimit &&
        limits->setObject(kIOMaximumByteCountReadKey, readLimit) &&
        limits->setObject(kIOMaximumByteCountWriteKey, writeLimit);
    if (readLimit) readLimit->release();
    if (writeLimit) writeLimit->release();
    if (!inserted) {
        limits->release();
        return kIOReturnNoMemory;
    }
    const kern_return_t result = driver->SetProperties(limits);
    limits->release();
    return result;
}

kern_return_t IMPL(H200Driver, UserInitializeController) {
    H200PhaseTimer phase("UserInitializeController");
    os_log(OS_LOG_DEFAULT, "H200: UserInitializeController entered bringup=%u facts=%u",
        enabledProperty(this, "H200EnableControllerBringup"),
        enabledProperty(this, "H200EnableIOCFacts"));
    if (!ivars || ivars->state) { os_log(OS_LOG_DEFAULT, "H200: init rejected: state unavailable"); return kIOReturnNotReady; }
    if (!enabledProperty(this, "H200EnableControllerBringup") &&
        !enabledProperty(this, "H200EnableIOCFacts")) return kIOReturnUnsupported;
    OSDictionary *constraints = makeHBAConstraints();
    if (!constraints) { os_log(OS_LOG_DEFAULT, "H200: init rejected: constraints allocation"); return kIOReturnNoMemory; }
    kern_return_t constraintsResult = UserReportHBAConstraints(constraints);
    constraints->release();
    if (constraintsResult != kIOReturnSuccess) { os_log(OS_LOG_DEFAULT, "H200: HBA constraints rejected 0x%x", constraintsResult); return constraintsResult; }
    const kern_return_t limitsResult = setGlobalTransferLimits(this);
    if (limitsResult != kIOReturnSuccess) {
        os_log(OS_LOG_DEFAULT, "H200: global transfer limits rejected 0x%x", limitsResult);
        return limitsResult;
    }
    os_log(OS_LOG_DEFAULT, "H200: transfer limits read/write=%llu segment=%llu sglSegment=%llu",
        static_cast<unsigned long long>(kMPT2MaximumSCSITransferBytes),
        static_cast<unsigned long long>(kMPT2MaximumSCSITransferBytes),
        static_cast<unsigned long long>(kMPT2MaximumSGLSegmentBytes));
    auto *pci = OSDynamicCast(IOPCIDevice, GetProvider());
    if (!pci) { os_log(OS_LOG_DEFAULT, "H200: provider is not IOPCIDevice"); return kIOReturnNotOpen; }
    kern_return_t openResult = pci->Open(this);
    if (openResult != kIOReturnSuccess) { os_log(OS_LOG_DEFAULT, "H200: PCI Open failed 0x%x", openResult); return kIOReturnNotOpen; }
    uint32_t id = 0;
    pci->ConfigurationRead32(0, &id);
    const auto *profile = MPT2ProfileForPCIIdentity(id);
    if (!profile) {
        os_log(OS_LOG_DEFAULT, "H200: unsupported Fusion-MPT PCI identity id=%08x; refusing DMA", id);
        pci->Close(this);
        return kIOReturnNoDevice;
    }
    os_log(OS_LOG_DEFAULT, "H200: selected Fusion-MPT profile=%{public}s identity=%08x",
        profile->name, id);
    void *memory = IOMallocZero(sizeof(H200DriverState));
    if (!memory) { pci->Close(this); return kIOReturnNoMemory; }
    auto *state = new (memory) H200DriverState(pci);
    if (ivars) {
        ivars->stopping.store(false);
        ivars->reconcileInFlight.store(false);
        ivars->reconcileFailed.store(false);
    }
    state->opened = true;
    IODispatchQueue *auxiliary = nullptr;
    IODispatchQueue *interruptQueue = nullptr;
    kern_return_t queueResult = IODispatchQueue::Create("H200Auxiliary", 0, 0, &auxiliary);
    if (queueResult == kIOReturnSuccess)
        queueResult = IODispatchQueue::Create("H200Interrupt", 0, 0, &interruptQueue);
    if (queueResult == kIOReturnSuccess)
        queueResult = SetDispatchQueue("AuxiliaryQueue", auxiliary);
    if (queueResult == kIOReturnSuccess)
        queueResult = SetDispatchQueue("InterruptQueue", interruptQueue);
    if (queueResult != kIOReturnSuccess) {
        if (interruptQueue) interruptQueue->release();
        if (auxiliary) auxiliary->release();
        os_log(OS_LOG_DEFAULT, "H200: dispatch queue setup failed 0x%x", queueResult);
        destroyState(state, this);
        return queueResult;
    }
    ivars->auxiliary = auxiliary;
    ivars->interruptQueue = interruptQueue;
    state->auxiliary = ivars->auxiliary;
    state->interruptQueue = ivars->interruptQueue;
    ivars->auxiliary = nullptr;
    ivars->interruptQueue = nullptr;
    // BAR MMIO is inaccessible until PCI memory decoding is enabled. Keep bus
    // mastering disabled until queue DMA has been allocated and IOC_INIT starts.
    uint16_t originalCommand = UINT16_MAX;
    pci->ConfigurationRead16(4, &originalCommand);
    if (originalCommand == UINT16_MAX) {
        os_log(OS_LOG_DEFAULT, "H200: PCI command register unreadable before BAR access");
        destroyState(state, this);
        return kIOReturnNoDevice;
    }
    state->originalCommand = originalCommand;
    state->commandChanged = true;
    pci->ConfigurationWrite16(4, originalCommand | 0x0002);
    uint16_t decodingCommand = UINT16_MAX;
    pci->ConfigurationRead16(4, &decodingCommand);
    os_log(OS_LOG_DEFAULT, "H200: PCI command before=%04x after memory enable=%04x",
        originalCommand, decodingCommand);
    if (decodingCommand == UINT16_MAX || !(decodingCommand & 0x0002)) {
        destroyState(state, this);
        return kIOReturnNotReady;
    }
    if (!state->registers.attach(pci)) {
        os_log(OS_LOG_DEFAULT, "H200: BAR1 register mapping failed");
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
    // Never reset a controller owned by a PCI peer. A faulted IOC cannot
    // accept IOC_FACTS or normal queue traffic; attempt the MPI hard reset
    // while bus mastering is still disabled, then require a fresh READY state.
    uint32_t doorbell = state->registers.read(MPI2_DOORBELL_OFFSET);
    const uint32_t iocState = doorbell & MPI2_IOC_STATE_MASK;
    const uint32_t owner = (doorbell & MPI2_DOORBELL_WHO_INIT_MASK) >>
                           MPI2_DOORBELL_WHO_INIT_SHIFT;
    if (doorbell == UINT32_MAX || (doorbell & MPI2_DOORBELL_USED) ||
        owner == MPI2_WHOINIT_PCI_PEER) {
        os_log(OS_LOG_DEFAULT, "H200: IOC not unowned READY doorbell=%08x state=%u used=%u owner=%u",
            doorbell, doorbell & MPI2_IOC_STATE_MASK,
            (doorbell & MPI2_DOORBELL_USED) != 0,
            owner);
        destroyState(state, this);
        return kIOReturnNotReady;
    }
    if (iocState == MPI2_IOC_STATE_FAULT) {
        uint16_t faultCode = 0;
        faultCode = static_cast<uint16_t>(doorbell & MPI2_DOORBELL_FAULT_CODE_MASK);
        if (decodingCommand & 0x0004) {
            os_log(OS_LOG_DEFAULT, "H200: refusing diagnostic reset while PCI bus mastering is enabled");
            destroyState(state, this);
            return kIOReturnNotReady;
        }
        os_log(OS_LOG_DEFAULT,
            "H200: IOC fault detected doorbell=%08x; attempting guarded diagnostic reset before DMA", doorbell);
        const auto reset = MPIDiagnosticResetFaultToReady(state->registers);
        doorbell = state->registers.read(MPI2_DOORBELL_OFFSET);
        if (reset != IOCDiagnosticResetResult::success ||
            (doorbell & MPI2_IOC_STATE_MASK) != MPI2_IOC_STATE_READY) {
            os_log(OS_LOG_DEFAULT,
                "H200: IOC fault recovery failed result=%u doorbell=%08x; no DMA was enabled",
                static_cast<unsigned>(reset), doorbell);
            destroyState(state, this);
            return kIOReturnNotReady;
        }
        os_log(OS_LOG_DEFAULT,
            "H200: IOC fault recovery confirmed READY priorFault=%04x doorbell=%08x; bus mastering remains disabled",
            faultCode, doorbell);
    } else if (iocState != MPI2_IOC_STATE_READY) {
        os_log(OS_LOG_DEFAULT,
            "H200: IOC is not READY; refusing to reset a non-fault state doorbell=%08x state=%u owner=%u",
            doorbell, iocState, owner);
        destroyState(state, this);
        return kIOReturnNotReady;
    }
    // Both queues are registered here before controller bring-up begins;
    // callbacks that require them can then run independently of this queue.
    kern_return_t ret = kIOReturnSuccess;
    if (ret == kIOReturnSuccess)
        ret = pci->ConfigureInterrupts(kIOInterruptTypePCIMessaged, 1, 1);
    if (ret == kIOReturnSuccess)
        ret = IOInterruptDispatchSource::Create(pci, 0, state->interruptQueue, &state->interrupt);
    if (ret == kIOReturnSuccess)
        ret = CreateActionInterruptOccurred(0, &state->interruptAction);
    if (ret == kIOReturnSuccess)
        ret = state->interrupt->SetHandler(state->interruptAction);
    if (ret != kIOReturnSuccess) {
        os_log(OS_LOG_DEFAULT, "H200: interrupt setup failed 0x%x", ret);
        destroyState(state, this);
        return ret;
    }
    uint16_t command = 0;
    pci->ConfigurationRead16(4, &command);
    if (command == UINT16_MAX) {
        os_log(OS_LOG_DEFAULT, "H200: PCI command register unreadable value=%04x", command);
        destroyState(state, this);
        return kIOReturnNoDevice;
    }
    pci->ConfigurationWrite16(4, command | 0x0006);
    uint16_t enabledCommand = UINT16_MAX;
    pci->ConfigurationRead16(4, &enabledCommand);
    os_log(OS_LOG_DEFAULT,
        "H200: PCI DMA enable before=%04x after=%04x MSE=%u BME=%u",
        command, enabledCommand,
        (enabledCommand & 0x0002) != 0,
        (enabledCommand & 0x0004) != 0);
    if (enabledCommand == UINT16_MAX || (enabledCommand & 0x0006) != 0x0006) {
        os_log(OS_LOG_DEFAULT,
            "H200: refusing IOC_INIT because PCI memory/bus mastering did not stick");
        destroyState(state, this);
        return kIOReturnNotReady;
    }
    state->registers.write(MPI2_HOST_INTERRUPT_MASK_OFFSET, UINT32_MAX);
    os_log(OS_LOG_DEFAULT, "H200 phase=Controller bring-up start");
    const uint64_t sessionStartedAt = H200Uptime();
    const auto result = state->session.start(false, true);
    os_log(OS_LOG_DEFAULT, "H200 phase=Controller bring-up done result=%{public}s code=%u duration_ms=%llu",
        MPTSessionResultName(result), static_cast<unsigned>(result),
        static_cast<unsigned long long>((H200Uptime() - sessionStartedAt) / 1000000ULL));
    if (result != MPTSessionResult::success) {
        const uint32_t failedDoorbell = state->registers.read(MPI2_DOORBELL_OFFSET);
        const uint32_t interruptStatus = state->registers.read(MPI2_HOST_INTERRUPT_STATUS_OFFSET);
        uint16_t failedCommand = UINT16_MAX;
        pci->ConfigurationRead16(4, &failedCommand);
        auto &queues = state->session.queues();
        const auto *request = reinterpret_cast<const uint8_t *>(queues.requestFrame(2));
        uint32_t requestWords[2]{};
        if (request) memcpy(requestWords, request, sizeof(requestWords));
        os_log(OS_LOG_DEFAULT, "H200: controller startup failed result=%u pciCommand=%04x MSE=%u BME=%u doorbell=%08x state=%u used=%u owner=%u HIS=%08x postIndex=%u freeIndex=%u replyDescriptor=%016llx requestDMA=%08x freeDMA=%08x postDMA=%08x requestWords=%08x:%08x",
            static_cast<unsigned>(result), failedCommand,
            (failedCommand & 0x0002) != 0, (failedCommand & 0x0004) != 0,
            failedDoorbell,
            failedDoorbell & MPI2_IOC_STATE_MASK,
            (failedDoorbell & MPI2_DOORBELL_USED) != 0,
            (failedDoorbell & MPI2_DOORBELL_WHO_INIT_MASK) >> MPI2_DOORBELL_WHO_INIT_SHIFT,
            interruptStatus, state->session.replies().index(), queues.freeQueueIndex(),
            static_cast<unsigned long long>(state->session.replies().pendingDescriptor()),
            static_cast<uint32_t>(queues.requestAddress()),
            static_cast<uint32_t>(queues.freeAddress()),
            static_cast<uint32_t>(queues.postAddress()), requestWords[0], requestWords[1]);
        destroyState(state, this);
        return kIOReturnError;
    }
    state->debug = enabledProperty(this, "H200Debug");
    state->session.config().setEventCallback([](const MPI2_EVENT_NOTIFICATION_REPLY *event, void *context) {
        auto *s = static_cast<H200DriverState *>(context);
        const uint16_t code = OSSwapLittleToHostInt16(event->Event);
        if (code == MPI2_EVENT_SAS_DISCOVERY) {
            const auto status = MPTGetSASDiscoveryStatus(
                event, s->session.queues().replyFrameSizeBytes());
            os_log(OS_LOG_DEFAULT, "H200: SAS discovery event status=%u", static_cast<unsigned>(status));
            return;
        }
        bool topologyNeedsRefresh = code == MPI2_EVENT_SAS_DEVICE_STATUS_CHANGE;
        if (code == MPI2_EVENT_SAS_TOPOLOGY_CHANGE_LIST) {
            MPTSASTopologySummary summary{};
            if (!MPTDecodeSASTopologyChange(event,
                    s->session.queues().replyFrameSizeBytes(), summary)) {
                os_log(OS_LOG_DEFAULT, "H200: malformed SAS topology event");
                s->topologyChanged = true;
                s->topologyChangeTime = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
                return;
            }
            topologyNeedsRefresh = MPTTopologySummaryRequiresRescan(summary);
            os_log(OS_LOG_DEFAULT,
                "H200: SAS topology phys=%u start=%u entries=%u changed=%u status=%u",
                summary.numPhys,
                summary.startPhy, summary.numEntries, summary.changedPhys,
                summary.expanderStatus);
        } else {
            os_log(OS_LOG_DEFAULT, "H200: SAS event=%04x", code);
        }
        if (topologyNeedsRefresh) {
            if (!s->topologyChanged) s->topologyChangeTime = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            s->topologyChanged = true;
        }
    }, state);
    ivars->state = state;
    os_log(OS_LOG_DEFAULT, "H200: IOC initialized, credits=%u readOnly=1",
           state->session.facts().RequestCredit);
    if (state->debug) {
        const auto &facts = state->session.facts();
        os_log(OS_LOG_DEFAULT, "H200: facts firmware=%08x requestWords=%u replyWords=%u highCredits=%u",
            facts.FWVersion.Word, facts.IOCRequestFrameSize, facts.ReplyFrameSize, facts.HighPriorityCredit);
    }
    return kIOReturnSuccess;
}

kern_return_t IMPL(H200Driver, UserStartController) {
    H200PhaseTimer phase("UserStartController");
    auto *state = ivars ? ivars->state.load() : nullptr;
    os_log(OS_LOG_DEFAULT, "H200: UserStartController entered state=%{public}s running=%u",
        state ? "present" : "null", state && state->session.running());
    if (!state || !state->session.running()) return kIOReturnNotReady;
    kern_return_t ret = CreateActionAsyncCreateTargetForID(sizeof(void *), &state->targetAction);
    if (ret != kIOReturnSuccess) {
        os_log(OS_LOG_DEFAULT, "H200: target action creation failed 0x%x", ret);
        return ret;
    }
    IODispatchQueue *queue = nullptr;
    ret = CopyDispatchQueue(kIOServiceDefaultQueueName, &queue);
    if (ret == kIOReturnSuccess) ret = IOTimerDispatchSource::Create(queue, &state->timer);
    if (queue) queue->release();
    if (ret == kIOReturnSuccess) ret = CreateActionTimerOccurred(0, &state->timerAction);
    if (ret == kIOReturnSuccess) ret = state->timer->SetHandler(state->timerAction);
    if (ret == kIOReturnSuccess) ret = state->timer->SetEnableWithCompletion(true, nullptr);
    if (ret == kIOReturnSuccess) ret = state->timer->WakeAtTime(kIOTimerClockUptimeRaw,
        clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + 1000000000ULL, 0);
    if (ret != kIOReturnSuccess) {
        os_log(OS_LOG_DEFAULT, "H200: timer setup failed 0x%x", ret);
        return ret;
    }
    ret = state->interrupt->SetEnableWithCompletion(true, nullptr);
    if (ret != kIOReturnSuccess) {
        os_log(OS_LOG_DEFAULT, "H200: interrupt enable failed 0x%x", ret);
        return ret;
    }
    state->registers.write(MPI2_HOST_INTERRUPT_MASK_OFFSET,
        UINT32_MAX & ~static_cast<uint32_t>(MPI2_HIM_REPLY_INT_MASK));
    state->discoveryStartTime = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    state->discoveryTimeoutReported = false;
    state->started = true;
    // SAS discovery and target publication are completed from TimerOccurred.
    // StartController must not wait for firmware discovery to signal completion.
    os_log(OS_LOG_DEFAULT, "H200: UserStartController returned 0x%x", ret);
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
    IODispatchQueue *defaultQueue = nullptr;
    if (CopyDispatchQueue(kIOServiceDefaultQueueName, &defaultQueue) != kIOReturnSuccess ||
        !defaultQueue) return;
    // The event source runs on InterruptQueue. Hop to the default queue before
    // touching controller state; only TimerOccurred consumes reply descriptors.
    retain();
    defaultQueue->DispatchAsync(^{
        auto *state = ivars ? ivars->state.load() : nullptr;
        if (state && state->started && state->timer)
            state->timer->WakeAtTime(kIOTimerClockUptimeRaw,
                clock_gettime_nsec_np(CLOCK_UPTIME_RAW), 0);
        release();
    });
    defaultQueue->release();
}

void IMPL(H200Driver, AsyncCreateTargetForID) {
    const bool destroy = (targetID & 0x80000000U) != 0;
    const bool finalOperation = (targetID & 0x40000000U) != 0;
    const uint32_t id = targetID & 0xFFU;
    const uint64_t targetStartedAt = H200Uptime();
    os_log(OS_LOG_DEFAULT, "H200 phase=Target %s start", destroy ? "destroy" : "publish");
    kern_return_t result = kIOReturnNotReady;
    if (ivars && !ivars->stopping.load() && id > 0 && id < 128) {
        if (destroy) {
            result = UserDestroyTargetForID(id);
        } else {
            // Apple documents NULL as a valid target-property dictionary.
            result = UserCreateTargetForID(id, nullptr);
        }
    }
    if (result != kIOReturnSuccess) {
        os_log(OS_LOG_DEFAULT, "H200 phase=Target %s failed status=0x%x duration_ms=%llu",
            destroy ? "destroy" : "publish", result,
            static_cast<unsigned long long>((H200Uptime() - targetStartedAt) / 1000000ULL));
        if (ivars) ivars->reconcileFailed.store(true);
    } else {
        os_log(OS_LOG_DEFAULT, "H200 phase=Target %s done duration_ms=%llu",
            destroy ? "destroy" : "publish",
            static_cast<unsigned long long>((H200Uptime() - targetStartedAt) / 1000000ULL));
    }
    if (finalOperation && ivars) {
        ivars->reconcileInFlight.store(false);
        release(); // matching retain in reconcileTargets()
    }
}

void IMPL(H200Driver, TimerOccurred) {
    auto *state = ivars ? ivars->state.load() : nullptr;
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
    const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (ivars && !ivars->reconcileInFlight.load() &&
        ivars->reconcileFailed.exchange(false)) {
        stopOnFault(state, this, "target publish/destroy failed");
        return;
    }
    const bool discoveryReady = state->session.discoveryCompleteAndAcksDrained();
    if (!state->topologyEnumerated && !discoveryReady &&
        !state->discoveryTimeoutReported &&
        now - state->discoveryStartTime > 60000000000ULL) {
        state->discoveryTimeoutReported = true;
        const uint32_t doorbell = state->registers.read(MPI2_DOORBELL_OFFSET);
        const uint32_t interruptStatus =
            state->registers.read(MPI2_HOST_INTERRUPT_STATUS_OFFSET);
        os_log(OS_LOG_DEFAULT,
            "H200: SAS discovery still pending after 60s; controller left operational HIS=%08x doorbell=%08x state=%u postIndex=%u freeIndex=%u configIdle=%u",
            interruptStatus, doorbell, doorbell & MPI2_IOC_STATE_MASK,
            session.replies().index(), session.queues().freeQueueIndex(),
            session.config().idleForPolledConfig());
    }
    if (!ivars->reconcileInFlight.load() && discoveryReady &&
        (!state->topologyEnumerated || state->topologyChanged)) {
        if (state->topologyEnumerated && state->topologyChanged &&
            now - state->topologyChangeTime > 10000000000ULL) {
            stopOnFault(state, this, "topology drain timeout");
            return;
        }
        if (!state->session.slots().activeCount() && state->session.config().idleForPolledConfig()) {
            SASDeviceRecord previous[128];
            memcpy(previous, state->session.targets(), sizeof(previous));
            state->topologyChanged = false;
            const uint64_t rescanStartedAt = H200Uptime();
            os_log(OS_LOG_DEFAULT, "H200 phase=CONFIG rescan start");
            const bool rescanSucceeded = state->session.refreshTopologyAfterDrain();
            os_log(OS_LOG_DEFAULT, "H200 phase=CONFIG rescan %s duration_ms=%llu",
                rescanSucceeded ? "done" : "failed",
                static_cast<unsigned long long>((H200Uptime() - rescanStartedAt) / 1000000ULL));
            if (!rescanSucceeded) {
                stopOnFault(state, this, "topology discovery failed");
                return;
            }
            if (!reconcileTargets(this, state, previous)) {
                stopOnFault(state, this, "target reconciliation failed");
                return;
            }
            state->topologyEnumerated = true;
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

kern_return_t IMPL(H200Driver, UserReportHBAHighestLogicalUnitNumber) {
    // First hardware passes expose only the standard direct-access LUN 0.
    // The full 0x3fff range caused macOS to probe phantom LUNs on enclosure
    // and expander targets before multi-LUN behavior had been qualified.
    *value = 0;
    return kIOReturnSuccess;
}
kern_return_t IMPL(H200Driver, UserDoesHBASupportSCSIParallelFeature) { *result = false; return kIOReturnSuccess; }
kern_return_t IMPL(H200Driver, UserInitializeTargetForID) {
    auto *state = ivars ? ivars->state.load() : nullptr;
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
    if (!state->session.queues().syncForDevice(frame,
            state->session.queues().requestFrameSizeBytes())) {
        stopOnFault(state, owner, "task management DMA sync failed");
        return kIOReturnSuccess;
    }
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
    return manageTask(this, ivars->state.load(), MPI2_SCSITASKMGMT_TASKTYPE_ABORT_TASK, t, l, q, response);
}
kern_return_t IMPL(H200Driver, UserAbortTaskSetRequest) {
    return manageTask(this, ivars->state.load(), MPI2_SCSITASKMGMT_TASKTYPE_ABRT_TASK_SET, t, l, 0, response);
}
kern_return_t IMPL(H200Driver, UserClearACARequest) {
    return manageTask(this, ivars->state.load(), MPI2_SCSITASKMGMT_TASKTYPE_CLR_ACA, t, l, 0, response);
}
kern_return_t IMPL(H200Driver, UserClearTaskSetRequest) {
    return manageTask(this, ivars->state.load(), MPI2_SCSITASKMGMT_TASKTYPE_CLEAR_TASK_SET, t, l, 0, response);
}
kern_return_t IMPL(H200Driver, UserLogicalUnitResetRequest) {
    return manageTask(this, ivars->state.load(), MPI2_SCSITASKMGMT_TASKTYPE_LOGICAL_UNIT_RESET, t, l, 0, response);
}
kern_return_t IMPL(H200Driver, UserTargetResetRequest) {
    return manageTask(this, ivars->state.load(), MPI2_SCSITASKMGMT_TASKTYPE_TARGET_RESET, t, 0, 0, response);
}
kern_return_t IMPL(H200Driver, UserReportInitiatorIdentifier) { *id = 0; return kIOReturnSuccess; }
kern_return_t IMPL(H200Driver, UserReportHighestSupportedDeviceID) { *id = 127; return kIOReturnSuccess; }
kern_return_t IMPL(H200Driver, UserReportMaximumTaskCount) {
    *count = 1; // Serialize diagnostic I/O until hardware stability is established.
    return kIOReturnSuccess;
}
kern_return_t IMPL(H200Driver, UserDoesHBAPerformDeviceManagement) { *result = true; return kIOReturnSuccess; }
kern_return_t IMPL(H200Driver, UserProcessParallelTask) {
    auto *state = ivars ? ivars->state.load() : nullptr;
    const bool targetEligible = state && request.fTargetID > 0 && request.fTargetID < 128 &&
        state->session.targets()[request.fTargetID].eligibleSCSITarget();
    const bool policyAllows = request.fCommandSize &&
        MPTReadOnlyTransferAllowed(request.fCommandDescriptorBlock, request.fCommandSize,
            request.fTransferDirection, request.fRequestedTransferCount);
    if (state && state->debug && request.fCommandSize)
        os_log(OS_LOG_DEFAULT, "H200: submit target=%llu opcode=%02x cdbBytes=%u direction=%u bytes=%llu active=%u",
            static_cast<unsigned long long>(request.fTargetID), request.fCommandDescriptorBlock[0],
            request.fCommandSize, request.fTransferDirection,
            static_cast<unsigned long long>(request.fRequestedTransferCount),
            state->session.slots().activeCount());
    // UserCreateTargetForID can synchronously initiate SCSI probes while
    // reconciliation is still in flight on the auxiliary queue. Submission
    // and reply processing remain serialized on the default queue.
    if (state && state->started && !state->topologyChanged && request.fCommandSize &&
        MPTReadOnlyWriteCDB(request.fCommandDescriptorBlock, request.fCommandSize) &&
        !MPTReadOnlyTransferAllowed(request.fCommandDescriptorBlock, request.fCommandSize,
            request.fTransferDirection, request.fRequestedTransferCount)) {
        if (completeWriteProtectedTaskAsync(this, state, completion, request)) {
            *response = kSCSIServiceResponse_Request_In_Process;
            os_log(OS_LOG_DEFAULT,
                "H200: blocked write CDB completed as DATA PROTECT target=%llu opcode=%02x bytes=%llu",
                static_cast<unsigned long long>(request.fTargetID),
                request.fCommandDescriptorBlock[0],
                static_cast<unsigned long long>(request.fRequestedTransferCount));
            return kIOReturnSuccess;
        }
    }
    if (!state || !state->started || state->topologyChanged || !targetEligible ||
        !policyAllows ||
        !state->tasks.submit(request, completion)) {
        os_log(OS_LOG_DEFAULT,
            "H200: task rejected target=%llu state=%u started=%u topologyChanged=%u targetEligible=%u policyAllowed=%u direction=%u cdbBytes=%u bytes=%llu active=%u opcode=%02x reconciling=%u",
            static_cast<unsigned long long>(request.fTargetID), state != nullptr,
            state && state->started, state && state->topologyChanged,
            targetEligible, policyAllows, request.fTransferDirection, request.fCommandSize,
            static_cast<unsigned long long>(request.fRequestedTransferCount),
            state ? state->session.slots().activeCount() : 0,
            request.fCommandSize ? request.fCommandDescriptorBlock[0] : 0,
            ivars && ivars->reconcileInFlight.load());
        *response = kSCSIServiceResponse_SERVICE_DELIVERY_OR_TARGET_FAILURE;
        return kIOReturnSuccess;
    }
    *response = kSCSIServiceResponse_Request_In_Process;
    return kIOReturnSuccess;
}
kern_return_t IMPL(H200Driver, UserGetDMASpecification) {
    *maxTransferSize = kH200DiagnosticTransferBytes;
    *alignment = 4;
    *numAddressBits = 64;
    *segmentType = kDMAOutputSegmentHost64;
    return kIOReturnSuccess;
}
kern_return_t IMPL(H200Driver, UserMapHBAData) {
    auto *state = ivars ? ivars->state.load() : nullptr;
    if (!state || state->nextTaskID == UINT32_MAX) return kIOReturnNotReady;
    *uniqueTaskID = ++state->nextTaskID;
    return kIOReturnSuccess;
}
kern_return_t IMPL(H200Driver, UserMapBundledParallelTaskCommandAndResponseBuffers) { return kIOReturnUnsupported; }
void IMPL(H200Driver, ParallelTaskCompletion) {}
void IMPL(H200Driver, BundledParallelTaskCompletion) {}
void IMPL(H200Driver, UserProcessBundledParallelTasks) {}
