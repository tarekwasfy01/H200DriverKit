// SPDX-License-Identifier: BSD-2-Clause
#pragma once

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <IOKit/IOLib.h>
#include <os/log.h>
#include <libkern/OSByteOrder.h>
#include "vendor/mpi2/mpi2_type.h"
#include "vendor/mpi2/mpi2.h"
#include "vendor/mpi2/mpi2_ioc.h"
#include "vendor/mpi2/mpi2_init.h"
#include "vendor/mpi2/mpi2_cnfg.h"
#include "MPTRequestSlotLayout.hpp"
#include "MPTDmaLimits.hpp"
#include "MPTDmaRegion.hpp"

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

    static bool requestLayout(const MPI2_IOC_FACTS_REPLY &facts, MPTRequestSlotLayout &layout) {
        unsigned maxNormal = MPTRequestSlotLayout::kMaximumNormalCredits;
        if constexpr (Dma::kSeparateRegions) {
            const unsigned frameBytes = facts.IOCRequestFrameSize * 4U;
            if (!frameBytes || kDmaPageBytes / frameBytes < 4) return false;
            // SMID zero and the high-priority frame each take one frame.
            const unsigned pageCredits = kDmaPageBytes / frameBytes - 2;
            if (pageCredits < maxNormal) maxNormal = pageCredits;
        }
        return MPTRequestSlotLayout::make(facts, layout, maxNormal);
    }

    int allocate(const MPI2_IOC_FACTS_REPLY &facts, unsigned replyCount = 255) {
        if (requestBase) return -5;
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
        if (!requestLayout(facts, layout)) return -4;
        normalRequestCount = layout.normalCreditCount;
        highPriorityRequestCount = layout.highPriorityCreditCount;
        requestCount = layout.totalFrameCount;
        const size_t postBytes = postDepth * sizeof(uint64_t);
        replyStride = align16(replyBytes);
        if constexpr (Dma::kSeparateRegions) {
            if (!allocateSeparate(postBytes)) {
                release();
                return -5;
            }
        } else {
            replyCount = freeDepth;
            // Each pool begins on a 16-byte boundary. The sense size (252)
            // and firmware frame size need not be multiples of eight.
            const size_t requestOffset = 0;
            const size_t chainOffset = align16((requestCount + 1) * requestBytes);
            const size_t senseOffset = align16(chainOffset + requestCount * kMPTChainBufferBytes);
            const size_t configOffset = align16(senseOffset + requestCount * kMPTSenseBufferBytes);
            const size_t replyOffset = align16(configOffset + requestCount * kMPTConfigBufferBytes);
            const size_t freeOffset = align16(replyOffset + replyCount * replyStride);
            const size_t postOffset = align16(freeOffset + freeDepth * sizeof(uint32_t));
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
        }
        freeIndex = freeDepth - 1;
        memset(postQueue, 0xff, postBytes);
        if constexpr (Dma::kSeparateRegions) {
            // SMID zero is reserved. A nonzero word distinguishes a stale
            // DMA view from one that sees host writes to the request pool.
            static_cast<uint8_t *>(requestRegion.cpuAddress)[0] = 0xa5;
            const bool requestVisible = syncForDevice(requestRegion.cpuAddress, requestRegion.length) &&
                dma.validateQueueMapping(requestRegion);
            static_cast<uint8_t *>(requestRegion.cpuAddress)[0] = 0;
            const bool requestRestored = syncForDevice(requestRegion.cpuAddress, requestRegion.length);
            const bool ringsVisible = syncForDevice(hardwareQueuesRegion.cpuAddress, hardwareQueuesRegion.length) &&
                dma.validateQueueMapping(hardwareQueuesRegion);
            if (!requestVisible || !requestRestored || !ringsVisible) {
                os_log(OS_LOG_DEFAULT, "H200 DMA validation: request=%u rings=%u",
                    requestVisible, ringsVisible);
                release();
                return -6;
            }
        }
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
        requestRegion = {};
        hardwareQueuesRegion = {};
        freeRegion = {};
        postRegion = {};
        for (auto &slot : slotRegions) slot = {};
        for (auto &reply : replyRegions) reply = {};
    }
    bool addressesFit32Bits() const {
        if constexpr (Dma::kSeparateRegions) {
            if (!requestRegion.valid() || !hardwareQueuesRegion.valid() ||
                !freeQueue || !postQueue ||
                !rangeFits32Bits(requestRegion) ||
                !rangeFits32Bits(hardwareQueuesRegion)) return false;
            for (unsigned index = 0; index < requestCount; ++index) {
                if (!slotRegions[index].chain.valid() ||
                    !slotRegions[index].sense.valid() ||
                    !slotRegions[index].config.valid() ||
                    !rangeFits32Bits(slotRegions[index].chain) ||
                    !rangeFits32Bits(slotRegions[index].sense) ||
                    !rangeFits32Bits(slotRegions[index].config)) return false;
            }
            for (unsigned index = 0; index < freeDepth; ++index)
                if (!replyRegions[index].valid() ||
                    !rangeFits32Bits(replyRegions[index])) return false;
            return true;
        }
        else return dma.highAddress() == 0;
    }
    unsigned requestFrameSizeWords() const { return static_cast<unsigned>(requestBytes / 4); }
    unsigned requestFrameSizeBytes() const { return static_cast<unsigned>(requestBytes); }
    unsigned requestSlotCount() const { return requestCount; }
    unsigned normalRequestSlotCount() const { return normalRequestCount; }
    unsigned highPriorityRequestSlotCount() const { return highPriorityRequestCount; }
    unsigned replyFrameSizeBytes() const { return static_cast<unsigned>(replyBytes); }
    size_t chainBufferSize() const { return kMPTChainBufferBytes; }
    void *chainBuffer(unsigned smid) const {
        if (!requestBase || smid == 0 || smid > requestCount) return nullptr;
        if constexpr (Dma::kSeparateRegions) return slotRegions[smid - 1].chain.cpuAddress;
        return chainBase + (smid - 1) * kMPTChainBufferBytes;
    }
    uint64_t chainBufferAddress(unsigned smid) const {
        if constexpr (Dma::kSeparateRegions)
            return chainBuffer(smid) ? slotRegions[smid - 1].chain.deviceAddress : 0;
        else return dma.busAddress(chainBuffer(smid));
    }
    void *senseBuffer(unsigned smid) const {
        if (!requestBase || smid == 0 || smid > requestCount) return nullptr;
        if constexpr (Dma::kSeparateRegions) return slotRegions[smid - 1].sense.cpuAddress;
        return senseBase + (smid - 1) * kMPTSenseBufferBytes;
    }
    uint32_t senseBufferAddress(unsigned smid) const {
        if constexpr (Dma::kSeparateRegions)
            return senseBuffer(smid) ? static_cast<uint32_t>(slotRegions[smid - 1].sense.deviceAddress) : 0;
        else {
            const uint64_t address = dma.busAddress(senseBuffer(smid));
            return address <= UINT32_MAX ? static_cast<uint32_t>(address) : 0;
        }
    }
    size_t senseBufferSize() const { return kMPTSenseBufferBytes; }
    void *configBuffer(unsigned smid) const {
        if (!requestBase || smid == 0 || smid > requestCount) return nullptr;
        if constexpr (Dma::kSeparateRegions) return slotRegions[smid - 1].config.cpuAddress;
        return configBase + (smid - 1) * kMPTConfigBufferBytes;
    }
    uint64_t configBufferAddress(unsigned smid) const {
        if constexpr (Dma::kSeparateRegions)
            return configBuffer(smid) ? slotRegions[smid - 1].config.deviceAddress : 0;
        else return dma.busAddress(configBuffer(smid));
    }
    size_t configBufferSize() const { return kMPTConfigBufferBytes; }
    bool syncForDevice(const void *pointer, size_t length) const {
        if constexpr (Dma::kSeparateRegions) return dma.sync(pointer, length, true);
        return true;
    }
    bool syncForCPU(const void *pointer, size_t length) const {
        if constexpr (Dma::kSeparateRegions) return dma.sync(pointer, length, false);
        return true;
    }
    unsigned freeQueueIndex() const { return freeIndex; }
    uint32_t firstReplyFrameAddress() const {
        if (!freeQueue || !freeDepth) return 0;
        return OSSwapLittleToHostInt32(freeQueue[0]);
    }
    unsigned freeQueueDepth() const { return freeDepth; }
    unsigned postQueueDepth() const { return postDepth; }
    void logReplyRingMapping() const {
        if constexpr (Dma::kSeparateRegions)
            (void)dma.validateQueueMapping(hardwareQueuesRegion);
    }
    MPI2_REPLY_DESCRIPTORS_UNION *replyPostQueue() const {
        return reinterpret_cast<MPI2_REPLY_DESCRIPTORS_UNION *>(postQueue);
    }
    MPI2_SCSI_IO_REQUEST *requestFrame(unsigned smid) const {
        if (!requestBase || smid == 0 || smid > requestCount ||
            requestBytes < sizeof(MPI2_SCSI_IO_REQUEST)) return nullptr;
        return reinterpret_cast<MPI2_SCSI_IO_REQUEST *>(
            requestBase + smid * requestBytes);
    }
    bool resolveReplyFrame(uint32_t address, void *&frame) const {
        frame = nullptr;
        if constexpr (Dma::kSeparateRegions) {
            if (!requestBase || !address) return false;
            for (unsigned index = 0; index < freeDepth; ++index) {
                if (replyRegions[index].deviceAddress == address) {
                    frame = replyRegions[index].cpuAddress;
                    return true;
                }
            }
            return false;
        } else {
            const uint64_t baseAddress = replyBase ? dma.busAddress(replyBase) : 0;
            if (!replyBase || address < baseAddress) return false;
            const uint64_t delta = static_cast<uint64_t>(address) - baseAddress;
            if (!replyStride || delta >= static_cast<uint64_t>(freeDepth) * replyStride ||
                delta % replyStride != 0) return false;
            frame = replyBase + delta;
            return true;
        }
    }
    bool recycleReplyFrame(uint32_t address) {
        void *frame = nullptr;
        if (!freeQueue || !resolveReplyFrame(address, frame)) return false;
        const unsigned nextIndex = (freeIndex + 1) % freeDepth;
        freeQueue[nextIndex] = OSSwapHostToLittleInt32(address);
        __sync_synchronize();
        if (!syncForDevice(&freeQueue[nextIndex], sizeof(freeQueue[0]))) return false;
        freeIndex = nextIndex;
        return true;
    }
    uint64_t requestAddress() const {
        if constexpr (Dma::kSeparateRegions) return requestRegion.deviceAddress;
        else return dma.busAddress(requestBase);
    }
    uint64_t freeAddress() const {
        if constexpr (Dma::kSeparateRegions) return freeRegion.deviceAddress;
        else return dma.busAddress(freeQueue);
    }
    uint64_t postAddress() const {
        if constexpr (Dma::kSeparateRegions) return postRegion.deviceAddress;
        else return dma.busAddress(postQueue);
    }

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
    static constexpr unsigned kDmaPageBytes = 4096;
    static constexpr unsigned kMaximumReplyFrames = 256;
    struct SlotRegions { MPTDmaRegion chain, sense, config; };
    // Keep only the storage actually used by each backend.
    SlotRegions slotRegions[Dma::kSeparateRegions ? MPTRequestSlotLayout::kMaximumNormalCredits + 1 : 1]{};
    MPTDmaRegion replyRegions[Dma::kSeparateRegions ? kMaximumReplyFrames : 1]{};
    MPTDmaRegion requestRegion{}, hardwareQueuesRegion{}, freeRegion{}, postRegion{};

    bool allocateSeparate(size_t postBytes) {
        if constexpr (!Dma::kSeparateRegions) return false;
        else {
            if (freeDepth > kMaximumReplyFrames ||
                !allocateRegion("request frames", (requestCount + 1) * requestBytes, requestRegion)) return false;
            // Match FreeBSD mps_alloc_hw_queues(): allocate both hardware
            // rings together, with the post ring immediately after the
            // 16-byte-aligned free ring. Keep subregions as views only; the
            // DMA allocator owns and releases hardwareQueuesRegion once.
            const size_t freeBytes = freeDepth * sizeof(uint32_t);
            const size_t postOffset = align16(freeBytes);
            if (!allocateRegion("reply free/post rings", postOffset + postBytes,
                                hardwareQueuesRegion)) return false;
            freeRegion = {hardwareQueuesRegion.cpuAddress,
                          hardwareQueuesRegion.deviceAddress, freeBytes};
            postRegion = {static_cast<uint8_t *>(hardwareQueuesRegion.cpuAddress) + postOffset,
                          hardwareQueuesRegion.deviceAddress + postOffset, postBytes};
            for (unsigned index = 0; index < requestCount; ++index) {
                auto &slot = slotRegions[index];
                if (!allocateRegion("chain buffer", kMPTChainBufferBytes, slot.chain) ||
                    !allocateRegion("sense buffer", kMPTSenseBufferBytes, slot.sense) ||
                    !allocateRegion("CONFIG buffer", kMPTConfigBufferBytes, slot.config)) return false;
            }
            auto *freeEntries = static_cast<uint32_t *>(freeRegion.cpuAddress);
            for (unsigned index = 0; index < freeDepth; ++index) {
                if (!allocateRegion("reply frame", replyStride, replyRegions[index])) return false;
                freeEntries[index] = OSSwapHostToLittleInt32(
                    static_cast<uint32_t>(replyRegions[index].deviceAddress));
            }
            requestBase = static_cast<uint8_t *>(requestRegion.cpuAddress);
            freeQueue = freeEntries;
            postQueue = static_cast<uint64_t *>(postRegion.cpuAddress);
            return true;
        }
    }

    bool allocateRegion(const char *name, size_t bytes, MPTDmaRegion &region) {
        if constexpr (!Dma::kSeparateRegions) return false;
        else {
            const int error = dma.allocateRegion(bytes, kDmaPageBytes, UINT32_MAX, region);
            if (!error && region.valid() && region.length >= bytes &&
                region.deviceAddress <= UINT32_MAX &&
                bytes - 1 <= UINT32_MAX - region.deviceAddress) return true;
            os_log(OS_LOG_DEFAULT, "H200 DMA: %{public}s (%zu bytes) failed, allocator result %d", name, bytes, error);
            return false;
        }
    }
    static bool rangeFits32Bits(const MPTDmaRegion &region) {
        return region.valid() && region.deviceAddress <= UINT32_MAX &&
               region.length - 1 <= UINT32_MAX - region.deviceAddress;
    }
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
