// SPDX-License-Identifier: BSD-2-Clause
#pragma once
#include <os/log.h>
#include <time.h>
#include "IOCFacts.hpp"
#include "IOCInit.hpp"
#include "IOCReset.hpp"
#include "MPTConfigTransport.hpp"
#include "MPTSubmission.hpp"
#include "SASDeviceTargetMap.hpp"

enum class MPTSessionResult : uint8_t {
    success, alreadyStarted, notReady, factsFailed, invalidCredits,
    initFailed, configQueueFailed, discoveryEnableFailed, discoveryWaitFailed, topologyFailed
};

inline const char *MPTSessionResultName(MPTSessionResult result) {
    switch (result) {
        case MPTSessionResult::success: return "success";
        case MPTSessionResult::alreadyStarted: return "alreadyStarted";
        case MPTSessionResult::notReady: return "notReady";
        case MPTSessionResult::factsFailed: return "factsFailed";
        case MPTSessionResult::invalidCredits: return "invalidCredits";
        case MPTSessionResult::initFailed: return "initFailed";
        case MPTSessionResult::configQueueFailed: return "configQueueFailed";
        case MPTSessionResult::discoveryEnableFailed: return "discoveryEnableFailed";
        case MPTSessionResult::discoveryWaitFailed: return "discoveryWaitFailed";
        case MPTSessionResult::topologyFailed: return "topologyFailed";
    }
    return "unknown";
}

// Serialized controller lifecycle shared by platform adapters. The caller owns
// the register and DMA adapters, stops new I/O before stopAfterQuiesce(), and
// completes or quarantines all outstanding data mappings separately.
template<class Registers, class Dma>
class MPTControllerSession {
public:
    using Queues = MPTQueues<Dma>;
    MPTControllerSession(Registers &registers, Dma &dma)
        : registers_(registers), dma_(dma), queues_(dma), replies_(queues_),
          poster_(registers), initializer_(registers, queues_),
          config_(registers, queues_, slots_, replies_, poster_, ackSMID_),
          submission_(queues_, slots_, poster_) {}
    MPTControllerSession(const MPTControllerSession &) = delete;
    MPTControllerSession &operator=(const MPTControllerSession &) = delete;
    ~MPTControllerSession() {
        // Destruction must never silently free memory still owned by the IOC.
        if (iocMayOwnDMA_) dma_.abandonForSafety();
    }

    // Resume preserves target IDs and the retired-ID set from the same
    // service instance. A new service starts with an empty map.
    MPTSessionResult start(bool resume = false, bool deferDiscovery = false) {
        if (iocMayOwnDMA_ || running_) return MPTSessionResult::alreadyStarted;
        const uint32_t doorbell = registers_.read(MPI2_DOORBELL_OFFSET);
        if (doorbell == UINT32_MAX || (doorbell & MPI2_DOORBELL_USED) ||
            (doorbell & MPI2_IOC_STATE_MASK) != MPI2_IOC_STATE_READY)
            return MPTSessionResult::notReady;
        if (!resume) {
            memset(targets_, 0, sizeof(targets_));
            memset(scratch_, 0, sizeof(scratch_));
            memset(usedTargetIDs_, 0, sizeof(usedTargetIDs_));
        }
        const uint64_t factsStartedAt = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        os_log(OS_LOG_DEFAULT, "H200 phase=IOCFacts start");
        const FactsResult factsResult = IOCFactsReader<Registers>(registers_).read(facts_);
        os_log(OS_LOG_DEFAULT, "H200 phase=IOCFacts done status=%u duration_ms=%llu",
            static_cast<unsigned>(factsResult),
            static_cast<unsigned long long>((clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - factsStartedAt) / 1000000ULL));
        if (factsResult != FactsResult::success)
            return MPTSessionResult::factsFailed;
        os_log(OS_LOG_DEFAULT,
            "H200 IOCFacts: fw=%08x requestCredit=%u highCredit=%u requestWords=%u replyWords=%u maxPostDepth=%u maxMSIx=%u capabilities=%08x ports=%u targets=%u expanders=%u",
            facts_.FWVersion.Word,
            OSSwapLittleToHostInt16(facts_.RequestCredit),
            OSSwapLittleToHostInt16(facts_.HighPriorityCredit),
            OSSwapLittleToHostInt16(facts_.IOCRequestFrameSize),
            facts_.ReplyFrameSize,
            OSSwapLittleToHostInt16(facts_.MaxReplyDescriptorPostQueueDepth),
            facts_.MaxMSIxVectors,
            OSSwapLittleToHostInt32(facts_.IOCCapabilities),
            facts_.NumberOfPorts,
            OSSwapLittleToHostInt16(facts_.MaxTargets),
            OSSwapLittleToHostInt16(facts_.MaxSasExpanders));
        MPTRequestSlotLayout layout{};
        if (!Queues::requestLayout(facts_, layout) ||
            !slots_.initialize(layout.normalTaskCount, layout.firstNormalSMID))
            return MPTSessionResult::invalidCredits;
        ackSMID_ = layout.eventAckSMID;
        taskManagementSMID_ = layout.taskManagementSMID;
        const uint64_t initStartedAt = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        os_log(OS_LOG_DEFAULT, "H200 phase=IOC_INIT start");
        const auto init = initializer_.initialize(facts_);
        os_log(OS_LOG_DEFAULT, "H200 phase=IOC_INIT %s status=%u duration_ms=%llu",
            init == IOCInitResult::success ? "operational" : "failed",
            static_cast<unsigned>(init),
            static_cast<unsigned long long>((clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - initStartedAt) / 1000000ULL));
        iocMayOwnDMA_ = initializer_.initialized() || initializer_.retainsDmaForRecovery();
        if (init != IOCInitResult::success) return MPTSessionResult::initFailed;
        os_log(OS_LOG_DEFAULT, "H200 phase=CONFIG_QUEUE_PROBE start");
        if (!config_.probeIOCConfigQueue())
            return MPTSessionResult::configQueueFailed;
        if (!config_.enableSASDiscovery())
            return MPTSessionResult::discoveryEnableFailed;
        if (!deferDiscovery) {
            if (!config_.waitForDiscovery(60000))
                return MPTSessionResult::discoveryWaitFailed;
            SASDeviceList discovered{};
            SASDeviceDiscovery discovery(config_);
            const bool enumerated = discovery.enumerate([&discovered](const SASDeviceRecord &record) {
                return discovered.append(record);
            });
            if (!enumerated || !SASDeviceTargetMap::rebuild(targets_, discovered, scratch_,
                                                             resume ? usedTargetIDs_ : nullptr))
                return MPTSessionResult::topologyFailed;
            memcpy(targets_, scratch_, sizeof(targets_));
            if (!resume) memset(usedTargetIDs_, 0, sizeof(usedTargetIDs_));
            for (unsigned id = 1; id < 128; ++id)
                if (targets_[id].eligibleSCSITarget()) usedTargetIDs_[id] = true;
        }
        // The DEXT opts into deferred discovery so its synchronous DriverKit
        // Start RPC never waits for the event/reply work it must service.
        running_ = true;
        return MPTSessionResult::success;
    }

    // Only call after submission is stopped and the platform has retained all
    // outstanding task mappings. A failed reset leaves queue DMA quarantined.
    bool stopAfterQuiesce(bool preserveTopology = false) {
        running_ = false;
        if (!iocMayOwnDMA_) return true;
        if (MPIMessageUnitResetToReady(registers_) != IOCResetResult::success ||
            !initializer_.releaseAfterConfirmedReset()) return false;
        iocMayOwnDMA_ = false;
        config_.resetAfterConfirmedIOCReset();
        replies_.resetAfterConfirmedIOCReset();
        if (!preserveTopology) {
            memset(targets_, 0, sizeof(targets_));
            memset(usedTargetIDs_, 0, sizeof(usedTargetIDs_));
        }
        return true;
    }

    // Caller has stopped submissions, drained all SCSI tasks and owns the
    // reply consumer exclusively. Preserve IDs for surviving SAS addresses.
    bool refreshTopologyAfterDrain() {
        if (!running_ || slots_.activeCount() || !config_.idleForPolledConfig() ||
            !config_.discoveryCompleteAndAcksDrained()) return false;
        SASDeviceList discovered{};
        SASDeviceDiscovery discovery(config_);
        if (!discovery.enumerate([&discovered](const SASDeviceRecord &record) {
                return discovered.append(record);
            }) || !SASDeviceTargetMap::rebuild(targets_, discovered, scratch_, usedTargetIDs_)) return false;
        memcpy(targets_, scratch_, sizeof(targets_));
        for (unsigned id = 1; id < 128; ++id)
            if (targets_[id].eligibleSCSITarget()) usedTargetIDs_[id] = true;
        return true;
    }

    bool discoveryCompleteAndAcksDrained() const {
        return config_.discoveryCompleteAndAcksDrained();
    }

    bool running() const { return running_; }
    const MPI2_IOC_FACTS_REPLY &facts() const { return facts_; }
    const SASDeviceRecord *targets() const { return targets_; }
    uint16_t taskManagementSMID() const { return taskManagementSMID_; }
    Registers &registers() { return registers_; }
    Queues &queues() { return queues_; }
    MPTCommandSlots &slots() { return slots_; }
    MPTReplyQueue<Queues> &replies() { return replies_; }
    MPTSubmission<Queues, Registers> &submission() { return submission_; }
    MPTConfigTransport<Registers, Queues> &config() { return config_; }
private:
    Registers &registers_;
    Dma &dma_;
    Queues queues_;
    MPTCommandSlots slots_;
    MPTReplyQueue<Queues> replies_;
    MPTRequestPoster<Registers> poster_;
    IOCInitializer<Registers, Queues> initializer_;
    uint16_t ackSMID_ = 0, taskManagementSMID_ = 0;
    MPTConfigTransport<Registers, Queues> config_;
    MPTSubmission<Queues, Registers> submission_;
    MPI2_IOC_FACTS_REPLY facts_{};
    SASDeviceRecord targets_[128]{}, scratch_[128]{};
    bool usedTargetIDs_[128]{};
    bool running_ = false, iocMayOwnDMA_ = false;
};
