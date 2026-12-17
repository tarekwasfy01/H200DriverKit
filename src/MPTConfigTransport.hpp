// SPDX-License-Identifier: BSD-2-Clause
#pragma once

#include <IOKit/IOLib.h>
#include <libkern/OSByteOrder.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <time.h>
#include <os/log.h>

#include "MPTCommandSlots.hpp"
#include "MPTQueues.hpp"
#include "MPTReplyQueue.hpp"
#include "MPTRequestPoster.hpp"
#include "MPTEventPolicy.hpp"
#include "MPTConfigResult.hpp"
#include "vendor/mpi2/mpi2_cnfg.h"

// Polled MPI CONFIG transport for startup and SAS topology refresh. Runtime
// callers must serialize access, stop SCSI submission, and prevent a concurrent
// interrupt consumer; command DMA is retained after any timeout.
template <typename Registers, typename QueueStorage>
class MPTConfigTransport {
public:
    using EventCallback = void (*)(const MPI2_EVENT_NOTIFICATION_REPLY *, void *);
    MPTConfigTransport(Registers &registers, QueueStorage &queues,
                       MPTCommandSlots &slots,
                       MPTReplyQueue<QueueStorage> &replies,
                       MPTRequestPoster<Registers> &poster,
                       uint16_t &reservedSMID)
        : registers_(registers), queues_(queues), slots_(slots),
          replies_(replies), poster_(poster), reservedSMID_(reservedSMID) {}

    void setEventCallback(EventCallback callback, void *context) {
        eventCallback_ = callback;
        eventContext_ = context;
    }

    // Call only after a confirmed IOC Message Unit Reset. The old IOC can no
    // longer own the request slot or any event-ACK state at this point.
    void resetAfterConfirmedIOCReset() {
        replies_.resetAfterConfirmedIOCReset();
        lastSMID_ = 0;
        poisoned_ = false;
        pendingAcks_.reset();
        eventAckInFlight_ = false;
        discoveryComplete_ = false;
    }

    bool enableSASDiscovery() {
        const uint64_t eventStartedAt = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        MPI2_EVENT_NOTIFICATION_REQUEST events{};
        events.Function = MPI2_FUNCTION_EVENT_NOTIFICATION;
        uint32_t mask[MPI2_EVENT_NOTIFY_EVENTMASK_WORDS]{};
        MPTBuildSASDiscoveryEventMask(mask);
        for (unsigned i = 0; i < MPI2_EVENT_NOTIFY_EVENTMASK_WORDS; ++i)
            events.EventMasks[i] = OSSwapHostToLittleInt32(mask[i]);
        MPI2_EVENT_NOTIFICATION_REPLY eventReply{};
        if (!executeBytes(&events, sizeof(events), &eventReply, sizeof(eventReply),
                          MPI2_FUNCTION_EVENT_NOTIFICATION, 5000)) {
            os_log(OS_LOG_DEFAULT, "H200 phase=EVENT_NOTIFICATION failed duration_ms=%llu",
                static_cast<unsigned long long>((clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - eventStartedAt) / 1000000ULL));
            return false;
        }
        os_log(OS_LOG_DEFAULT, "H200 phase=EVENT_NOTIFICATION done duration_ms=%llu",
            static_cast<unsigned long long>((clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - eventStartedAt) / 1000000ULL));
        const uint16_t eventStatus = OSSwapLittleToHostInt16(eventReply.IOCStatus) &
                                     MPI2_IOCSTATUS_MASK;
        if (eventStatus != MPI2_IOCSTATUS_SUCCESS) {
            os_log(OS_LOG_DEFAULT, "H200 discovery: EVENT_NOTIFICATION IOCStatus=%04x logInfo=%08x",
                eventStatus, OSSwapLittleToHostInt32(eventReply.IOCLogInfo));
            return false;
        }

        const uint64_t portStartedAt = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        MPI2_PORT_ENABLE_REQUEST port{};
        port.Function = MPI2_FUNCTION_PORT_ENABLE;
        MPI2_PORT_ENABLE_REPLY portReply{};
        if (!executeBytes(&port, sizeof(port), &portReply, sizeof(portReply),
                          MPI2_FUNCTION_PORT_ENABLE, 5000)) {
            os_log(OS_LOG_DEFAULT, "H200 phase=PORT_ENABLE failed duration_ms=%llu",
                static_cast<unsigned long long>((clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - portStartedAt) / 1000000ULL));
            return false;
        }
        os_log(OS_LOG_DEFAULT, "H200 phase=PORT_ENABLE done duration_ms=%llu",
            static_cast<unsigned long long>((clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - portStartedAt) / 1000000ULL));
        const uint16_t portStatus = OSSwapLittleToHostInt16(portReply.IOCStatus) &
                                    MPI2_IOCSTATUS_MASK;
        if (portStatus != MPI2_IOCSTATUS_SUCCESS || poisoned_) {
            os_log(OS_LOG_DEFAULT, "H200 discovery: PORT_ENABLE IOCStatus=%04x logInfo=%08x poisoned=%u",
                portStatus, OSSwapLittleToHostInt32(portReply.IOCLogInfo), poisoned_);
            return false;
        }
        os_log(OS_LOG_DEFAULT, "H200 discovery: PORT_ENABLE accepted; awaiting SAS_DISCOVERY event");
        return true;
    }

    bool waitForDiscovery(unsigned timeoutMs) {
        for (unsigned elapsed = 0; elapsed < timeoutMs; ++elapsed) {
            if (MPTDiscoveryAndAcksDrained(discoveryComplete_, eventAckInFlight_,
                                           pendingAcks_.count()))
                return true;
            MPTReply completion = replies_.pop();
            if (completion.kind == MPTReplyKind::empty) {
                IOSleep(1);
                continue;
            }
            registers_.write(MPI2_REPLY_POST_HOST_INDEX_OFFSET, replies_.index());
            if (completion.kind == MPTReplyKind::addressReply && completion.frame &&
                completion.smid == 0) {
                processEvent(completion);
                if (!replies_.recycle(completion)) { poisoned_ = true; return false; }
                registers_.write(MPI2_REPLY_FREE_HOST_INDEX_OFFSET,
                                 queues_.freeQueueIndex());
                if (poisoned_) return false;
                continue;
            }
            if (completion.kind == MPTReplyKind::addressReply && completion.frame &&
                completion.smid == reservedSMID_ && eventAckInFlight_) {
                if (queues_.replyFrameSizeBytes() < sizeof(MPI2_EVENT_ACK_REPLY)) {
                    poisoned_ = true;
                    return false;
                }
                MPI2_EVENT_ACK_REPLY ackReply{};
                memcpy(&ackReply, completion.frame, sizeof(ackReply));
                const bool ackValid = MPTEventAckReplyIsSuccess(
                    &ackReply, queues_.replyFrameSizeBytes());
                if (!replies_.recycle(completion)) poisoned_ = true;
                registers_.write(MPI2_REPLY_FREE_HOST_INDEX_OFFSET,
                                 queues_.freeQueueIndex());
                eventAckInFlight_ = false;
                os_log(OS_LOG_DEFAULT, "H200 phase=Event ACK reply valid=%u duration_ms=%llu",
                    static_cast<unsigned>(ackValid),
                    static_cast<unsigned long long>((clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - eventAckStartedAt_) / 1000000ULL));
                if (!ackValid) poisoned_ = true;
                if (poisoned_) return false;
                postPendingEventAck();
                continue;
            }
            if (completion.kind == MPTReplyKind::addressReply && replies_.recycle(completion)) {
                registers_.write(MPI2_REPLY_FREE_HOST_INDEX_OFFSET,
                                 queues_.freeQueueIndex());
            }
            poisoned_ = true;
            return false;
        }
        os_log(OS_LOG_DEFAULT, "H200 discovery: event drain timeout complete=%u ack=%u pending=%u",
            discoveryComplete_, eventAckInFlight_, pendingAcks_.count());
        poisoned_ = true;
        return false;
    }

    // Consume asynchronous event and ACK replies on the same serialized
    // consumer used by the SCSI completion path. Never pass a normal SCSI
    // reply here. The caller has already advanced the post host index.
    bool idleForPolledConfig() const {
        return !poisoned_ && !eventAckInFlight_ && pendingAcks_.empty();
    }

    bool discoveryCompleteAndAcksDrained() const {
        return MPTDiscoveryAndAcksDrained(discoveryComplete_, eventAckInFlight_,
                                           pendingAcks_.count());
    }

    bool isAsyncReply(const MPTReply &reply) const {
        return reply.kind == MPTReplyKind::addressReply && reply.frame &&
            (reply.smid == 0 || (reply.smid == reservedSMID_ && eventAckInFlight_));
    }

    bool consumeAsyncReply(const MPTReply &reply) {
        if (!isAsyncReply(reply) || poisoned_) return false;
        if (reply.smid == 0) {
            processEvent(reply);
        } else {
            if (queues_.replyFrameSizeBytes() < sizeof(MPI2_EVENT_ACK_REPLY)) {
                poisoned_ = true;
                return false;
            }
            MPI2_EVENT_ACK_REPLY ack{};
            memcpy(&ack, reply.frame, sizeof(ack));
            const bool ackValid = MPTEventAckReplyIsSuccess(&ack, queues_.replyFrameSizeBytes());
            if (!ackValid)
                poisoned_ = true;
            eventAckInFlight_ = false;
            os_log(OS_LOG_DEFAULT, "H200 phase=Event ACK reply valid=%u duration_ms=%llu",
                static_cast<unsigned>(ackValid),
                static_cast<unsigned long long>((clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - eventAckStartedAt_) / 1000000ULL));
        }
        if (!replies_.recycle(reply)) poisoned_ = true;
        else registers_.write(MPI2_REPLY_FREE_HOST_INDEX_OFFSET, queues_.freeQueueIndex());
        postPendingEventAck();
        return !poisoned_;
    }

    bool readExtendedPage(uint8_t pageType, uint8_t pageVersion,
                          uint32_t pageAddress, void *output,
                          size_t outputCapacity) {
        return readExtendedPageResult(pageType, pageVersion, pageAddress,
                                      output, outputCapacity) ==
               MPTConfigPageResult::success;
    }

    MPTConfigPageResult readExtendedPageResult(
        uint8_t pageType, uint8_t pageVersion, uint32_t pageAddress,
        void *output, size_t outputCapacity) {
        if (poisoned_ || !output ||
            outputCapacity < sizeof(MPI2_CONFIG_EXTENDED_PAGE_HEADER)) {
            return MPTConfigPageResult::failure;
        }

        MPI2_CONFIG_REQUEST request{};
        request.Action = MPI2_CONFIG_ACTION_PAGE_HEADER;
        request.Function = MPI2_FUNCTION_CONFIG;
        request.Header.PageVersion = pageVersion;
        request.Header.PageType = MPI2_CONFIG_PAGETYPE_EXTENDED;
        request.Header.PageNumber = 0;
        request.ExtPageType = pageType;
        // PAGE_HEADER identifies the page type and number only. The device
        // handle belongs to PAGE_READ_CURRENT, as in FreeBSD mps.
        MPI2_CONFIG_REPLY reply{};
        if (!execute(request, reply)) return MPTConfigPageResult::failure;
        const uint16_t headerStatus = OSSwapLittleToHostInt16(reply.IOCStatus) &
                                      MPI2_IOCSTATUS_MASK;
        if (headerStatus != MPI2_IOCSTATUS_SUCCESS || reply.ExtPageType != pageType ||
            reply.Header.PageVersion < pageVersion) {
            os_log(OS_LOG_DEFAULT, "H200 CONFIG: page header rejected type=%u requestedVersion=%u replyVersion=%u IOCStatus=%04x IOCLogInfo=%08x",
                pageType, pageVersion, reply.Header.PageVersion, headerStatus,
                OSSwapLittleToHostInt32(reply.IOCLogInfo));
            return MPTConfigPageResult::failure;
        }

        const uint16_t pageWords = OSSwapLittleToHostInt16(reply.ExtPageLength);
        if (!MPTConfigPageFits(pageWords, queues_.configBufferSize(), outputCapacity)) {
            os_log(OS_LOG_DEFAULT, "H200 CONFIG: invalid page length words=%u dmaBytes=%zu outputBytes=%zu type=%u",
                pageWords, queues_.configBufferSize(), outputCapacity, pageType);
            return MPTConfigPageResult::failure;
        }
        const size_t pageBytes = static_cast<size_t>(pageWords) * 4;

        void *pageBuffer = queues_.configBuffer(lastSMID_);
        const uint64_t pageDMA = queues_.configBufferAddress(lastSMID_);
        if (!pageBuffer || !pageDMA || pageBytes > MPI2_SGE_LENGTH_MASK)
            return MPTConfigPageResult::failure;
        memset(pageBuffer, 0, queues_.configBufferSize());

        request = {};
        request.Action = MPI2_CONFIG_ACTION_PAGE_READ_CURRENT;
        request.Function = MPI2_FUNCTION_CONFIG;
        request.ExtPageLength = OSSwapHostToLittleInt16(pageWords);
        request.ExtPageType = pageType;
        request.Header.PageVersion = pageVersion;
        request.Header.PageType = MPI2_CONFIG_PAGETYPE_EXTENDED;
        request.Header.PageNumber = 0;
        request.PageAddress = OSSwapHostToLittleInt32(pageAddress);
        const uint32_t sgeFlags = MPI2_SGE_FLAGS_SIMPLE_ELEMENT |
                                  MPI2_SGE_FLAGS_64_BIT_ADDRESSING |
                                  MPI2_SGE_FLAGS_IOC_TO_HOST |
                                  MPI2_SGE_FLAGS_LAST_ELEMENT |
                                  MPI2_SGE_FLAGS_END_OF_BUFFER |
                                  MPI2_SGE_FLAGS_END_OF_LIST;
        request.PageBufferSGE.MpiSimple.FlagsLength = OSSwapHostToLittleInt32(
            (sgeFlags << MPI2_SGE_FLAGS_SHIFT) | static_cast<uint32_t>(pageBytes));
        request.PageBufferSGE.MpiSimple.u.Address64.Low = OSSwapHostToLittleInt32(
            static_cast<uint32_t>(pageDMA));
        request.PageBufferSGE.MpiSimple.u.Address64.High = OSSwapHostToLittleInt32(
            static_cast<uint32_t>(pageDMA >> 32));

        if (!execute(request, reply)) return MPTConfigPageResult::failure;
        const uint16_t readStatus = OSSwapLittleToHostInt16(reply.IOCStatus) &
                                    MPI2_IOCSTATUS_MASK;
        if (MPTIsSASDeviceEnumerationEnd(readStatus, pageType, pageAddress)) {
            return MPTConfigPageResult::endOfEnumeration;
        }
        if (readStatus != MPI2_IOCSTATUS_SUCCESS) {
            os_log(OS_LOG_DEFAULT, "H200 CONFIG: page read rejected type=%u address=%08x IOCStatus=%04x IOCLogInfo=%08x",
                pageType, pageAddress, readStatus,
                OSSwapLittleToHostInt32(reply.IOCLogInfo));
            return MPTConfigPageResult::failure;
        }
        memcpy(output, pageBuffer, outputCapacity);
        return MPTConfigPageResult::success;
    }

    bool poisoned() const { return poisoned_; }

private:
    bool execute(const MPI2_CONFIG_REQUEST &request, MPI2_CONFIG_REPLY &reply) {
        return executeBytes(&request, sizeof(request), &reply, sizeof(reply),
                            MPI2_FUNCTION_CONFIG);
    }

    bool executeBytes(const void *request, size_t requestBytes, void *reply,
                      size_t replyCapacity, uint8_t expectedFunction,
                      unsigned timeoutMs = 5000) {
        if (requestBytes > queues_.requestFrameSizeBytes() || !request || !reply ||
            replyCapacity < 4 || poisoned_) return false;
        uint16_t smid = 0;
        if (!slots_.acquire(this, smid)) return false;
        lastSMID_ = smid;
        auto *frame = queues_.requestFrame(smid);
        MPI2_REQUEST_DESCRIPTOR_UNION descriptor{};
        if (!frame || !slots_.makeDefaultDescriptor(smid, 0, descriptor)) {
            slots_.cancel(smid);
            return false;
        }
        memset(frame, 0, queues_.requestFrameSizeBytes());
        memcpy(frame, request, requestBytes);
        __sync_synchronize();
        const auto *requestWords = reinterpret_cast<const uint32_t *>(frame);
        const auto *descriptorWords = reinterpret_cast<const uint32_t *>(&descriptor);
        poster_.post(descriptor);
        const uint64_t startedAt = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        if (expectedFunction == MPI2_FUNCTION_EVENT_NOTIFICATION ||
            expectedFunction == MPI2_FUNCTION_PORT_ENABLE)
            os_log(OS_LOG_DEFAULT, "H200 phase=%s post",
                expectedFunction == MPI2_FUNCTION_EVENT_NOTIFICATION ? "EVENT_NOTIFICATION" : "PORT_ENABLE");

        for (unsigned elapsed = 0; elapsed < timeoutMs; ++elapsed) {
            MPTReply completion = replies_.pop();
            if (completion.kind == MPTReplyKind::empty) {
                IOSleep(1);
                continue;
            }
            registers_.write(MPI2_REPLY_POST_HOST_INDEX_OFFSET, replies_.index());

            if (completion.kind == MPTReplyKind::addressReply && completion.frame) {
                bool responseCopied = false;
                if (completion.smid == smid &&
                    queues_.replyFrameSizeBytes() >= replyCapacity) {
                    memcpy(reply, completion.frame, replyCapacity);
                    responseCopied = true;
                }
                if (completion.smid == 0) {
                    processEvent(completion);
                    if (!replies_.recycle(completion)) {
                        poisoned_ = true;
                        return false;
                    }
                    registers_.write(MPI2_REPLY_FREE_HOST_INDEX_OFFSET,
                                     queues_.freeQueueIndex());
                    if (poisoned_) return false;
                    continue;
                }
                if (completion.smid == reservedSMID_ && eventAckInFlight_) {
                    if (queues_.replyFrameSizeBytes() < sizeof(MPI2_EVENT_ACK_REPLY)) {
                        poisoned_ = true;
                        return false;
                    }
                    MPI2_EVENT_ACK_REPLY ackReply{};
                    memcpy(&ackReply, completion.frame, sizeof(ackReply));
                    const bool ackValid = MPTEventAckReplyIsSuccess(
                        &ackReply, queues_.replyFrameSizeBytes());
                    if (!replies_.recycle(completion)) {
                        poisoned_ = true;
                        return false;
                    }
                    registers_.write(MPI2_REPLY_FREE_HOST_INDEX_OFFSET,
                                     queues_.freeQueueIndex());
                    os_log(OS_LOG_DEFAULT, "H200 phase=Event ACK reply valid=%u duration_ms=%llu",
                        static_cast<unsigned>(ackValid),
                        static_cast<unsigned long long>((clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - eventAckStartedAt_) / 1000000ULL));
                    if (!ackValid) {
                        poisoned_ = true;
                        return false;
                    }
                    eventAckInFlight_ = false;
                    postPendingEventAck();
                    if (poisoned_) return false;
                    continue;
                }
                if (!replies_.recycle(completion)) {
                    poisoned_ = true;
                    return false;
                }
                registers_.write(MPI2_REPLY_FREE_HOST_INDEX_OFFSET,
                                 queues_.freeQueueIndex());
                if (completion.smid != smid || !responseCopied) {
                    os_log(OS_LOG_DEFAULT, "H200 CONFIG: reply mismatch expectedSMID=%u actualSMID=%u copied=%u function=%u",
                        smid, completion.smid, responseCopied, expectedFunction);
                    poisoned_ = true;
                    return false;
                }
                const auto *replyBytes = static_cast<const uint8_t *>(reply);
                const size_t messageBytes = static_cast<size_t>(replyBytes[2]) * 4;
                if (replyBytes[3] != expectedFunction || messageBytes < replyCapacity ||
                    messageBytes > queues_.replyFrameSizeBytes() ||
                    slots_.taskForSMID(smid) != this) {
                    const auto *header = static_cast<const MPI2_CONFIG_REPLY *>(reply);
                    os_log(OS_LOG_DEFAULT, "H200 CONFIG: malformed reply expectedFunction=%u actualFunction=%u bytes=%zu required=%zu frame=%u IOCStatus=%04x logInfo=%08x",
                        expectedFunction, replyBytes[3], messageBytes, replyCapacity,
                        queues_.replyFrameSizeBytes(),
                        OSSwapLittleToHostInt16(header->IOCStatus) & MPI2_IOCSTATUS_MASK,
                        OSSwapLittleToHostInt32(header->IOCLogInfo));
                    // The descriptor alone cannot establish that the IOC
                    // completed this request. Keep its slot until reset.
                    poisoned_ = true;
                    return false;
                }
                void *completedTask = nullptr;
                if (!slots_.complete(smid, completedTask) || completedTask != this) {
                    poisoned_ = true;
                    return false;
                }
                if (expectedFunction == MPI2_FUNCTION_EVENT_NOTIFICATION ||
                    expectedFunction == MPI2_FUNCTION_PORT_ENABLE)
                    os_log(OS_LOG_DEFAULT, "H200 phase=%s reply duration_ms=%llu",
                        expectedFunction == MPI2_FUNCTION_EVENT_NOTIFICATION ? "EVENT_NOTIFICATION" : "PORT_ENABLE",
                        static_cast<unsigned long long>((clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - startedAt) / 1000000ULL));
                return true;
            }

            // A SCSI-success descriptor cannot complete a CONFIG request.
            poisoned_ = true;
            return false;
        }

        // The IOC may still DMA into the request or page buffer. Do not free
        // the SMID or its backing memory; require controller reset recovery.
        if (expectedFunction == MPI2_FUNCTION_EVENT_NOTIFICATION ||
            expectedFunction == MPI2_FUNCTION_PORT_ENABLE)
            os_log(OS_LOG_DEFAULT, "H200 phase=%s timeout duration_ms=%llu",
                expectedFunction == MPI2_FUNCTION_EVENT_NOTIFICATION ? "EVENT_NOTIFICATION" : "PORT_ENABLE",
                static_cast<unsigned long long>((clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - startedAt) / 1000000ULL));
        const uint64_t pending = replies_.pendingDescriptor();
        os_log(OS_LOG_DEFAULT, "H200 CONFIG: timeout fn=%u smid=%u pending=%016llx post=%u free=%u",
            expectedFunction, smid, static_cast<unsigned long long>(pending),
            replies_.index(), queues_.freeQueueIndex());
        os_log(OS_LOG_DEFAULT, "H200 CONFIG: descriptor=%08x:%08x request=%08x:%08x:%08x:%08x",
            descriptorWords[1], descriptorWords[0], requestWords[0], requestWords[1],
            requestWords[2], requestWords[3]);
        poisoned_ = true;
        return false;
    }

    void processEvent(const MPTReply &completion) {
        auto *event = static_cast<MPI2_EVENT_NOTIFICATION_REPLY *>(completion.frame);
        if (!MPTEventNotificationIsValid(event, queues_.replyFrameSizeBytes())) {
            poisoned_ = true;
            return;
        }
        const uint16_t eventCode = OSSwapLittleToHostInt16(event->Event);
        if (eventCode == MPI2_EVENT_SAS_DISCOVERY &&
            MPTGetSASDiscoveryStatus(event, queues_.replyFrameSizeBytes()) ==
                MPTSASDiscoveryStatus::invalid) {
            poisoned_ = true;
            return;
        }
        if (eventCode == MPI2_EVENT_SAS_TOPOLOGY_CHANGE_LIST) {
            MPTSASTopologySummary summary{};
            if (!MPTDecodeSASTopologyChange(event, queues_.replyFrameSizeBytes(), summary)) {
                poisoned_ = true;
                return;
            }
        }
        if (MPTIsSASDiscoveryComplete(event, queues_.replyFrameSizeBytes()))
            discoveryComplete_ = true;
        if (eventCallback_) eventCallback_(event, eventContext_);
        if (event->AckRequired == MPI2_EVENT_NOTIFICATION_ACK_REQUIRED) {
            if (!pendingAcks_.push(OSSwapLittleToHostInt16(event->Event),
                                   OSSwapLittleToHostInt32(event->EventContext))) {
                poisoned_ = true;
                return;
            }
        }
        postPendingEventAck();
    }

    void postPendingEventAck() {
        if (eventAckInFlight_ || pendingAcks_.empty() || !reservedSMID_ || poisoned_) return;
        auto *frame = queues_.requestFrame(reservedSMID_);
        if (!frame) { poisoned_ = true; return; }
        MPI2_EVENT_ACK_REQUEST request{};
        request.Function = MPI2_FUNCTION_EVENT_ACK;
        MPTEventAck pending{};
        if (!pendingAcks_.pop(pending)) { poisoned_ = true; return; }
        request.Event = OSSwapHostToLittleInt16(pending.event);
        request.EventContext = OSSwapHostToLittleInt32(pending.context);
        memset(frame, 0, queues_.requestFrameSizeBytes());
        memcpy(frame, &request, sizeof(request));
        MPI2_REQUEST_DESCRIPTOR_UNION descriptor{};
        memset(&descriptor, 0, sizeof(descriptor));
        descriptor.Default.RequestFlags = MPI2_REQ_DESCRIPT_FLAGS_DEFAULT_TYPE;
        descriptor.Default.SMID = OSSwapHostToLittleInt16(reservedSMID_);
        __sync_synchronize();
        poster_.post(descriptor);
        eventAckInFlight_ = true;
        eventAckStartedAt_ = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        os_log(OS_LOG_DEFAULT, "H200 phase=Event ACK post pending=%u", pendingAcks_.count());
    }

    Registers &registers_;
    QueueStorage &queues_;
    MPTCommandSlots &slots_;
    MPTReplyQueue<QueueStorage> &replies_;
    MPTRequestPoster<Registers> &poster_;
    uint16_t lastSMID_ = 0;
    bool poisoned_ = false;
    EventCallback eventCallback_ = nullptr;
    void *eventContext_ = nullptr;
    uint16_t &reservedSMID_;
    // Must absorb a complete reply-post-queue burst while polled CONFIG
    // transport is draining completions and issuing ACKs serially.
    MPTEventAckQueue<1024> pendingAcks_{};
    bool eventAckInFlight_ = false;
    bool discoveryComplete_ = false;
    uint64_t eventAckStartedAt_ = 0;
};
