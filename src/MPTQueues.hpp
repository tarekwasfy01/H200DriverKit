// SPDX-License-Identifier: BSD-2-Clause
#pragma once

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <IOKit/IOLib.h>
#include <libkern/OSByteOrder.h>
#include "vendor/mpi2/mpi2_type.h"
#include "vendor/mpi2/mpi2.h"
#include "vendor/mpi2/mpi2_ioc.h"
#include "vendor/mpi2/mpi2_init.h"
#include "vendor/mpi2/mpi2_cnfg.h"
#include "MPTRequestSlotLayout.hpp"
#include "MPTDmaLimits.hpp"

// MPI2_SGE_SIMPLE64 is 12 bytes on this ABI; 341 entries occupy 4092 bytes.
static_assert(kMPTChainBufferBytes >= 341 * sizeof(MPI2_SGE_SIMPLE64),
              "MPT chain buffers must hold every advertised SGE");
static constexpr size_t kMPTSenseBufferBytes = 252;
static constexpr size_t kMPTConfigBufferBytes = 4096;

// Queue layout and IOCInit request builder derived from FreeBSD mps.
// Dma must provide coherent, contiguous, low-4GiB storage and a real
// IOMemoryDescriptor/IODMACommand implementation before this can touch hardware.
template <typename Dma>
class MPTQueues {
public:
    explicit MPTQueues(Dma &allocator) : dma(allocator) {}

    int allocate(const MPI2_IOC_FACTS_REPLY &facts, unsigned replyCount = 255) {
        if (!facts.RequestCredit || !facts.ReplyFrameSize ||
            !facts.MaxReplyDescriptorPostQueueDepth) return -1;
        requestBytes = facts.IOCRequestFrameSize * 4;
        replyBytes = facts.ReplyFrameSize * 4;
        if (requestBytes < sizeof(MPI2_SCSI_IO_REQUEST) ||
            replyBytes < sizeof(MPI2_SCSI_IO_REPLY) ||
            replyBytes < sizeof(MPI2_EVENT_NOTIFICATION_REPLY) ||
            replyBytes < sizeof(MPI2_EVENT_ACK_REPLY) ||
            replyBytes < sizeof(MPI2_SCSI_TASK_MANAGE_REPLY) ||
            replyBytes < sizeof(MPI2_CONFIG_REPLY)) return -2;
        const unsigned usable = replyCount < facts.MaxReplyDescriptorPostQueueDepth
            ? replyCount : facts.MaxReplyDescriptorPostQueueDepth - 1;
        freeDepth = round16(usable + 1);
        postDepth = freeDepth;
        if (freeDepth > facts.MaxReplyDescriptorPostQueueDepth) {
            freeDepth = facts.MaxReplyDescriptorPostQueueDepth & ~15U;
            postDepth = freeDepth;
        }
        if (freeDepth < 16) return -3;
        MPTRequestSlotLayout layout{};
        if (!MPTRequestSlotLayout::make(facts, layout)) return -4;
        normalRequestCount = layout.normalCreditCount;
        highPriorityRequestCount = layout.highPriorityCreditCount;
        requestCount = layout.totalFrameCount;
        replyCount = freeDepth;
        // Each pool begins on a 16-byte boundary. The sense size (252)
        // and firmware frame size need not be multiples of eight.
        const size_t requestOffset = 0;
        const size_t chainOffset = align16(requestCount * requestBytes);
        const size_t senseOffset = align16(chainOffset + requestCount * kMPTChainBufferBytes);
        const size_t configOffset = align16(senseOffset + requestCount * kMPTSenseBufferBytes);
        const size_t replyOffset = align16(configOffset + requestCount * kMPTConfigBufferBytes);
        replyStride = align16(replyBytes);
        const size_t freeOffset = align16(replyOffset + replyCount * replyStride);
        const size_t postOffset = align16(freeOffset + freeDepth * sizeof(uint32_t));
        const size_t postBytes = postDepth * sizeof(uint64_t);
        if (dma.allocate(postOffset + postBytes,
                         16, 0xFFFFFFFFULL) != 0) return -5;
        auto *base = static_cast<uint8_t *>(dma.virtualAddress());
        requestBase = base + requestOffset;
        chainBase = base + chainOffset;
        senseBase = base + senseOffset;
        configBase = base + configOffset;
        replyBase = base + replyOffset;
        freeQueue = reinterpret_cast<uint32_t *>(base + freeOffset);
        postQueue = reinterpret_cast<uint64_t *>(base + postOffset);
        for (unsigned index = 0; index < freeDepth; ++index) {
            freeQueue[index] = OSSwapHostToLittleInt32(static_cast<uint32_t>(
                dma.busAddress(replyBase + index * replyStride)));
        }
        freeIndex = freeDepth - 1;
        memset(postQueue, 0xff, postBytes);
        return 0;
    }

    void release() {
        dma.release();
        requestBase = nullptr;
        replyBase = nullptr;
        chainBase = nullptr;
        senseBase = nullptr;
        configBase = nullptr;
        freeQueue = nullptr;
        postQueue = nullptr;
        freeIndex = 0;
    }
    bool addressesFit32Bits() const { return dma.highAddress() == 0; }
    unsigned requestFrameSizeWords() const { return static_cast<unsigned>(requestBytes / 4); }
    unsigned requestFrameSizeBytes() const { return static_cast<unsigned>(requestBytes); }
    unsigned requestSlotCount() const { return requestCount; }
    unsigned normalRequestSlotCount() const { return normalRequestCount; }
    unsigned highPriorityRequestSlotCount() const { return highPriorityRequestCount; }
    unsigned replyFrameSizeBytes() const { return static_cast<unsigned>(replyBytes); }
    size_t chainBufferSize() const { return kMPTChainBufferBytes; }
    void *chainBuffer(unsigned smid) const {
        if (!chainBase || smid == 0 || smid > requestCount) return nullptr;
        return chainBase + (smid - 1) * kMPTChainBufferBytes;
    }
    uint64_t chainBufferAddress(unsigned smid) const {
        return dma.busAddress(chainBuffer(smid));
    }
    void *senseBuffer(unsigned smid) const {
        if (!senseBase || smid == 0 || smid > requestCount) return nullptr;
        return senseBase + (smid - 1) * kMPTSenseBufferBytes;
    }
    uint32_t senseBufferAddress(unsigned smid) const {
        const uint64_t address = dma.busAddress(senseBuffer(smid));
        return address <= UINT32_MAX ? static_cast<uint32_t>(address) : 0;
    }
    size_t senseBufferSize() const { return kMPTSenseBufferBytes; }
    void *configBuffer(unsigned smid) const {
        if (!configBase || smid == 0 || smid > requestCount) return nullptr;
        return configBase + (smid - 1) * kMPTConfigBufferBytes;
    }
    uint64_t configBufferAddress(unsigned smid) const {
        return dma.busAddress(configBuffer(smid));
    }
    size_t configBufferSize() const { return kMPTConfigBufferBytes; }
    unsigned freeQueueIndex() const { return freeIndex; }
    unsigned freeQueueDepth() const { return freeDepth; }
    unsigned postQueueDepth() const { return postDepth; }
    MPI2_REPLY_DESCRIPTORS_UNION *replyPostQueue() const {
        return reinterpret_cast<MPI2_REPLY_DESCRIPTORS_UNION *>(postQueue);
    }
    MPI2_SCSI_IO_REQUEST *requestFrame(unsigned smid) const {
        if (!requestBase || smid == 0 || smid > requestCount ||
            requestBytes < sizeof(MPI2_SCSI_IO_REQUEST)) return nullptr;
        return reinterpret_cast<MPI2_SCSI_IO_REQUEST *>(
            requestBase + (smid - 1) * requestBytes);
    }
    bool resolveReplyFrame(uint32_t address, void *&frame) const {
        frame = nullptr;
        const uint64_t baseAddress = replyBase ? dma.busAddress(replyBase) : 0;
        if (!replyBase || address < baseAddress) return false;
        const uint64_t delta = static_cast<uint64_t>(address) - baseAddress;
        if (!replyStride || delta >= static_cast<uint64_t>(freeDepth) * replyStride ||
            delta % replyStride != 0) return false;
        frame = replyBase + delta;
        return true;
    }
    bool recycleReplyFrame(uint32_t address) {
        void *frame = nullptr;
        if (!freeQueue || !resolveReplyFrame(address, frame)) return false;
        if (++freeIndex >= freeDepth) freeIndex = 0;
        freeQueue[freeIndex] = OSSwapHostToLittleInt32(address);
        __sync_synchronize();
        return true;
    }
    uint64_t requestAddress() const { return dma.busAddress(requestBase); }
    uint64_t freeAddress() const { return dma.busAddress(freeQueue); }
    uint64_t postAddress() const { return dma.busAddress(postQueue); }

    void prepareInit(const MPI2_IOC_FACTS_REPLY &facts, MPI2_IOC_INIT_REQUEST &init) const {
        memset(&init, 0, sizeof(init));
        init.WhoInit = MPI2_WHOINIT_HOST_DRIVER;
        init.Function = MPI2_FUNCTION_IOC_INIT;
        init.MsgVersion = OSSwapHostToLittleInt16(MPI2_VERSION);
        init.HeaderVersion = OSSwapHostToLittleInt16(MPI2_HEADER_VERSION);
        init.SystemRequestFrameSize = OSSwapHostToLittleInt16(requestFrameSizeWords());
        init.ReplyDescriptorPostQueueDepth = OSSwapHostToLittleInt16(postDepth);
        init.ReplyFreeQueueDepth = OSSwapHostToLittleInt16(freeDepth);
        setAddress(init.SystemRequestFrameBaseAddress, requestAddress());
        setAddress(init.ReplyDescriptorPostQueueAddress, postAddress());
        setAddress(init.ReplyFreeQueueAddress, freeAddress());
        (void)facts;
    }

private:
    static void setAddress(U64 &field, uint64_t address) {
        field.Low = OSSwapHostToLittleInt32(static_cast<uint32_t>(address));
        field.High = OSSwapHostToLittleInt32(static_cast<uint32_t>(address >> 32));
    }
    static unsigned round16(unsigned value) { return (value + 15U) & ~15U; }
    static size_t align16(size_t value) { return (value + 15) & ~size_t(15); }
    Dma &dma;
    uint8_t *requestBase = nullptr;
    uint8_t *chainBase = nullptr;
    uint8_t *senseBase = nullptr;
    uint8_t *configBase = nullptr;
    uint8_t *replyBase = nullptr;
    uint32_t *freeQueue = nullptr;
    uint64_t *postQueue = nullptr;
    size_t requestBytes = 0, replyBytes = 0, replyStride = 0;
    unsigned requestCount = 0, normalRequestCount = 0;
    unsigned highPriorityRequestCount = 0, freeDepth = 0, postDepth = 0;
    unsigned freeIndex = 0;
};
