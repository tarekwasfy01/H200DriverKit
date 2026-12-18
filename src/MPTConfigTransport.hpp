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
        portEnableSMID_ = 0;
        portEnableInFlight_ = false;
        portEnableComplete_ = false;
        portEnableStartedAt_ = 0;
    }

    // FreeBSD mps reads IOC Page 8 before event registration. Use its
    // read-only PAGE_HEADER request as a queue-path checkpoint: this proves
    // whether normal MPI request/reply DMA works before testing EVENT_NOTIFY.
    bool probeIOCConfigQueue() {
        const uint64_t startedAt = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        MPI2_CONFIG_REQUEST request{};
        request.Function = MPI2_FUNCTION_CONFIG;
        request.Action = MPI2_CONFIG_ACTION_PAGE_HEADER;
        request.Header.PageType = MPI2_CONFIG_PAGETYPE_IOC;
        request.Header.PageNumber = 8;
        request.Header.PageVersion = MPI2_IOCPAGE8_PAGEVERSION;
        MPI2_CONFIG_REPLY reply{};
        if (!execute(request, reply)) {
            os_log(OS_LOG_DEFAULT, "H200 phase=CONFIG_QUEUE_PROBE failed duration_ms=%llu",
                static_cast<unsigned long long>((clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - startedAt) / 1000000ULL));
            return false;
        }
        const uint16_t status = OSSwapLittleToHostInt16(reply.IOCStatus) & MPI2_IOCSTATUS_MASK;
        const bool valid = status == MPI2_IOCSTATUS_SUCCESS &&
            MPTConfigPageTypeMatches(reply.Header.PageType, MPI2_CONFIG_PAGETYPE_IOC) &&
            reply.Header.PageNumber == 8 &&
            reply.Header.PageVersion >= MPI2_IOCPAGE8_PAGEVERSION;
        os_log(OS_LOG_DEFAULT, "H200 phase=CONFIG_QUEUE_PROBE done valid=%u IOCStatus=%04x pageType=%u pageNumber=%u pageVersion=%u duration_ms=%llu",
            static_cast<unsigned>(valid), status, reply.Header.PageType,
            reply.Header.PageNumber, reply.Header.PageVersion,
            static_cast<unsigned long long>((clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - startedAt) / 1000000ULL));
        return valid;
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

        if (!postPortEnable()) {
            os_log(OS_LOG_DEFAULT, "H200 phase=PORT_ENABLE post failed");
            return false;
        }
        os_log(OS_LOG_DEFAULT, "H200 discovery: PORT_ENABLE posted smid=%u asynchronously",
            portEnableSMID_);
        return true;
    }

    bool waitForDiscovery(unsigned timeoutMs) {
        for (unsigned elapsed = 0; elapsed < timeoutMs; ++elapsed) {
            if (discoveryCompleteAndAcksDrained())
                return true;
            MPTReply completion = replies_.pop();
            if (completion.kind == MPTReplyKind::empty) {
                IOSleep(1);
                continue;
            }
            os_log(OS_LOG_DEFAULT,
                "H200 MPI async reply: kind=%u raw=%016llx smid=%u frameDMA=%08x mapped=%u",
                static_cast<unsigned>(completion.kind),
                static_cast<unsigned long long>(completion.rawDescriptor),
                completion.smid, completion.replyFrameAddress,
                completion.frame != nullptr);
            registers_.write(MPI2_REPLY_POST_HOST_INDEX_OFFSET, replies_.index());
            if (!isAsyncReply(completion) || !consumeAsyncReply(completion))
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
        return portEnableComplete_ &&
            MPTDiscoveryAndAcksDrained(discoveryComplete_, eventAckInFlight_,
                                       pendingAcks_.count());
    }

    bool isAsyncReply(const MPTReply &reply) const {
        return reply.kind == MPTReplyKind::addressReply && reply.frame &&
            (reply.smid == 0 ||
             (reply.smid == reservedSMID_ && eventAckInFlight_) ||
             (portEnableInFlight_ && reply.smid == portEnableSMID_));
    }

    bool consumeAsyncReply(const MPTReply &reply) {
        if (!isAsyncReply(reply) || poisoned_) return false;
        if (reply.smid == 0) {
            processEvent(reply);
        } else if (portEnableInFlight_ && reply.smid == portEnableSMID_) {
            if (queues_.replyFrameSizeBytes() < sizeof(MPI2_PORT_ENABLE_REPLY)) {
                poisoned_ = true;
            } else {
                MPI2_PORT_ENABLE_REPLY response{};
                memcpy(&response, reply.frame, sizeof(response));
                const size_t messageBytes = static_cast<size_t>(response.MsgLength) * 4;
                void *completedTask = nullptr;
                if (response.Function != MPI2_FUNCTION_PORT_ENABLE ||
                    messageBytes < sizeof(response) ||
                    messageBytes > queues_.replyFrameSizeBytes() ||
                    !slots_.complete(portEnableSMID_, completedTask) ||
                    completedTask != this) {
                    poisoned_ = true;
                } else {
                    const uint16_t status = OSSwapLittleToHostInt16(response.IOCStatus) &
                                            MPI2_IOCSTATUS_MASK;
                    portEnableInFlight_ = false;
                    portEnableSMID_ = 0;
                    portEnableComplete_ = status == MPI2_IOCSTATUS_SUCCESS;
                    os_log(OS_LOG_DEFAULT,
                        "H200 phase=PORT_ENABLE reply status=%04x logInfo=%08x duration_ms=%llu",
                        status, OSSwapLittleToHostInt32(response.IOCLogInfo),
                        static_cast<unsigned long long>(
                            (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - portEnableStartedAt_) / 1000000ULL));
                    portEnableStartedAt_ = 0;
                    if (!portEnableComplete_) poisoned_ = true;
                }
            }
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
        if (headerStatus != MPI2_IOCSTATUS_SUCCESS ||
            !MPTConfigPageTypeMatches(reply.Header.PageType, MPI2_CONFIG_PAGETYPE_EXTENDED) ||
            reply.ExtPageType != pageType ||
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
        if (!queues_.syncForCPU(pageBuffer, pageBytes)) {
            poisoned_ = true;
            return MPTConfigPageResult::failure;
        }
        memcpy(output, pageBuffer, outputCapacity);
        return MPTConfigPageResult::success;
    }

    bool poisoned() const { return poisoned_; }

private:
    bool postPortEnable() {
        if (poisoned_ || portEnableInFlight_ || portEnableComplete_) return false;
        uint16_t smid = 0;
        if (!slots_.acquire(this, smid)) return false;
        auto *frame = queues_.requestFrame(smid);
        MPI2_REQUEST_DESCRIPTOR_UNION descriptor{};
        if (!frame || !slots_.makeDefaultDescriptor(smid, 0, descriptor)) {
            slots_.cancel(smid);
            return false;
        }
        MPI2_PORT_ENABLE_REQUEST request{};
        request.Function = MPI2_FUNCTION_PORT_ENABLE;
        memset(frame, 0, queues_.requestFrameSizeBytes());
        memcpy(frame, &request, sizeof(request));
        if (!queues_.syncForDevice(frame, queues_.requestFrameSizeBytes())) {
            slots_.cancel(smid);
            poisoned_ = true;
            return false;
        }
        portEnableSMID_ = smid;
        portEnableInFlight_ = true;
        portEnableStartedAt_ = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        os_log(OS_LOG_DEFAULT, "H200 MPI request post function=%u smid=%u bytes=%zu async=1",
            MPI2_FUNCTION_PORT_ENABLE, smid, sizeof(request));
        poster_.post(descriptor);
        return true;
    }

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
        // Validate the on-wire function byte before touching the controller,
        // and record it independently of the caller's phase label.
        const auto *requestBytesView = reinterpret_cast<const uint8_t *>(frame);
        const uint8_t actualFunction = requestBytesView[3];
        if (actualFunction != expectedFunction) {
            os_log(OS_LOG_DEFAULT,
                "H200 MPI request rejected phaseFunction=%u requestFunction=%u smid=%u bytes=%zu",
                expectedFunction, actualFunction, smid, requestBytes);
            slots_.cancel(smid);
            poisoned_ = true;
            return false;
        }
        const auto *requestWords = reinterpret_cast<const uint32_t *>(frame);
        const auto *descriptorWords = reinterpret_cast<const uint32_t *>(&descriptor);
        os_log(OS_LOG_DEFAULT,
            "H200 MPI request post function=%u smid=%u bytes=%zu",
            actualFunction, smid, requestBytes);
        if (expectedFunction == MPI2_FUNCTION_CONFIG) {
            os_log(OS_LOG_DEFAULT,
                "H200 CONFIG: pre-post fn=%u smid=%u req=%08x:%08x descriptor=%08x:%08x HIS=%08x post=%u free=%u",
                expectedFunction, smid, OSSwapLittleToHostInt32(requestWords[1]),
                OSSwapLittleToHostInt32(requestWords[0]),
                OSSwapLittleToHostInt32(descriptorWords[1]),
                OSSwapLittleToHostInt32(descriptorWords[0]),
                registers_.read(MPI2_HOST_INTERRUPT_STATUS_OFFSET),
                registers_.read(MPI2_REPLY_POST_HOST_INDEX_OFFSET),
                registers_.read(MPI2_REPLY_FREE_HOST_INDEX_OFFSET));
        }
        if (!queues_.syncForDevice(frame, queues_.requestFrameSizeBytes())) {
            slots_.cancel(smid);
            poisoned_ = true;
            return false;
        }
        poster_.post(descriptor);
        if (expectedFunction == MPI2_FUNCTION_CONFIG) {
            __sync_synchronize();
            os_log(OS_LOG_DEFAULT,
                "H200 CONFIG: post-issued doorbell=%08x HIS=%08x post=%u free=%u",
                registers_.read(MPI2_DOORBELL_OFFSET),
                registers_.read(MPI2_HOST_INTERRUPT_STATUS_OFFSET),
                registers_.read(MPI2_REPLY_POST_HOST_INDEX_OFFSET),
                registers_.read(MPI2_REPLY_FREE_HOST_INDEX_OFFSET));
        }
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
            os_log(OS_LOG_DEFAULT,
                "H200 MPI reply: kind=%u raw=%016llx smid=%u frameDMA=%08x mapped=%u expectedSMID=%u function=%u",
                static_cast<unsigned>(completion.kind),
                static_cast<unsigned long long>(completion.rawDescriptor),
                completion.smid, completion.replyFrameAddress,
                completion.frame != nullptr, smid, expectedFunction);
            registers_.write(MPI2_REPLY_POST_HOST_INDEX_OFFSET, replies_.index());

            if (completion.kind == MPTReplyKind::addressReply && completion.frame) {
                bool responseCopied = false;
                if (completion.smid == smid &&
                    queues_.replyFrameSizeBytes() >= replyCapacity) {
                    memcpy(reply, completion.frame, replyCapacity);
                    responseCopied = true;
                }
                if (expectedFunction == MPI2_FUNCTION_CONFIG && responseCopied) {
                    const auto *bytes = static_cast<const uint8_t *>(reply);
                    os_log(OS_LOG_DEFAULT,
                        "H200 CONFIG: reply bytes=%02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x",
                        bytes[0], bytes[1], bytes[2], bytes[3], bytes[4], bytes[5],
                        bytes[6], bytes[7], bytes[8], bytes[9], bytes[10], bytes[11],
                        bytes[12], bytes[13], bytes[14], bytes[15], bytes[16], bytes[17],
                        bytes[18], bytes[19], bytes[20], bytes[21], bytes[22], bytes[23]);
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

            // A SCSI-success or unsupported descriptor cannot complete a
            // CONFIG request. Preserve the raw descriptor in the log before
            // poisoning the transport; the ring has already been consumed.
            os_log(OS_LOG_DEFAULT,
                "H200 CONFIG: unexpected completion kind=%u raw=%016llx smid=%u frameDMA=%08x expectedSMID=%u",
                static_cast<unsigned>(completion.kind),
                static_cast<unsigned long long>(completion.rawDescriptor),
                completion.smid, completion.replyFrameAddress, smid);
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
        queues_.logReplyRingMapping();
        unsigned occupied = 0;
        uint64_t samples[4] = {UINT64_MAX, UINT64_MAX, UINT64_MAX, UINT64_MAX};
        auto *postQueue = queues_.replyPostQueue();
        const unsigned postDepth = queues_.postQueueDepth();
        if (postQueue) {
            auto *postBytes = reinterpret_cast<volatile void *>(postQueue);
            for (unsigned index = 0; index < postDepth; ++index) {
                const uint64_t value = OSReadLittleInt64(postBytes, index * sizeof(uint64_t));
                if (value != UINT64_MAX) {
                    if (occupied < 4) samples[occupied] = value;
                    ++occupied;
                }
            }
        }
        os_log(OS_LOG_DEFAULT, "H200 MPI: timeout function=%u smid=%u pending=%016llx post=%u/%u free=%u/%u occupied=%u samples=%016llx,%016llx,%016llx,%016llx",
            expectedFunction, smid, static_cast<unsigned long long>(pending),
            replies_.index(), postDepth, queues_.freeQueueIndex(), queues_.freeQueueDepth(), occupied,
            static_cast<unsigned long long>(samples[0]),
            static_cast<unsigned long long>(samples[1]),
            static_cast<unsigned long long>(samples[2]),
            static_cast<unsigned long long>(samples[3]));
        os_log(OS_LOG_DEFAULT, "H200 MPI: timeout regs doorbell=%08x HIS=%08x HIM=%08x replyPost=%u replyFree=%u requestFrameDMA=%08x requestBytes=%u",
            registers_.read(MPI2_DOORBELL_OFFSET),
            registers_.read(MPI2_HOST_INTERRUPT_STATUS_OFFSET),
            registers_.read(MPI2_HOST_INTERRUPT_MASK_OFFSET),
            registers_.read(MPI2_REPLY_POST_HOST_INDEX_OFFSET),
            registers_.read(MPI2_REPLY_FREE_HOST_INDEX_OFFSET),
            static_cast<uint32_t>(queues_.requestAddress() + static_cast<uint64_t>(smid) * queues_.requestFrameSizeBytes()),
            queues_.requestFrameSizeBytes());
        os_log(OS_LOG_DEFAULT, "H200 MPI: timeout descriptor=%08x:%08x request=%08x:%08x:%08x:%08x",
            descriptorWords[1], descriptorWords[0], requestWords[0], requestWords[1],
            requestWords[2], requestWords[3]);
        // Reply frames are zeroed at allocation. Compare the first frame's
        // header with the post ring before resetting and releasing DMA.
        const uint32_t firstFree = queues_.firstReplyFrameAddress();
        void *firstFrame = nullptr;
        if (queues_.resolveReplyFrame(firstFree, firstFrame) && firstFrame &&
            queues_.replyFrameSizeBytes() >= 2 * sizeof(uint32_t)) {
            const auto *replyHeader = static_cast<const volatile void *>(firstFrame);
            os_log(OS_LOG_DEFAULT, "H200 MPI: timeout first reply frame DMA=%08x header=%08x:%08x",
                firstFree, OSReadLittleInt32(replyHeader, 0), OSReadLittleInt32(replyHeader, 4));
        }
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
        if (!queues_.syncForDevice(frame, queues_.requestFrameSizeBytes())) {
            poisoned_ = true;
            return;
        }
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
    uint16_t portEnableSMID_ = 0;
    bool portEnableInFlight_ = false;
    bool portEnableComplete_ = false;
    uint64_t portEnableStartedAt_ = 0;
};
