// SPDX-License-Identifier: BSD-2-Clause
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOCommandGate.h>
#include <kern/thread_call.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <libkern/OSByteOrder.h>
#include <mach/kmod.h>
#include <kern/clock.h>
#include <IOKit/scsi/spi/IOSCSIParallelInterfaceController.h>
#include <IOKit/scsi/spi/IOSCSIParallelControllerCharacteristics.h>
#include <IOKit/storage/IOStorageProtocolCharacteristics.h>

#include "IOCFacts.hpp"
#include "KextDmaBuffer.hpp"
#include "KextDataDma.hpp"
#include "MPTQueues.hpp"
#include "MPTScsiRequest.hpp"
#include "MPTCommandSlots.hpp"
#include "MPTRequestPoster.hpp"
#include "MPTReplyQueue.hpp"
#include "MPTScsiReply.hpp"
#include "MPTSubmission.hpp"
#include "IOCInit.hpp"
#include "IOCReset.hpp"
#include "MPTTaskManagement.hpp"
#include "MPTTaskManagementLease.hpp"
#include "MPTRequestSlotLayout.hpp"
#include "MPTRegisterWindow.hpp"
#include "MPTConfigTransport.hpp"
#include "MPTReadOnlyPolicy.hpp"
#include "SASDeviceDiscovery.hpp"
#include "SASDeviceTargetMap.hpp"
#include "H200TaskContext.hpp"

static_assert(kSCSIDataTransfer_NoDataTransfer ==
              static_cast<UInt8>(MPTScsiDataDirection::noData));
static_assert(kSCSIDataTransfer_FromInitiatorToTarget ==
              static_cast<UInt8>(MPTScsiDataDirection::fromInitiator));
static_assert(kSCSIDataTransfer_FromTargetToInitiator ==
              static_cast<UInt8>(MPTScsiDataDirection::fromTarget));
static_assert(kSCSITask_SIMPLE == static_cast<SCSITaskAttribute>(
              MPTScsiTaskAttribute::simple));
static_assert(kSCSITask_ORDERED == static_cast<SCSITaskAttribute>(
              MPTScsiTaskAttribute::ordered));
static_assert(kSCSITask_HEAD_OF_QUEUE == static_cast<SCSITaskAttribute>(
              MPTScsiTaskAttribute::headOfQueue));
static_assert(kSCSITask_ACA == static_cast<SCSITaskAttribute>(
              MPTScsiTaskAttribute::aca));

namespace {
bool gH200DebugEnabled = false;
#define H200_DEBUG_LOG(...) \
    do { if (gH200DebugEnabled) IOLog("H200Probe: DEBUG " __VA_ARGS__); } while (0)

kern_return_t moduleHook(kmod_info_t *, void *) {
    return KERN_SUCCESS;
}

constexpr UInt8 registerBAR = 0x14; // PCI BAR1, byte offset in config space

struct Registers {
    volatile void *base;

    uint32_t read(uint32_t offset) {
        return OSReadLittleInt32(base, offset);
    }

    void write(uint32_t offset, uint32_t value) {
        OSWriteLittleInt32(base, offset, value);
    }

    void pauseOneMillisecond() {
        IOSleep(1);
    }
};
}

template class MPTQueues<KextDmaBuffer>;
template class MPTReplyQueue<MPTQueues<KextDmaBuffer>>;
template class MPTRequestPoster<Registers>;
template class MPTSubmission<MPTQueues<KextDmaBuffer>, Registers>;
template class MPIHandshake<Registers>;
template class IOCInitializer<Registers, MPTQueues<KextDmaBuffer>>;
template class MPTConfigTransport<Registers, MPTQueues<KextDmaBuffer>>;
using H200ConfigTransport = MPTConfigTransport<Registers, MPTQueues<KextDmaBuffer>>;
using SASRecordConsumer = bool (*)(const SASDeviceRecord &);
template bool SASDeviceDiscovery<H200ConfigTransport>::enumerate<SASRecordConsumer>(
    SASRecordConsumer, unsigned);

extern "C" {
KMOD_EXPLICIT_DECL(org.h200probe.driver, "0.1.0", moduleHook, moduleHook)
}

class H200Probe : public IOService {
    OSDeclareDefaultStructors(H200Probe)

public:
    bool start(IOService *provider) override;
};

OSDefineMetaClassAndStructors(H200Probe, IOService)

namespace { struct H200Runtime; }
namespace {
struct H200ParallelSubmitContext {
    SCSIParallelTaskIdentifier task;
    SCSITargetIdentifier target;
    const UInt8 *cdb;
    UInt8 cdbLength;
    UInt8 lun[8];
    UInt8 taskAttribute;
    UInt8 direction;
    UInt64 transferLength;
    UInt32 segmentCount;
    H200TaskContext *taskContext;
    SCSIServiceResponse response =
        kSCSIServiceResponse_SERVICE_DELIVERY_OR_TARGET_FAILURE;
};
}

// Apple's SCSI parallel family integration. The IOKit personality stays
// property-gated in Info.plist until hardware and recovery behavior are proven.
class H200SASController : public IOSCSIParallelInterfaceController {
    OSDeclareDefaultStructors(H200SASController)

private:
    IOPCIDevice *pci_ = nullptr;
    IOMemoryMap *bar_ = nullptr;
    H200Runtime *runtime_ = nullptr;
    thread_call_t topologyRefreshCall_ = nullptr;
    UInt8 writableTestTargetID_ = 0;
    bool busMasterEnabledByDriver_ = false;
    bool readOnlyMode_ = false;
    bool running_ = false;
    bool topologyRefreshInProgress_ = false;
    bool topologyRefreshStopRequested_ = false;
    SASDeviceRecord previousTopology_[128]{};
    bool reconcileTargets(const SASDeviceRecord previous[128]);
    bool refreshSASDevices();
    static void topologyRefreshThreadCall(thread_call_param_t, thread_call_param_t);
    IOReturn finishTopologyRefreshAction(void *context, void *, void *, void *);
    void scheduleTopologyRefresh();
    bool createSASTarget(SCSITargetIdentifier targetID);
    IOReturn submitParallelTaskAction(void *context, void *, void *, void *);
    IOReturn performTaskManagementAction(void *context, void *, void *, void *);
    SCSIServiceResponse performTaskManagement(uint8_t taskType,
        SCSITargetIdentifier target, SCSILogicalUnitNumber lun,
        SCSITaggedTaskIdentifier tag, bool recoverOnTimeout = true);
    bool taskManagementTaskDrained(uint8_t taskType,
        SCSITargetIdentifier target, const uint8_t lunBytes[8], uint16_t taskSMID);
    void recoverController(SCSIParallelTaskIdentifier timedOutTask);

public:
    bool InitializeController() override;
    void TerminateController() override;
    SCSILogicalUnitNumber ReportHBAHighestLogicalUnitNumber() override {
        return MPTTaskManagement::kMaximumLogicalUnitNumber;
    }
    bool DoesHBASupportSCSIParallelFeature(SCSIParallelFeature) override { return false; }
    bool DoesHBAPerformAutoSense() override { return true; }
    bool DoesHBASupportMultiPathing() override { return false; }
    bool InitializeTargetForID(SCSITargetIdentifier targetID) override;
    SCSIServiceResponse AbortTaskRequest(SCSITargetIdentifier, SCSILogicalUnitNumber,
                                         SCSITaggedTaskIdentifier) override;
    SCSIServiceResponse AbortTaskSetRequest(SCSITargetIdentifier,
                                            SCSILogicalUnitNumber) override;
    SCSIServiceResponse ClearACARequest(SCSITargetIdentifier,
                                        SCSILogicalUnitNumber) override;
    SCSIServiceResponse ClearTaskSetRequest(SCSITargetIdentifier,
                                            SCSILogicalUnitNumber) override;
    SCSIServiceResponse LogicalUnitResetRequest(SCSITargetIdentifier,
                                                SCSILogicalUnitNumber) override;
    SCSIServiceResponse TargetResetRequest(SCSITargetIdentifier) override;
    SCSIInitiatorIdentifier ReportInitiatorIdentifier() override {
        return kSASInitiatorIdentifier;
    }
    SCSIDeviceIdentifier ReportHighestSupportedDeviceID() override {
        return kSASHighestTargetIdentifier;
    }
    UInt32 ReportMaximumTaskCount() override;
    void ReportHBAConstraints(OSDictionary *constraints) override;
    UInt32 ReportHBASpecificTaskDataSize() override { return sizeof(H200TaskContext); }
    UInt32 ReportHBASpecificDeviceDataSize() override { return 0; }
    bool DoesHBAPerformDeviceManagement() override { return true; }
    bool InitializeDMASpecification(IODMACommand *command) override {
        return command && command->initWithSpecification(
            kIODMACommandOutputHost64, 64, MPI2_SGE_LENGTH_MASK,
            IODMACommand::kMapped, UINT32_MAX, 4);
    }
    bool StartController() override;
    void StopController() override;
    bool FilterInterruptRequest() override;
    void HandleInterruptRequest() override;
    void HandleTimeout(SCSIParallelTaskIdentifier) override;
    SCSIServiceResponse ProcessParallelTask(SCSIParallelTaskIdentifier) override;
};

OSDefineMetaClassAndStructors(H200SASController, IOSCSIParallelInterfaceController)

namespace {
struct H200Runtime {
    KextDmaBuffer dma;
    MPTQueues<KextDmaBuffer> queues{dma};
    MPTCommandSlots slots;
    uint16_t taskManagementSMID = 0;
    uint16_t eventAckSMID = 0;
    MPTReplyQueue<MPTQueues<KextDmaBuffer>> replies{queues};
    Registers registers{nullptr};
    MPTRequestPoster<Registers> poster{registers};
    MPTSubmission<MPTQueues<KextDmaBuffer>, Registers> submission{
        queues, slots, poster};
    IOCInitializer<Registers, MPTQueues<KextDmaBuffer>> initializer{registers, queues};
    MPTConfigTransport<Registers, MPTQueues<KextDmaBuffer>> config{
        registers, queues, slots, replies, poster, eventAckSMID};
    MPI2_IOC_FACTS_REPLY facts{};
    SASDeviceRecord devices[128]{};
    SASDeviceRecord remappedDevices[128]{};
    SASDeviceList discoveredDevices{};
    // Index zero is reserved for ReportInitiatorIdentifier().
    unsigned deviceCount = kSASFirstTargetIdentifier;
    bool eventAckInFlight = false;
    uint32_t debugEventCount = 0;
    struct PendingEventAck { uint16_t event = 0; uint32_t context = 0; };
    static constexpr unsigned kPendingEventAckCapacity = 1024;
    PendingEventAck pendingEventAcks[kPendingEventAckCapacity]{};
    unsigned pendingEventAckHead = 0;
    unsigned pendingEventAckCount = 0;
    bool topologyChangePending = false;
    bool sasDiscoveryInProgress = false;
    bool taskManagementBusy = false;
    MPTTaskManagementLease taskManagementLease;
    uint16_t taskManagementHandle = 0;
    uint8_t taskManagementType = 0;
    bool taskManagementReplyReady = false;
    bool taskManagementSucceeded = false;
    uint8_t taskManagementEvent = 0;

    static void configEventCallback(
        const MPI2_EVENT_NOTIFICATION_REPLY *event, void *context) {
        auto *runtime = static_cast<H200Runtime *>(context);
        if (runtime) runtime->recordEvent(event);
    }

    bool eventAcksIdle() const {
        return !eventAckInFlight && pendingEventAckCount == 0;
    }

    void resetEventStateAfterConfirmedIOCReset() {
        taskManagementLease.resetAfterConfirmedIOCReset();
        eventAckInFlight = false;
        pendingEventAckHead = 0;
        pendingEventAckCount = 0;
        memset(pendingEventAcks, 0, sizeof(pendingEventAcks));
        topologyChangePending = false;
        sasDiscoveryInProgress = false;
    }

    void recordEvent(const MPI2_EVENT_NOTIFICATION_REPLY *event) {
        if (!MPTEventNotificationIsValid(event, queues.replyFrameSizeBytes())) return;
        const uint16_t eventCode = OSSwapLittleToHostInt16(event->Event);
        H200_DEBUG_LOG("event #%u code=0x%04x context=0x%08x ack=%u dataWords=%u\n",
            ++debugEventCount, eventCode,
            OSSwapLittleToHostInt32(event->EventContext), event->AckRequired,
            OSSwapLittleToHostInt16(event->EventDataLength));
        if (eventCode == MPI2_EVENT_SAS_DISCOVERY) {
            switch (MPTGetSASDiscoveryStatus(event, queues.replyFrameSizeBytes())) {
                case MPTSASDiscoveryStatus::inProgress:
                    sasDiscoveryInProgress = true;
                    break;
                case MPTSASDiscoveryStatus::complete:
                    sasDiscoveryInProgress = false;
                    topologyChangePending = true;
                    break;
                default:
                    break;
            }
        } else if (eventCode == MPI2_EVENT_SAS_TOPOLOGY_CHANGE_LIST ||
                   eventCode == MPI2_EVENT_SAS_DEVICE_STATUS_CHANGE) {
            topologyChangePending = true;
        }
    }

    void beginDiscovery() {
        discoveredDevices.count = 0;
        memset(discoveredDevices.records, 0, sizeof(discoveredDevices.records));
    }

    bool publishDiscovery() {
        if (!SASDeviceTargetMap::rebuild(devices, discoveredDevices,
                                         remappedDevices)) return false;
        memcpy(devices, remappedDevices, sizeof(devices));
        deviceCount = SASDeviceTargetMap::highWaterMark(devices);
        for (unsigned target = kSASFirstTargetIdentifier;
             target < deviceCount; ++target) {
            if (!devices[target].eligibleSCSITarget()) continue;
            H200_DEBUG_LOG("target-map id=%u handle=0x%04x sas=%016llx deviceInfo=0x%08x phy=%u port=%u sata=%u\n",
                target, devices[target].handle,
                static_cast<unsigned long long>(devices[target].sasAddress),
                devices[target].deviceInfo, devices[target].phyNumber,
                devices[target].physicalPort, devices[target].sataDevice);
        }
        return true;
    }

    bool initializeSlots() {
        MPTRequestSlotLayout layout{};
        if (!MPTRequestSlotLayout::make(facts, layout)) return false;
        // Match FreeBSD mps SMID layout: high-priority credits start at 1,
        // standard request credits follow them. Reserve the final normal SMID
        // for event acknowledgements and one high-priority SMID for task mgmt.
        taskManagementSMID = layout.taskManagementSMID;
        eventAckSMID = layout.eventAckSMID;
        H200_DEBUG_LOG("SMID layout: IOC credits=%u high-priority=%u task-mgmt=%u event-ack=%u normal=[%u..%u]\n",
            facts.RequestCredit, facts.HighPriorityCredit,
            taskManagementSMID, eventAckSMID, layout.firstNormalSMID,
            layout.firstNormalSMID + layout.normalTaskCount - 1);
        return slots.initialize(layout.normalTaskCount, layout.firstNormalSMID);
    }

    bool resetToReady() {
        const uint32_t before = registers.base
            ? registers.read(MPI2_DOORBELL_OFFSET) : UINT32_MAX;
        H200_DEBUG_LOG("IOC reset begin: doorbell=0x%08x\n", before);
        const bool ok = registers.base &&
            MPIMessageUnitResetToReady(registers) == IOCResetResult::success;
        H200_DEBUG_LOG("IOC reset %s: doorbell=0x%08x\n", ok ? "ready" : "failed",
            registers.base ? registers.read(MPI2_DOORBELL_OFFSET) : UINT32_MAX);
        return ok;
    }

    bool refreshFacts() {
        return IOCFactsReader<Registers>(registers).read(facts) == FactsResult::success;
    }

    bool postNextEventAck() {
        if (eventAckInFlight || !pendingEventAckCount) return true;
        auto *frame = queues.requestFrame(eventAckSMID);
        if (!frame) return false;
        MPI2_EVENT_ACK_REQUEST request{};
        request.Function = MPI2_FUNCTION_EVENT_ACK;
        request.Event = pendingEventAcks[pendingEventAckHead].event;
        request.EventContext = pendingEventAcks[pendingEventAckHead].context;
        memset(frame, 0, queues.requestFrameSizeBytes());
        memcpy(frame, &request, sizeof(request));
        MPI2_REQUEST_DESCRIPTOR_UNION descriptor{};
        memset(&descriptor, 0, sizeof(descriptor));
        descriptor.Default.RequestFlags = MPI2_REQ_DESCRIPT_FLAGS_DEFAULT_TYPE;
        descriptor.Default.SMID = OSSwapHostToLittleInt16(eventAckSMID);
        __sync_synchronize();
        poster.post(descriptor);
        pendingEventAckHead = (pendingEventAckHead + 1) % kPendingEventAckCapacity;
        --pendingEventAckCount;
        eventAckInFlight = true;
        return true;
    }

    bool queueEventAck(const MPI2_EVENT_NOTIFICATION_REPLY *event) {
        if (!event || event->AckRequired != MPI2_EVENT_NOTIFICATION_ACK_REQUIRED)
            return true;
        if (pendingEventAckCount == kPendingEventAckCapacity) return false;
        const unsigned tail =
            (pendingEventAckHead + pendingEventAckCount) % kPendingEventAckCapacity;
        pendingEventAcks[tail].event = event->Event;
        pendingEventAcks[tail].context = event->EventContext;
        ++pendingEventAckCount;
        return postNextEventAck();
    }

    bool completeEventAck(const MPI2_EVENT_ACK_REPLY *reply) {
        if (!eventAckInFlight || !MPTEventAckReplyIsSuccess(
                reply, queues.replyFrameSizeBytes())) return false;
        eventAckInFlight = false;
        return postNextEventAck();
    }

    bool releaseSafely() {
        if (initializer.initialized() || initializer.retainsDmaForRecovery()) {
            H200_DEBUG_LOG("releaseSafely: IOC initialized=%u retainsDMA=%u\n",
                initializer.initialized(), initializer.retainsDmaForRecovery());
            if (!resetToReady() || !initializer.releaseAfterConfirmedReset()) {
                dma.abandonForSafety();
                IOLog("H200Probe: IOC reset not confirmed; pinning queue memory rather than freeing it\n");
                return true;
            }
            return true;
        }
        return true;
    }
};

bool collectSASDevice(const SASDeviceRecord &record, void *context) {
    auto *devices = static_cast<SASDeviceList *>(context);
    return devices && devices->append(record);
}
}

bool H200SASController::createSASTarget(SCSITargetIdentifier targetID) {
    if (!runtime_ || targetID >= runtime_->deviceCount ||
        !runtime_->devices[targetID].eligibleSCSITarget()) return false;
    OSDictionary *properties = OSDictionary::withCapacity(2);
    if (!properties) return false;
    OSData *address = OSData::withBytes(&runtime_->devices[targetID].sasAddress,
                                        sizeof(runtime_->devices[targetID].sasAddress));
    OSNumber *identifier = OSNumber::withNumber(targetID, 8);
    if (!address || !identifier) {
        if (address) address->release();
        if (identifier) identifier->release();
        properties->release();
        return false;
    }
    bool set = properties->setObject(kIOPropertySASAddressKey, address);
    set = properties->setObject("H200TargetIdentifier", identifier) && set;
    address->release();
    identifier->release();
    const bool created = set && CreateTargetForID(targetID, properties);
    H200_DEBUG_LOG("target publication id=%llu sas=%016llx result=%s\n",
        static_cast<unsigned long long>(targetID),
        static_cast<unsigned long long>(runtime_->devices[targetID].sasAddress),
        created ? "ok" : "failed");
    properties->release();
    return created;
}

bool H200SASController::reconcileTargets(const SASDeviceRecord previous[128]) {
    if (!runtime_ || !previous) return false;
    bool targetsPublished = true;
    for (unsigned target = kSASFirstTargetIdentifier;
         target <= kSASHighestTargetIdentifier; ++target) {
        const bool wasPresent = previous[target].eligibleSCSITarget();
        const bool isPresent = runtime_->devices[target].eligibleSCSITarget();
        const bool sameDevice = wasPresent && isPresent &&
            previous[target].sasAddress == runtime_->devices[target].sasAddress;
        if (wasPresent && !sameDevice) DestroyTargetForID(target);
    }
    for (unsigned target = kSASFirstTargetIdentifier;
         target <= kSASHighestTargetIdentifier; ++target) {
        const bool wasPresent = previous[target].eligibleSCSITarget();
        const bool isPresent = runtime_->devices[target].eligibleSCSITarget();
        const bool sameDevice = wasPresent && isPresent &&
            previous[target].sasAddress == runtime_->devices[target].sasAddress;
        if (isPresent && !sameDevice && !createSASTarget(target)) {
            IOLog("H200Probe: could not publish SAS target %u\n", target);
            runtime_->devices[target] = {};
            targetsPublished = false;
        }
    }
    runtime_->deviceCount = SASDeviceTargetMap::highWaterMark(runtime_->devices);
    return targetsPublished;
}

bool H200SASController::refreshSASDevices() {
    if (!runtime_ || !runtime_->initializer.initialized() ||
        runtime_->slots.activeCount() || !runtime_->eventAcksIdle() ||
        runtime_->sasDiscoveryInProgress) return false;
    runtime_->beginDiscovery();
    SASDeviceDiscovery<decltype(runtime_->config)> discovery(runtime_->config);
    auto collect = [list = &runtime_->discoveredDevices](
        const SASDeviceRecord &record) { return collectSASDevice(record, list); };
    if (!discovery.enumerate(collect) || !runtime_->publishDiscovery()) {
        runtime_->beginDiscovery();
        return false;
    }
    return true;
}

void H200SASController::topologyRefreshThreadCall(
    thread_call_param_t parameter, thread_call_param_t) {
    auto *controller = static_cast<H200SASController *>(parameter);
    if (!controller) return;
    bool succeeded = controller->refreshSASDevices();
    IOCommandGate *gate = controller->GetCommandGate();
    if (gate) {
        gate->runAction(OSMemberFunctionCast(IOCommandGate::Action, controller,
            &H200SASController::finishTopologyRefreshAction),
            &succeeded);
    }
}

IOReturn H200SASController::finishTopologyRefreshAction(
    void *context, void *, void *, void *) {
    if (!runtime_ || !topologyRefreshInProgress_) return kIOReturnNotReady;
    const bool success = context && *static_cast<bool *>(context);
    H200_DEBUG_LOG("topology refresh completion success=%u pending=%u\n",
        success, runtime_->topologyChangePending);
    const bool rescan = success && runtime_->topologyChangePending;
    if (success && !reconcileTargets(previousTopology_)) {
        IOLog("H200Probe: SAS target reconciliation was incomplete\n");
    } else if (!success) {
        IOLog("H200Probe: deferred SAS topology refresh failed\n");
    }
    runtime_->topologyChangePending = false;
    topologyRefreshInProgress_ = false;
    if (topologyRefreshStopRequested_) return kIOReturnSuccess;
    if (!success && runtime_->config.poisoned()) {
        recoverController(nullptr);
        return kIOReturnSuccess;
    }
    running_ = true;
    runtime_->registers.write(MPI2_HOST_INTERRUPT_STATUS_OFFSET, 0);
    runtime_->registers.write(MPI2_HOST_INTERRUPT_MASK_OFFSET,
        UINT32_MAX & ~static_cast<uint32_t>(MPI2_HIM_REPLY_INT_MASK));
    EnableInterrupt();
    if (rescan) scheduleTopologyRefresh();
    return kIOReturnSuccess;
}

void H200SASController::scheduleTopologyRefresh() {
    if (!runtime_ || !topologyRefreshCall_ || topologyRefreshInProgress_) return;
    H200_DEBUG_LOG("topology refresh scheduled activeSMIDs=%u ackIdle=%u\n",
        runtime_->slots.activeCount(), runtime_->eventAcksIdle());
    memcpy(previousTopology_, runtime_->devices, sizeof(previousTopology_));
    topologyRefreshInProgress_ = true;
    topologyRefreshStopRequested_ = false;
    running_ = false;
    DisableInterrupt();
    runtime_->registers.write(MPI2_HOST_INTERRUPT_MASK_OFFSET, UINT32_MAX);
    if (thread_call_enter(topologyRefreshCall_)) {
        IOLog("H200Probe: topology refresh was already queued\n");
    }
}

bool H200SASController::InitializeController() {
    // Intentionally opt-in; the shipped personality sets this property false.
    if (getProperty("H200EnableSASDriver") != kOSBooleanTrue) return false;
    gH200DebugEnabled = getProperty("H200Debug") == kOSBooleanTrue;
    H200_DEBUG_LOG("SAS InitializeController begin provider=%s\n",
                   getProvider() ? getProvider()->getName() : "<none>");
    readOnlyMode_ = getProperty("H200ReadOnly") != kOSBooleanFalse;
    if (auto *target = OSDynamicCast(OSNumber, getProperty("H200WriteTestTarget"))) {
        const UInt32 targetID = target->unsigned32BitValue();
        if (targetID > kSASHighestTargetIdentifier) {
            IOLog("H200Probe: invalid write-test target ID %u\n", targetID);
            return false;
        }
        writableTestTargetID_ = static_cast<UInt8>(targetID);
    }
    setProperty("H200ReadOnlyEnforced", readOnlyMode_);
    setProperty("H200WritableTestTarget", writableTestTargetID_, 8);
    IOLog("H200Probe: SAS driver enabled; read-only CDB policy %s; write-test target %u\n",
          readOnlyMode_ ? "ON" : "OFF", writableTestTargetID_);

    auto *pci = OSDynamicCast(IOPCIDevice, getProvider());
    if (!pci || pci->configRead32(0x00) != 0x00721000 ||
        pci->configRead32(0x2c) != 0x1f1c1028) return false;
    H200_DEBUG_LOG("PCI IDs verified: vendor/device=0x%08x subsystem=0x%08x class=0x%08x\n",
        pci->configRead32(0x00), pci->configRead32(0x2c), pci->configRead32(0x08));
    pci_ = pci;

    auto *map = pci_->mapDeviceMemoryWithRegister(registerBAR, kIOMapInhibitCache);
    if (!map || !MPTRegisterWindowFits(map->getLength()) ||
        !map->getVirtualAddress()) {
        if (map) map->release();
        pci_ = nullptr;
        return false;
    }
    bar_ = map;
    H200_DEBUG_LOG("BAR mapping: register=0x%02x length=%llu mapped=%u\n",
        registerBAR, static_cast<unsigned long long>(bar_->getLength()),
        bar_->getVirtualAddress() != 0);

    constexpr UInt8 commandOffset = 0x04;
    constexpr UInt16 memorySpaceEnabled = 0x0002;
    constexpr UInt16 busMasterEnabled = 0x0004;
    const UInt16 pciCommand = pci_->configRead16(commandOffset);
    H200_DEBUG_LOG("PCI command register=0x%04x memory=%u bus-master=%u\n",
        pciCommand, !!(pciCommand & memorySpaceEnabled),
        !!(pciCommand & busMasterEnabled));
    if (pciCommand == UINT16_MAX || !(pciCommand & memorySpaceEnabled)) {
        IOLog("H200Probe: PCI memory decoding is disabled\n");
        bar_->release();
        bar_ = nullptr;
        pci_ = nullptr;
        return false;
    }
    if (!(pciCommand & busMasterEnabled)) {
        if (!pci_->setBusLeadEnable(true)) {
            IOLog("H200Probe: could not enable PCI bus mastering for DMA\n");
            bar_->release();
            bar_ = nullptr;
            pci_ = nullptr;
            return false;
        }
        busMasterEnabledByDriver_ = true;
    }

    runtime_ = new H200Runtime;
    if (!runtime_) {
        if (busMasterEnabledByDriver_) {
            pci_->setBusLeadEnable(false);
            busMasterEnabledByDriver_ = false;
        }
        bar_->release(); bar_ = nullptr;
        pci_ = nullptr;
        return false;
    }
    runtime_->config.setEventCallback(&H200Runtime::configEventCallback, runtime_);
    auto fail = [this]() {
        H200_DEBUG_LOG("InitializeController failed; begin safe cleanup\n");
        if (topologyRefreshCall_) {
            thread_call_cancel_wait(topologyRefreshCall_);
            thread_call_free(topologyRefreshCall_);
            topologyRefreshCall_ = nullptr;
        }
        if (runtime_) {
            runtime_->releaseSafely();
            runtime_->~H200Runtime();
            IOFree(runtime_, sizeof(H200Runtime));
            runtime_ = nullptr;
        }
        if (bar_) { bar_->release(); bar_ = nullptr; }
        if (pci_ && busMasterEnabledByDriver_) {
            pci_->setBusLeadEnable(false);
            busMasterEnabledByDriver_ = false;
        }
        pci_ = nullptr; // superclass owns and closes the PCI provider
        return false;
    };
    runtime_->registers.base = reinterpret_cast<volatile void *>(bar_->getVirtualAddress());
    const uint32_t initialDoorbell = runtime_->registers.read(MPI2_DOORBELL_OFFSET);
    H200_DEBUG_LOG("IOC initial doorbell=0x%08x state=%u owner=%u\n",
        initialDoorbell, initialDoorbell & MPI2_IOC_STATE_MASK,
        (initialDoorbell & MPI2_DOORBELL_WHO_INIT_MASK) >> MPI2_DOORBELL_WHO_INIT_SHIFT);
    if (initialDoorbell == UINT32_MAX) return fail();
    const uint32_t initialOwner = (initialDoorbell & MPI2_DOORBELL_WHO_INIT_MASK) >>
                                  MPI2_DOORBELL_WHO_INIT_SHIFT;
    if (initialOwner == MPI2_WHOINIT_PCI_PEER) {
        IOLog("H200Probe: SAS2008 is owned by a PCI peer; refusing IOC reset\n");
        return fail();
    }
    if ((initialDoorbell & MPI2_IOC_STATE_MASK) == MPI2_IOC_STATE_OPERATIONAL &&
        !runtime_->resetToReady()) {
        IOLog("H200Probe: could not return operational IOC to READY\n");
        return fail();
    }
    const auto factsResult = IOCFactsReader<Registers>(runtime_->registers).read(runtime_->facts);
    H200_DEBUG_LOG("IOC Facts result=%u firmware=%u.%u.%u.%u mpi=0x%04x product=0x%04x ports=%u credits=%u replyDepth=%u\n",
        static_cast<unsigned>(factsResult), runtime_->facts.FWVersion.Struct.Major,
        runtime_->facts.FWVersion.Struct.Minor, runtime_->facts.FWVersion.Struct.Unit,
        runtime_->facts.FWVersion.Struct.Dev, runtime_->facts.MsgVersion,
        runtime_->facts.ProductID, runtime_->facts.NumberOfPorts,
        runtime_->facts.RequestCredit, runtime_->facts.MaxReplyDescriptorPostQueueDepth);
    if (factsResult != FactsResult::success) return fail();
    if (!runtime_->initializeSlots()) return fail();
    const auto initResult = runtime_->initializer.initialize(runtime_->facts);
    H200_DEBUG_LOG("IOC Init result=%u state=0x%08x\n",
        static_cast<unsigned>(initResult), runtime_->registers.read(MPI2_DOORBELL_OFFSET));
    if (initResult != IOCInitResult::success) {
        return fail();
    }
    H200_DEBUG_LOG("queues: requestFrame=%u replyFrame=%u freeDepth=%u postDepth=%u configBytes=%llu senseBytes=%llu chainBytes=%llu\n",
        runtime_->queues.requestFrameSizeBytes(), runtime_->queues.replyFrameSizeBytes(),
        runtime_->queues.freeQueueDepth(), runtime_->queues.postQueueDepth(),
        static_cast<unsigned long long>(runtime_->queues.configBufferSize()),
        static_cast<unsigned long long>(runtime_->queues.senseBufferSize()),
        static_cast<unsigned long long>(runtime_->queues.chainBufferSize()));

    const bool enabled = runtime_->config.enableSASDiscovery();
    H200_DEBUG_LOG("SAS event registration and PORT_ENABLE: %s\n", enabled ? "ok" : "failed");
    const bool discoveryComplete = enabled && runtime_->config.waitForDiscovery(60000);
    H200_DEBUG_LOG("initial SAS discovery completion: %s\n",
        discoveryComplete ? "complete" : "failed/timeout");
    if (!discoveryComplete) {
        IOLog("H200Probe: SAS port enable/discovery did not complete\n");
        return fail();
    }

    SASDeviceDiscovery<decltype(runtime_->config)> discovery(runtime_->config);
    runtime_->beginDiscovery();
    auto collect = [list = &runtime_->discoveredDevices](
        const SASDeviceRecord &record) { return collectSASDevice(record, list); };
    // The configuration transport is polled here, before task dispatch starts.
    // Target publication and interrupt-driven SCSI dispatch are separate stages.
    const bool enumerated = discovery.enumerate(collect);
    H200_DEBUG_LOG("SAS page enumeration: %s, pages=%u records=%u\n",
        enumerated ? "complete" : "failed", discovery.pagesVisited(),
        runtime_->discoveredDevices.count);
    if (!enumerated || !runtime_->publishDiscovery()) return fail();
    IOLog("H200Probe: SAS2008 IOC initialized; %u SCSI end devices discovered\n",
          runtime_->deviceCount - kSASFirstTargetIdentifier);
    topologyRefreshCall_ = thread_call_allocate_with_priority(
        &H200SASController::topologyRefreshThreadCall, this,
        THREAD_CALL_PRIORITY_USER);
    if (!topologyRefreshCall_) {
        IOLog("H200Probe: could not allocate topology refresh worker\n");
        return fail();
    }
    return true;
}

UInt32 H200SASController::ReportMaximumTaskCount() {
    return runtime_ ? runtime_->slots.capacity() : 1;
}

void H200SASController::ReportHBAConstraints(OSDictionary *constraints) {
    if (!constraints) return;
    IOSCSIParallelInterfaceController::ReportHBAConstraints(constraints);
    const auto setConstraint = [constraints](const char *key, UInt64 value) {
        OSNumber *number = OSNumber::withNumber(value, 64);
        if (!number) return false;
        const bool stored = constraints->setObject(key, number);
        number->release();
        return stored;
    };
    const UInt64 maxSegments = runtime_
        ? MPTMaxSegmentsForChainDepth(runtime_->facts.MaxChainDepth) : 1;
    const UInt64 maxSegmentBytes = MPI2_SGE_LENGTH_MASK;
    bool valid = true;
    valid = setConstraint(kIOMaximumSegmentCountReadKey, maxSegments) && valid;
    valid = setConstraint(kIOMaximumSegmentCountWriteKey, maxSegments) && valid;
    valid = setConstraint(kIOMaximumSegmentByteCountReadKey, maxSegmentBytes) && valid;
    valid = setConstraint(kIOMaximumSegmentByteCountWriteKey, maxSegmentBytes) && valid;
    valid = setConstraint(kIOMaximumSegmentAddressableBitCountKey, 64) && valid;
    valid = setConstraint(kIOMinimumSegmentAlignmentByteCountKey, 4) && valid;
    valid = setConstraint(kIOMinimumHBADataAlignmentMaskKey, 0xFFFFFFFFFFFFFFFCULL) && valid;
    H200_DEBUG_LOG("HBA DMA constraints segments=%llu segmentBytes=%llu addressBits=64 alignment=4 published=%u\n",
        static_cast<unsigned long long>(maxSegments),
        static_cast<unsigned long long>(maxSegmentBytes), valid);
    if (!valid) IOLog("H200Probe: could not publish complete DMA constraints\n");
}

void H200SASController::TerminateController() {
    H200_DEBUG_LOG("TerminateController begin running=%u runtime=%p\n",
        running_, runtime_);
    if (topologyRefreshCall_) {
        thread_call_cancel_wait(topologyRefreshCall_);
        thread_call_free(topologyRefreshCall_);
        topologyRefreshCall_ = nullptr;
    }
    if (runtime_) {
        runtime_->releaseSafely();
        runtime_->~H200Runtime();
        IOFree(runtime_, sizeof(H200Runtime));
        runtime_ = nullptr;
    }
    if (bar_) {
        bar_->release();
        bar_ = nullptr;
    }
    if (pci_ && busMasterEnabledByDriver_) {
        pci_->setBusLeadEnable(false);
        busMasterEnabledByDriver_ = false;
    }
    pci_ = nullptr; // superclass owns and closes the PCI provider
}

bool H200SASController::InitializeTargetForID(SCSITargetIdentifier targetID) {
    if (!runtime_ || targetID >= runtime_->deviceCount) return false;
    return runtime_->devices[targetID].eligibleSCSITarget();
}

bool H200SASController::StartController() {
    if (!runtime_) return false;
    if (runtime_->taskManagementLease.quarantined()) {
        IOLog("H200Probe: refusing start with an unconfirmed task-management request\n");
        return false;
    }
    H200_DEBUG_LOG("StartController begin initialized=%u targets=%u\n",
        runtime_->initializer.initialized(),
        runtime_->deviceCount - kSASFirstTargetIdentifier);
    topologyRefreshStopRequested_ = false;
    if (!runtime_->initializer.initialized()) {
        if (!runtime_->refreshFacts() || !runtime_->initializeSlots() ||
            runtime_->initializer.initialize(runtime_->facts) != IOCInitResult::success) {
            return false;
        }
        const bool discoveryEnabled = runtime_->config.enableSASDiscovery();
        const bool discoveryComplete = discoveryEnabled && runtime_->config.waitForDiscovery(60000);
        H200_DEBUG_LOG("StartController restart discovery enabled=%u complete=%u\n",
            discoveryEnabled, discoveryComplete);
        if (!discoveryComplete) return false;
        runtime_->beginDiscovery();
        SASDeviceDiscovery<decltype(runtime_->config)> discovery(runtime_->config);
        auto collect = [list = &runtime_->discoveredDevices](
            const SASDeviceRecord &record) { return collectSASDevice(record, list); };
        const bool enumerated = discovery.enumerate(collect);
        H200_DEBUG_LOG("StartController page scan complete=%u pages=%u records=%u\n",
            enumerated, discovery.pagesVisited(), runtime_->discoveredDevices.count);
        if (!enumerated || !runtime_->publishDiscovery()) {
            runtime_->releaseSafely();
            return false;
        }
    }
    // MPI2 host interrupt mask bits are set to mask. Clear stale status before
    // enabling reply descriptor interrupts (FreeBSD mps/mpr sequence).
    runtime_->registers.write(MPI2_HOST_INTERRUPT_MASK_OFFSET, UINT32_MAX);
    runtime_->registers.write(MPI2_HOST_INTERRUPT_STATUS_OFFSET, 0);
    running_ = true;
    runtime_->registers.write(MPI2_HOST_INTERRUPT_MASK_OFFSET,
        UINT32_MAX & ~static_cast<uint32_t>(MPI2_HIM_REPLY_INT_MASK));
    EnableInterrupt();
    H200_DEBUG_LOG("interrupts enabled mask=0x%08x status=0x%08x\n",
        runtime_->registers.read(MPI2_HOST_INTERRUPT_MASK_OFFSET),
        runtime_->registers.read(MPI2_HOST_INTERRUPT_STATUS_OFFSET));
    for (unsigned target = kSASFirstTargetIdentifier;
         target < runtime_->deviceCount; ++target) {
        if (runtime_->devices[target].eligibleSCSITarget() &&
            !GetTargetForID(target) && !createSASTarget(target)) {
            IOLog("H200Probe: failed to create initial target %u\n", target);
            for (unsigned rollback = kSASFirstTargetIdentifier;
                 rollback <= target; ++rollback) {
                if (GetTargetForID(rollback)) DestroyTargetForID(rollback);
            }
            StopController();
            return false;
        }
    }
    H200_DEBUG_LOG("StartController complete\n");
    return true;
}

void H200SASController::HandleTimeout(SCSIParallelTaskIdentifier timedOutTask) {
    if (!timedOutTask) return;
    auto *context = static_cast<H200TaskContext *>(GetHBADataPointer(timedOutTask));
    H200_DEBUG_LOG("SCSI timeout task=%p target=%llu smid=%u active=%u\n",
        timedOutTask, static_cast<unsigned long long>(GetTargetIdentifier(timedOutTask)),
        context ? context->smid : 0, context ? context->active : 0);
    if (runtime_ && running_ && context && context->active && context->smid) {
        // FreeBSD mps first attempts ABORT_TASK and escalates to a wider reset
        // only if the matching SCSI completion does not drain the request.
        context->timedOut = true;
        const uint16_t timedOutSMID = context->smid;
        performTaskManagement(
            MPI2_SCSITASKMGMT_TASKTYPE_ABORT_TASK,
            GetTargetIdentifier(timedOutTask), GetLogicalUnitNumber(timedOutTask),
            GetTaggedTaskIdentifier(timedOutTask), false);
        if (!runtime_->taskManagementLease.quarantined() &&
            !runtime_->slots.taskForSMID(timedOutSMID)) return;
    }
    recoverController(timedOutTask);
}

void H200SASController::recoverController(SCSIParallelTaskIdentifier timedOutTask) {
    if (!runtime_ || !runtime_->initializer.initialized()) return;
    H200_DEBUG_LOG("recovery begin timedOut=%u activeSMIDs=%u configPoisoned=%u doorbell=0x%08x\n",
        timedOutTask != nullptr, runtime_->slots.activeCount(), runtime_->config.poisoned(),
        runtime_->registers.read(MPI2_DOORBELL_OFFSET));
    if (runtime_->taskManagementBusy) {
        runtime_->taskManagementLease.abandonPending();
        runtime_->taskManagementSucceeded = false;
        runtime_->taskManagementReplyReady = true;
        if (IOCommandGate *gate = GetCommandGate()) {
            gate->commandWakeup(&runtime_->taskManagementEvent, true);
        }
    }
    SASDeviceRecord previousDevices[128];
    memcpy(previousDevices, runtime_->devices, sizeof(previousDevices));
    running_ = false;
    DisableInterrupt();
    runtime_->registers.write(MPI2_HOST_INTERRUPT_MASK_OFFSET, UINT32_MAX);

    // FreeBSD mps uses IOC Message Unit Reset for an operational IOC. Keep
    // every request and data mapping alive unless READY confirms reset.
    if (!runtime_->resetToReady() ||
        !runtime_->initializer.releaseAfterConfirmedReset()) {
        IOLog("H200Probe: IOC timeout reset was not confirmed; retaining live DMA and tasks\n");
        return;
    }
    runtime_->config.resetAfterConfirmedIOCReset();
    runtime_->resetEventStateAfterConfirmedIOCReset();
    for (uint16_t smid = runtime_->slots.firstSMID();
         smid <= runtime_->slots.lastSMID(); ++smid) {
        void *taskPointer = nullptr;
        if (!runtime_->slots.complete(smid, taskPointer) || !taskPointer) continue;
        if (taskPointer == &runtime_->config) continue;
        auto task = static_cast<SCSIParallelTaskIdentifier>(taskPointer);
        auto *context = static_cast<H200TaskContext *>(GetHBADataPointer(task));
        if (context && context->active) {
            context->finish(0);
            context->~H200TaskContext();
        }
        const auto status = task == timedOutTask
            ? kSCSITaskStatus_TaskTimeoutOccurred
            : kSCSITaskStatus_DeliveryFailure;
        CompleteParallelTask(task, status,
            kSCSIServiceResponse_SERVICE_DELIVERY_OR_TARGET_FAILURE);
        if (IOCommandGate *gate = GetCommandGate()) {
            gate->commandWakeup(&runtime_->taskManagementEvent, true);
        }
    }

    if (!runtime_->refreshFacts()) {
        IOLog("H200Probe: IOC Facts failed after confirmed timeout reset\n");
        return;
    }

    // The old ring memory is now safe to release. Rebuild the IOC and topology
    // before notifying clients and reopening request dispatch.
    if (!runtime_->initializeSlots() ||
        runtime_->initializer.initialize(runtime_->facts) != IOCInitResult::success) {
        IOLog("H200Probe: IOC did not recover after confirmed timeout reset\n");
        return;
    }
    const bool recoveryDiscoveryEnabled = runtime_->config.enableSASDiscovery();
    const bool recoveryDiscoveryComplete = recoveryDiscoveryEnabled &&
        runtime_->config.waitForDiscovery(60000);
    H200_DEBUG_LOG("recovery discovery enabled=%u complete=%u\n",
        recoveryDiscoveryEnabled, recoveryDiscoveryComplete);
    if (!recoveryDiscoveryComplete) {
        IOLog("H200Probe: SAS discovery did not recover after timeout reset\n");
        runtime_->releaseSafely();
        return;
    }
    SASDeviceDiscovery<decltype(runtime_->config)> discovery(runtime_->config);
    runtime_->beginDiscovery();
    auto collect = [list = &runtime_->discoveredDevices](
        const SASDeviceRecord &record) { return collectSASDevice(record, list); };
    const bool recoveryEnumerated = discovery.enumerate(collect);
    H200_DEBUG_LOG("recovery page scan complete=%u pages=%u records=%u\n",
        recoveryEnumerated, discovery.pagesVisited(), runtime_->discoveredDevices.count);
    if (!recoveryEnumerated || !runtime_->publishDiscovery()) {
        runtime_->releaseSafely();
        IOLog("H200Probe: SAS topology rediscovery failed after reset\n");
        return;
    }
    if (!reconcileTargets(previousDevices)) {
        IOLog("H200Probe: one or more SAS targets could not be restored after reset\n");
    }
    NotifyClientsOfBusReset();
    running_ = true;
    runtime_->registers.write(MPI2_HOST_INTERRUPT_STATUS_OFFSET, 0);
    runtime_->registers.write(MPI2_HOST_INTERRUPT_MASK_OFFSET,
        UINT32_MAX & ~static_cast<uint32_t>(MPI2_HIM_REPLY_INT_MASK));
    EnableInterrupt();
    H200_DEBUG_LOG("recovery complete: targets=%u doorbell=0x%08x\n",
        runtime_->deviceCount - kSASFirstTargetIdentifier,
        runtime_->registers.read(MPI2_DOORBELL_OFFSET));
}

void H200SASController::StopController() {
    H200_DEBUG_LOG("StopController begin running=%u activeSMIDs=%u\n",
        running_, runtime_ ? runtime_->slots.activeCount() : 0);
    running_ = false;
    topologyRefreshStopRequested_ = true;
    if (runtime_ && runtime_->taskManagementBusy) {
        runtime_->taskManagementLease.abandonPending();
        runtime_->taskManagementSucceeded = false;
        runtime_->taskManagementReplyReady = true;
        if (IOCommandGate *gate = GetCommandGate()) {
            gate->commandWakeup(&runtime_->taskManagementEvent, true);
        }
    }
    DisableInterrupt();
    if (runtime_ && runtime_->registers.base) {
        runtime_->registers.write(MPI2_HOST_INTERRUPT_MASK_OFFSET, UINT32_MAX);
        runtime_->registers.write(MPI2_HOST_INTERRUPT_STATUS_OFFSET, 0);
    }
}

bool H200SASController::FilterInterruptRequest() {
    if (!running_ || !runtime_ || !runtime_->registers.base) return false;
    const uint32_t status = runtime_->registers.read(MPI2_HOST_INTERRUPT_STATUS_OFFSET);
    if (status == UINT32_MAX || !(status & MPI2_HIS_REPLY_DESCRIPTOR_INTERRUPT)) {
        return false;
    }
    H200_DEBUG_LOG("IRQ filter status=0x%08x mask=0x%08x\n", status,
        runtime_->registers.read(MPI2_HOST_INTERRUPT_MASK_OFFSET));
    // Mask at the IOC and ask the SCSI family to schedule its secondary path.
    // Returning false keeps a shared PCI interrupt available to other devices.
    uint32_t mask = runtime_->registers.read(MPI2_HOST_INTERRUPT_MASK_OFFSET);
    runtime_->registers.write(MPI2_HOST_INTERRUPT_MASK_OFFSET,
                              mask | MPI2_HIM_REPLY_INT_MASK);
    SignalInterrupt();
    return false;
}

SCSIServiceResponse H200SASController::ProcessParallelTask(
    SCSIParallelTaskIdentifier task) {
    if (!runtime_ || !task || (GetWorkLoop() && GetWorkLoop()->inGate())) {
        return kSCSIServiceResponse_SERVICE_DELIVERY_OR_TARGET_FAILURE;
    }

    void *taskStorage = GetHBADataPointer(task);
    if (!taskStorage) return kSCSIServiceResponse_SERVICE_DELIVERY_OR_TARGET_FAILURE;
    auto *context = new (taskStorage) H200TaskContext;

    SCSICommandDescriptorBlock cdb{};
    const UInt8 cdbLength = GetCommandDescriptorBlockSize(task);
    SCSILogicalUnitBytes lun{};
    if (!cdbLength || cdbLength > sizeof(cdb) ||
        !GetCommandDescriptorBlock(task, &cdb)) {
        context->~H200TaskContext();
        return kSCSIServiceResponse_SERVICE_DELIVERY_OR_TARGET_FAILURE;
    }
    const SCSITargetIdentifier target = GetTargetIdentifier(task);
    // The opt-in first-test bundle is fail-closed: reject unknown and
    // modifying CDBs before DMA preparation or request submission. A later
    // file-I/O pass may opt one discovered target into writes at a time.
    if (readOnlyMode_ &&
        !MPTReadOnlyPolicyAllowsTargetCDB(
            reinterpret_cast<const uint8_t *>(&cdb), cdbLength,
            static_cast<UInt8>(target), writableTestTargetID_)) {
        H200_DEBUG_LOG("read-only policy rejected target=%llu opcode=0x%02x cdbLength=%u\n",
            static_cast<unsigned long long>(target), static_cast<uint8_t>(cdb[0]), cdbLength);
        context->~H200TaskContext();
        return kSCSIServiceResponse_SERVICE_DELIVERY_OR_TARGET_FAILURE;
    }
    GetLogicalUnitBytes(task, &lun);
    memcpy(context->lunBytes, &lun, sizeof(context->lunBytes));
    const UInt8 direction = GetDataTransferDirection(task);
    const UInt64 transferLength = GetRequestedDataTransferCount(task);
    H200_DEBUG_LOG("SCSI submit target=%llu opcode=0x%02x cdbLength=%u direction=%u bytes=%llu\n",
        static_cast<unsigned long long>(target), static_cast<uint8_t>(cdb[0]), cdbLength, direction,
        static_cast<unsigned long long>(transferLength));
    UInt32 segmentCount = 0;
    if (direction != kSCSIDataTransfer_NoDataTransfer) {
        IODMACommand *dma = GetDMACommand(task);
        if (!dma || !transferLength ||
            context->dma.prepare(dma, GetDataBufferOffset(task), transferLength,
                direction, context->segments,
                MPTMaxSegmentsForChainDepth(runtime_->facts.MaxChainDepth),
                segmentCount) != kIOReturnSuccess) {
            context->~H200TaskContext();
            return kSCSIServiceResponse_SERVICE_DELIVERY_OR_TARGET_FAILURE;
        }
    } else if (transferLength != 0) {
        context->~H200TaskContext();
        return kSCSIServiceResponse_SERVICE_DELIVERY_OR_TARGET_FAILURE;
    }

    H200ParallelSubmitContext submit{task, target, cdb, cdbLength, {},
        static_cast<UInt8>(GetTaskAttribute(task)), direction, transferLength,
        segmentCount, context};
    memcpy(submit.lun, &lun, sizeof(submit.lun));

    IOCommandGate *gate = GetCommandGate();
    const IOReturn gateResult = gate ? gate->runAction(
        OSMemberFunctionCast(IOCommandGate::Action, this,
            &H200SASController::submitParallelTaskAction), &submit) : kIOReturnNotReady;
    if (gateResult == kIOReturnSuccess &&
        submit.response == kSCSIServiceResponse_Request_In_Process) {
        return submit.response;
    }
    context->dma.complete();
    context->~H200TaskContext();
    return submit.response;
}

IOReturn H200SASController::submitParallelTaskAction(
    void *opaque, void *, void *, void *) {
    auto *submit = static_cast<H200ParallelSubmitContext *>(opaque);
    if (!submit || !runtime_ || !running_ || runtime_->taskManagementBusy ||
        runtime_->taskManagementLease.quarantined() ||
        !runtime_->initializer.initialized() || submit->target >= runtime_->deviceCount ||
        !runtime_->devices[submit->target].eligibleSCSITarget() ||
        !submit->taskContext) return kIOReturnSuccess;

    uint16_t smid = 0;
    if (!runtime_->slots.acquire(submit->task, smid)) return kIOReturnSuccess;
    auto *context = submit->taskContext;
    context->smid = smid;
    context->requestedBytes = submit->transferLength;
    context->active = true;

    const uint16_t handle = runtime_->devices[submit->target].handle;
    context->deviceHandle = handle;
    MPI2_SCSI_IO_REQUEST request{};
    const auto built = MPTScsiRequestBuilder::build(
        request, handle, submit->cdb, submit->cdbLength, submit->lun,
        submit->taskAttribute, submit->direction, submit->transferLength,
        runtime_->queues.senseBufferAddress(smid),
        static_cast<uint8_t>(runtime_->queues.senseBufferSize()),
        context->segments, submit->segmentCount,
        runtime_->queues.chainBuffer(smid),
        runtime_->queues.chainBufferAddress(smid),
        runtime_->queues.chainBufferSize());
    if (built != ScsiRequestBuildResult::success ||
        runtime_->submission.postAcquired(smid, handle, request, 0) !=
            MPTSubmitResult::success) {
        runtime_->slots.cancel(smid);
        context->active = false;
        context->smid = 0;
        context->requestedBytes = 0;
        return kIOReturnSuccess;
    }
    submit->response = kSCSIServiceResponse_Request_In_Process;
    return kIOReturnSuccess;
}

namespace {
struct H200TaskManagementContext {
    uint8_t taskType;
    SCSITargetIdentifier target;
    SCSILogicalUnitNumber lun;
    SCSITaggedTaskIdentifier tag;
    bool recoverOnTimeout = true;
    SCSIServiceResponse result = kSCSIServiceResponse_FUNCTION_REJECTED;
};
}

SCSIServiceResponse H200SASController::performTaskManagement(
    uint8_t taskType, SCSITargetIdentifier target, SCSILogicalUnitNumber lun,
    SCSITaggedTaskIdentifier tag, bool recoverOnTimeout) {
    IOCommandGate *gate = GetCommandGate();
    if (!gate) return kSCSIServiceResponse_FUNCTION_REJECTED;
    H200TaskManagementContext context{taskType, target, lun, tag, recoverOnTimeout};
    const IOReturn result = gate->runAction(
        OSMemberFunctionCast(IOCommandGate::Action, this,
            &H200SASController::performTaskManagementAction), &context);
    return result == kIOReturnSuccess ? context.result
        : kSCSIServiceResponse_FUNCTION_REJECTED;
}

bool H200SASController::taskManagementTaskDrained(
    uint8_t taskType, SCSITargetIdentifier target, const uint8_t lunBytes[8],
    uint16_t taskSMID) {
    if (!runtime_) return true;
    for (uint16_t smid = runtime_->slots.firstSMID();
         smid <= runtime_->slots.lastSMID(); ++smid) {
        auto task = static_cast<SCSIParallelTaskIdentifier>(
            runtime_->slots.taskForSMID(smid));
        if (!task) continue;
        if (GetTargetIdentifier(task) != target) continue;
        if (taskType == MPI2_SCSITASKMGMT_TASKTYPE_ABORT_TASK) {
            if (smid == taskSMID) return false;
            continue;
        }
        if (taskType == MPI2_SCSITASKMGMT_TASKTYPE_TARGET_RESET) return false;
        auto *taskData = static_cast<H200TaskContext *>(GetHBADataPointer(task));
        if (taskData && memcmp(taskData->lunBytes, lunBytes, 8) == 0) return false;
    }
    return true;
}

IOReturn H200SASController::performTaskManagementAction(
    void *opaque, void *, void *, void *) {
    auto *requestContext = static_cast<H200TaskManagementContext *>(opaque);
    if (!requestContext || !runtime_ || !running_ ||
        !runtime_->initializer.initialized() || runtime_->taskManagementBusy ||
        !runtime_->taskManagementLease.available() ||
        requestContext->target < kSASFirstTargetIdentifier ||
        requestContext->target >= runtime_->deviceCount ||
        !runtime_->devices[requestContext->target].eligibleSCSITarget()) {
        return kIOReturnSuccess;
    }

    uint16_t targetSMID = 0;
    uint8_t lunBytes[8]{};
    SCSIParallelTaskIdentifier targetTask = nullptr;
    if (requestContext->taskType == MPI2_SCSITASKMGMT_TASKTYPE_ABORT_TASK) {
        targetTask = FindTaskForAddress(requestContext->target,
                                        requestContext->lun,
                                        requestContext->tag);
        if (!targetTask) return kIOReturnSuccess;
        auto *taskData = static_cast<H200TaskContext *>(GetHBADataPointer(targetTask));
        if (!taskData || !taskData->active || !taskData->smid) return kIOReturnSuccess;
        targetSMID = taskData->smid;
        memcpy(lunBytes, taskData->lunBytes, sizeof(lunBytes));
    } else if (!MPTTaskManagement::encodeLUN(requestContext->lun, lunBytes)) {
        return kIOReturnSuccess;
    }

    MPI2_SCSI_TASK_MANAGE_REQUEST request{};
    const uint16_t handle = runtime_->devices[requestContext->target].handle;
    if (!MPTTaskManagement::build(request, handle, requestContext->taskType,
                                  requestContext->lun, targetSMID)) {
        return kIOReturnSuccess;
    }
    auto *frame = runtime_->queues.requestFrame(runtime_->taskManagementSMID);
    if (!frame) return kIOReturnSuccess;
    memset(frame, 0, runtime_->queues.requestFrameSizeBytes());
    memcpy(frame, &request, sizeof(request));
    runtime_->taskManagementBusy = true;
    runtime_->taskManagementReplyReady = false;
    runtime_->taskManagementSucceeded = false;
    MPI2_REQUEST_DESCRIPTOR_UNION descriptor{};
    if (!MPTTaskManagement::buildHighPriorityDescriptor(
            runtime_->taskManagementSMID, descriptor)) {
        runtime_->taskManagementBusy = false;
        return kIOReturnSuccess;
    }
    if (!runtime_->taskManagementLease.begin()) {
        runtime_->taskManagementBusy = false;
        return kIOReturnSuccess;
    }
    runtime_->taskManagementHandle = handle;
    runtime_->taskManagementType = requestContext->taskType;
    H200_DEBUG_LOG("task-management submit type=0x%02x target=%llu handle=0x%04x smid=%u targetSMID=%u lun=%llu\n",
        requestContext->taskType, static_cast<unsigned long long>(requestContext->target), handle,
        runtime_->taskManagementSMID, targetSMID,
        static_cast<unsigned long long>(requestContext->lun));
    __sync_synchronize();
    runtime_->poster.post(descriptor);

    AbsoluteTime deadline;
    clock_interval_to_deadline(10, kSecondScale, &deadline);
    IOCommandGate *gate = GetCommandGate();
    while (!runtime_->taskManagementReplyReady) {
        if (gate->commandSleep(&runtime_->taskManagementEvent, deadline,
                               THREAD_UNINT) == THREAD_TIMED_OUT) {
            H200_DEBUG_LOG("task-management reply timeout type=0x%02x target=%llu\n",
                requestContext->taskType,
                static_cast<unsigned long long>(requestContext->target));
            runtime_->taskManagementBusy = false;
            runtime_->taskManagementLease.abandonPending();
            if (requestContext->recoverOnTimeout) recoverController(nullptr);
            return kIOReturnSuccess;
        }
    }
    if (!runtime_->taskManagementSucceeded) {
        H200_DEBUG_LOG("task-management IOC rejected type=0x%02x target=%llu\n",
            requestContext->taskType,
            static_cast<unsigned long long>(requestContext->target));
        runtime_->taskManagementBusy = false;
        return kIOReturnSuccess;
    }

    const bool clearACA = requestContext->taskType ==
        MPI2_SCSITASKMGMT_TASKTYPE_CLR_ACA;
    while (!clearACA && !taskManagementTaskDrained(requestContext->taskType,
            requestContext->target, lunBytes, targetSMID)) {
        if (gate->commandSleep(&runtime_->taskManagementEvent, deadline,
                               THREAD_UNINT) == THREAD_TIMED_OUT) {
            runtime_->taskManagementBusy = false;
            if (requestContext->recoverOnTimeout) recoverController(nullptr);
            return kIOReturnSuccess;
        }
    }
    runtime_->taskManagementBusy = false;
    requestContext->result = kSCSIServiceResponse_TASK_COMPLETE;
    H200_DEBUG_LOG("task-management complete type=0x%02x target=%llu\n",
        requestContext->taskType,
        static_cast<unsigned long long>(requestContext->target));
    return kIOReturnSuccess;
}

SCSIServiceResponse H200SASController::AbortTaskRequest(
    SCSITargetIdentifier target, SCSILogicalUnitNumber lun,
    SCSITaggedTaskIdentifier tag) {
    return performTaskManagement(MPI2_SCSITASKMGMT_TASKTYPE_ABORT_TASK,
                                 target, lun, tag);
}

SCSIServiceResponse H200SASController::AbortTaskSetRequest(
    SCSITargetIdentifier target, SCSILogicalUnitNumber lun) {
    return performTaskManagement(MPI2_SCSITASKMGMT_TASKTYPE_ABRT_TASK_SET,
        target, lun, kSCSIUntaggedTaskIdentifier);
}

SCSIServiceResponse H200SASController::ClearACARequest(
    SCSITargetIdentifier target, SCSILogicalUnitNumber lun) {
    return performTaskManagement(MPI2_SCSITASKMGMT_TASKTYPE_CLR_ACA,
        target, lun, kSCSIUntaggedTaskIdentifier);
}

SCSIServiceResponse H200SASController::ClearTaskSetRequest(
    SCSITargetIdentifier target, SCSILogicalUnitNumber lun) {
    return performTaskManagement(MPI2_SCSITASKMGMT_TASKTYPE_CLEAR_TASK_SET,
        target, lun, kSCSIUntaggedTaskIdentifier);
}

SCSIServiceResponse H200SASController::LogicalUnitResetRequest(
    SCSITargetIdentifier target, SCSILogicalUnitNumber lun) {
    return performTaskManagement(MPI2_SCSITASKMGMT_TASKTYPE_LOGICAL_UNIT_RESET,
        target, lun, kSCSIUntaggedTaskIdentifier);
}

SCSIServiceResponse H200SASController::TargetResetRequest(
    SCSITargetIdentifier target) {
    return performTaskManagement(MPI2_SCSITASKMGMT_TASKTYPE_TARGET_RESET,
        target, 0, kSCSIUntaggedTaskIdentifier);
}

void H200SASController::HandleInterruptRequest() {
    if (!runtime_ || !runtime_->initializer.initialized()) return;
    for (unsigned budget = 0; budget < runtime_->queues.postQueueDepth(); ++budget) {
        MPTReply reply = runtime_->replies.pop();
        if (reply.kind == MPTReplyKind::empty) break;
        runtime_->registers.write(MPI2_REPLY_POST_HOST_INDEX_OFFSET,
                                  runtime_->replies.index());

        // An unknown descriptor or an out-of-pool frame cannot be trusted to
        // identify a live task. Reset before any SMID can be reused.
        if (reply.kind == MPTReplyKind::unsupported ||
            (reply.kind == MPTReplyKind::addressReply && !reply.frame)) {
            IOLog("H200Probe: invalid reply descriptor kind=%u smid=%u; recovering IOC\n",
                static_cast<unsigned>(reply.kind), reply.smid);
            recoverController(nullptr);
            return;
        }

        if (reply.kind == MPTReplyKind::addressReply && reply.smid == 0) {
            bool ackQueueFailed = false;
            bool invalidEvent = false;
            if (reply.frame) {
                auto *event = static_cast<MPI2_EVENT_NOTIFICATION_REPLY *>(reply.frame);
                invalidEvent = !MPTEventNotificationIsValid(
                    event, runtime_->queues.replyFrameSizeBytes());
                if (!invalidEvent) runtime_->recordEvent(event);
                if (!invalidEvent &&
                    !runtime_->queueEventAck(event)) {
                    IOLog("H200Probe: SAS event acknowledgement queue failed\n");
                    ackQueueFailed = true;
                }
            }
            if (runtime_->replies.recycle(reply)) {
                runtime_->registers.write(MPI2_REPLY_FREE_HOST_INDEX_OFFSET,
                                          runtime_->queues.freeQueueIndex());
            }
            if (ackQueueFailed || invalidEvent) {
                if (invalidEvent) IOLog("H200Probe: malformed MPI2 event reply; resetting IOC\n");
                recoverController(nullptr);
                return;
            }
            // Reconciliation waits until active I/O and queued event ACKs drain.
            continue;
        }

        if (reply.kind == MPTReplyKind::addressReply &&
            reply.smid == runtime_->eventAckSMID) {
            MPI2_EVENT_ACK_REPLY ack{};
            const bool decoded = reply.frame &&
                runtime_->queues.replyFrameSizeBytes() >= sizeof(ack);
            if (decoded) memcpy(&ack, reply.frame, sizeof(ack));
            const bool completed = decoded && runtime_->completeEventAck(&ack);
            if (runtime_->replies.recycle(reply)) {
                runtime_->registers.write(MPI2_REPLY_FREE_HOST_INDEX_OFFSET,
                                          runtime_->queues.freeQueueIndex());
            }
            if (!completed) {
                IOLog("H200Probe: MPI2 event acknowledgement failed; resetting IOC\n");
                recoverController(nullptr);
                return;
            }
            continue;
        }

        if (reply.kind == MPTReplyKind::addressReply &&
            reply.smid == runtime_->taskManagementSMID) {
            if (!runtime_->taskManagementBusy ||
                !runtime_->taskManagementLease.acceptReply()) {
                if (runtime_->replies.recycle(reply)) {
                    runtime_->registers.write(MPI2_REPLY_FREE_HOST_INDEX_OFFSET,
                                              runtime_->queues.freeQueueIndex());
                }
                IOLog("H200Probe: unexpected task-management reply; resetting IOC\n");
                recoverController(nullptr);
                return;
            }
            MPI2_SCSI_TASK_MANAGE_REPLY taskManagementReply{};
            const auto decoded = reply.frame
                ? MPTTaskManagement::decodeReplyFor(reply.frame,
                    runtime_->queues.replyFrameSizeBytes(), runtime_->taskManagementHandle,
                    runtime_->taskManagementType, taskManagementReply)
                : MPTTaskManagementResult::malformedReply;
            runtime_->taskManagementSucceeded =
                decoded == MPTTaskManagementResult::success;
            runtime_->taskManagementReplyReady = true;
            H200_DEBUG_LOG("task-management reply decoded=%u response=0x%02x IOCStatus=0x%04x\n",
                static_cast<unsigned>(decoded), taskManagementReply.ResponseCode,
                OSSwapLittleToHostInt16(taskManagementReply.IOCStatus));
            if (runtime_->replies.recycle(reply)) {
                runtime_->registers.write(MPI2_REPLY_FREE_HOST_INDEX_OFFSET,
                                          runtime_->queues.freeQueueIndex());
            }
            if (decoded == MPTTaskManagementResult::malformedReply) {
                IOLog("H200Probe: mismatched task-management reply; resetting IOC\n");
                recoverController(nullptr);
                return;
            }
            if (IOCommandGate *gate = GetCommandGate()) {
                gate->commandWakeup(&runtime_->taskManagementEvent, true);
            }
            continue;
        }

        // Keep the slot and DMA mapping owned until an address reply has
        // been checked against the exact submitted command.
        void *pendingSlot = runtime_->slots.taskForSMID(reply.smid);
        if (pendingSlot == &runtime_->config) {
            if (reply.kind == MPTReplyKind::addressReply && runtime_->replies.recycle(reply)) {
                runtime_->registers.write(MPI2_REPLY_FREE_HOST_INDEX_OFFSET,
                                          runtime_->queues.freeQueueIndex());
            }
            IOLog("H200Probe: CONFIG reply reached interrupt consumer; resetting IOC\n");
            recoverController(nullptr);
            return;
        }
        auto pendingTask = static_cast<SCSIParallelTaskIdentifier>(pendingSlot);
        auto *pendingContext = pendingTask
            ? static_cast<H200TaskContext *>(GetHBADataPointer(pendingTask)) : nullptr;
        if (pendingTask && (!pendingContext || !pendingContext->active ||
            (reply.kind == MPTReplyKind::addressReply &&
             !MPTScsiReplyMatchesRequest(reply.frame, runtime_->queues.replyFrameSizeBytes(),
                 pendingContext->deviceHandle, pendingContext->requestedBytes,
                 runtime_->queues.senseBufferSize())))) {
            if (reply.kind == MPTReplyKind::addressReply && runtime_->replies.recycle(reply)) {
                runtime_->registers.write(MPI2_REPLY_FREE_HOST_INDEX_OFFSET,
                                          runtime_->queues.freeQueueIndex());
            }
            IOLog("H200Probe: invalid SCSI completion smid=%u; resetting IOC\n", reply.smid);
            recoverController(nullptr);
            return;
        }
        void *taskPointer = nullptr;
        if (!runtime_->slots.complete(reply.smid, taskPointer) || !taskPointer) {
            if (reply.kind == MPTReplyKind::addressReply && runtime_->replies.recycle(reply)) {
                runtime_->registers.write(MPI2_REPLY_FREE_HOST_INDEX_OFFSET,
                                          runtime_->queues.freeQueueIndex());
            }
            IOLog("H200Probe: unexpected reply SMID=%u; recovering IOC\n", reply.smid);
            recoverController(nullptr);
            return;
        }
        auto task = static_cast<SCSIParallelTaskIdentifier>(taskPointer);
        auto *context = static_cast<H200TaskContext *>(GetHBADataPointer(task));
        SCSITaskStatus taskStatus = kSCSITaskStatus_DeliveryFailure;
        SCSIServiceResponse service = kSCSIServiceResponse_SERVICE_DELIVERY_OR_TARGET_FAILURE;
        uint64_t realized = 0;

        if (reply.kind == MPTReplyKind::scsiSuccess && context && context->active) {
            taskStatus = kSCSITaskStatus_GOOD;
            service = kSCSIServiceResponse_TASK_COMPLETE;
            realized = context->requestedBytes;
        } else if (reply.kind == MPTReplyKind::addressReply && reply.frame && context &&
                   context->active) {
            MPTScsiCompletion completion{};
            if (MPTDecodeScsiReply(reply.frame, runtime_->queues.replyFrameSizeBytes(),
                                   completion) &&
                MPTScsiIOCStatusAllowsCompletion(completion.iocStatus) &&
                completion.transferCount <= context->requestedBytes) {
                switch (completion.scsiStatus) {
                    case MPI2_SCSI_STATUS_GOOD:
                        taskStatus = kSCSITaskStatus_GOOD; break;
                    case MPI2_SCSI_STATUS_CHECK_CONDITION:
                        taskStatus = kSCSITaskStatus_CHECK_CONDITION; break;
                    case MPI2_SCSI_STATUS_CONDITION_MET:
                        taskStatus = kSCSITaskStatus_CONDITION_MET; break;
                    case MPI2_SCSI_STATUS_BUSY:
                        taskStatus = kSCSITaskStatus_BUSY; break;
                    case MPI2_SCSI_STATUS_INTERMEDIATE:
                        taskStatus = kSCSITaskStatus_INTERMEDIATE; break;
                    case MPI2_SCSI_STATUS_INTERMEDIATE_CONDMET:
                        taskStatus = kSCSITaskStatus_INTERMEDIATE_CONDITION_MET; break;
                    case MPI2_SCSI_STATUS_RESERVATION_CONFLICT:
                        taskStatus = kSCSITaskStatus_RESERVATION_CONFLICT; break;
                    case MPI2_SCSI_STATUS_TASK_SET_FULL:
                        taskStatus = kSCSITaskStatus_TASK_SET_FULL; break;
                    case MPI2_SCSI_STATUS_ACA_ACTIVE:
                        taskStatus = kSCSITaskStatus_ACA_ACTIVE; break;
                    case MPI2_SCSI_STATUS_TASK_ABORTED:
                        taskStatus = context->timedOut
                            ? kSCSITaskStatus_TaskTimeoutOccurred
                            : kSCSITaskStatus_DeliveryFailure;
                        break;
                    default:
                        taskStatus = kSCSITaskStatus_DeliveryFailure;
                        break;
                }
                if (MPTScsiStateAllowsCompletion(completion.scsiState) &&
                    taskStatus != kSCSITaskStatus_DeliveryFailure &&
                    taskStatus != kSCSITaskStatus_TaskTimeoutOccurred) {
                    service = kSCSIServiceResponse_TASK_COMPLETE;
                    realized = completion.transferCount;
                }
                if (MPTScsiStateAllowsCompletion(completion.scsiState) &&
                    (completion.scsiState & MPI2_SCSI_STATE_AUTOSENSE_VALID) &&
                    completion.senseCount &&
                    completion.senseCount <= runtime_->queues.senseBufferSize()) {
                    auto *sense = static_cast<SCSI_Sense_Data *>(
                        runtime_->queues.senseBuffer(reply.smid));
                    SetAutoSenseData(task, sense,
                        static_cast<UInt8>(completion.senseCount));
                }
            }
        }

        if (reply.kind == MPTReplyKind::addressReply && runtime_->replies.recycle(reply)) {
            runtime_->registers.write(MPI2_REPLY_FREE_HOST_INDEX_OFFSET,
                                      runtime_->queues.freeQueueIndex());
        }
        if (context && context->active) {
            if (service == kSCSIServiceResponse_TASK_COMPLETE) {
                SetRealizedDataTransferCount(task, realized);
            }
            H200_DEBUG_LOG("SCSI completion smid=%u target=%llu status=0x%02x service=0x%02x realized=%llu requested=%llu\n",
                reply.smid, static_cast<unsigned long long>(GetTargetIdentifier(task)),
                static_cast<unsigned>(taskStatus), static_cast<unsigned>(service),
                static_cast<unsigned long long>(realized),
                static_cast<unsigned long long>(context->requestedBytes));
            context->finish(realized);
            context->~H200TaskContext();
        }
        CompleteParallelTask(task, taskStatus, service);
        if (IOCommandGate *gate = GetCommandGate()) {
            gate->commandWakeup(&runtime_->taskManagementEvent, true);
        }
    }
    // MPI2 clears host interrupt status by writing zero. Keep the hardware
    // masked if StopController raced this secondary interrupt.
    runtime_->registers.write(MPI2_HOST_INTERRUPT_STATUS_OFFSET, 0);
    if (running_) {
        uint32_t mask = runtime_->registers.read(MPI2_HOST_INTERRUPT_MASK_OFFSET);
        runtime_->registers.write(MPI2_HOST_INTERRUPT_MASK_OFFSET,
            mask & ~static_cast<uint32_t>(MPI2_HIM_REPLY_INT_MASK));
    }
    if (running_ && runtime_->topologyChangePending &&
        !runtime_->sasDiscoveryInProgress && runtime_->eventAcksIdle() &&
        runtime_->slots.activeCount() == 0 && !topologyRefreshInProgress_) {
        runtime_->topologyChangePending = false;
        scheduleTopologyRefresh();
    }
}

bool H200Probe::start(IOService *provider) {
    gH200DebugEnabled = getProperty("H200Debug") == kOSBooleanTrue;
    H200_DEBUG_LOG("IOCFacts probe start provider=%s enabled=%u\n",
                   provider ? provider->getName() : "<none>",
                   getProperty("H200EnableIOCFacts") == kOSBooleanTrue);
    auto *pci = OSDynamicCast(IOPCIDevice, provider);
    if (!pci || getProperty("H200EnableIOCFacts") != kOSBooleanTrue) {
        return false;
    }

    constexpr UInt8 primaryIDOffset = 0x00;
    constexpr UInt8 subsystemIDOffset = 0x2c;
    H200_DEBUG_LOG("IOCFacts PCI config IDs vendor/device=0x%08x subsystem=0x%08x class=0x%08x\n",
        pci->configRead32(0), pci->configRead32(subsystemIDOffset), pci->configRead32(0x08));
    if (pci->configRead32(primaryIDOffset) != 0x00721000 ||
        pci->configRead32(subsystemIDOffset) != 0x1f1c1028) {
        return false;
    }

    if (!IOService::start(provider)) {
        return false;
    }

    if (!pci->open(this)) {
        IOLog("H200Probe: PCI provider is already open\n");
        IOService::stop(provider);
        return false;
    }

    constexpr UInt8 commandOffset = 0x04;
    constexpr uint16_t memorySpaceEnabled = 0x0002;
    const auto command = pci->configRead16(commandOffset);
    if (command == UINT16_MAX || !(command & memorySpaceEnabled)) {
        IOLog("H200Probe: PCI memory decoding unavailable (command %#x)\n", command);
        pci->close(this);
        IOService::stop(provider);
        return false;
    }

    auto *map = pci->mapDeviceMemoryWithRegister(registerBAR, kIOMapInhibitCache);
    if (!map || !MPTRegisterWindowFits(map->getLength()) ||
        !map->getVirtualAddress()) {
        IOLog("H200Probe: cannot map memory BAR1\n");
        if (map) {
            map->release();
        }
        pci->close(this);
        IOService::stop(provider);
        return false;
    }

    Registers registers{reinterpret_cast<volatile void *>(map->getVirtualAddress())};
    const auto state = registers.read(MPI2_DOORBELL_OFFSET);
    H200_DEBUG_LOG("IOCFacts BAR mapped length=%llu initial doorbell=0x%08x\n",
        static_cast<unsigned long long>(map->getLength()), state);
    MPI2_IOC_FACTS_REPLY facts{};
    const auto result = IOCFactsReader<Registers>(registers).read(facts);
    H200_DEBUG_LOG("IOCFacts handshake result=%u status=0x%04x\n",
        static_cast<unsigned>(result), OSSwapLittleToHostInt16(facts.IOCStatus));
    map->release();
    pci->close(this);

    if (result != FactsResult::success) {
        IOLog("H200Probe: IOC Facts failed, result %u, initial Doorbell %#x, IOCStatus %#x\n",
            static_cast<unsigned>(result), state, facts.IOCStatus);
        IOService::stop(provider);
        return false;
    }

    IOLog("H200Probe: firmware %u.%u.%u.%u, MPI %#x, product %#x, ports %u, credits %u, "
          "reply queue limit %u\n",
          facts.FWVersion.Struct.Major, facts.FWVersion.Struct.Minor,
          facts.FWVersion.Struct.Unit, facts.FWVersion.Struct.Dev,
          facts.MsgVersion, facts.ProductID, facts.NumberOfPorts, facts.RequestCredit,
          facts.MaxReplyDescriptorPostQueueDepth);
    setProperty("FirmwareVersionRaw", facts.FWVersion.Word, 32);
    setProperty("MPIVersion", facts.MsgVersion, 16);
    setProperty("RequestCredits", facts.RequestCredit, 16);
    registerService();
    return true;
}
