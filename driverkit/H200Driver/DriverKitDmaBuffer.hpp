// SPDX-License-Identifier: BSD-2-Clause
#pragma once
#include <DriverKit/IOBufferMemoryDescriptor.h>
#include <DriverKit/IODMACommand.h>
#include <DriverKit/IOService.h>
#include <DriverKit/IOReturn.h>
#include <os/log.h>
#include <stdint.h>
#include <string.h>
#include "MPTDmaRegion.hpp"

// DMA mappings are created for the PCI device, never from virtual addresses.
// Each MPI region must fit in a contiguous 32-bit device address range.
class DriverKitDmaBuffer {
    struct RegionStorage {
        IOBufferMemoryDescriptor *memory = nullptr;
        IODMACommand *command = nullptr;
        bool prepared = false;
        MPTDmaRegion region{};
    };
    static constexpr unsigned kMaximumRegions = 512;
public:
    static constexpr bool kSeparateRegions = true;
    explicit DriverKitDmaBuffer(IOService *device) : device_(device) {}
    DriverKitDmaBuffer(const DriverKitDmaBuffer &) = delete;
    DriverKitDmaBuffer &operator=(const DriverKitDmaBuffer &) = delete;
    ~DriverKitDmaBuffer() { release(); }

    int allocateRegion(size_t bytes, size_t alignment, uint64_t limit,
                       MPTDmaRegion &resultRegion) {
        resultRegion = {};
        if (!device_ || !bytes || !alignment || limit > UINT32_MAX ||
            regionCount_ == kMaximumRegions) return -1;
        auto &slot = regions_[regionCount_];
        kern_return_t result = IOBufferMemoryDescriptor::Create(
            kIOMemoryDirectionInOut, bytes, alignment, &slot.memory);
        if (result != kIOReturnSuccess) return failRegion(slot, result, -2);
        IOAddressSegment virtualRange{};
        result = slot.memory->GetAddressRange(&virtualRange);
        if (result != kIOReturnSuccess || !virtualRange.address || virtualRange.length < bytes)
            return failRegion(slot, result, -3);
        IODMACommandSpecification specification{};
        specification.maxAddressBits = 32;
        result = IODMACommand::Create(device_, kIODMACommandCreateNoOptions,
                                      &specification, &slot.command);
        if (result != kIOReturnSuccess) return failRegion(slot, result, -4);
        IOAddressSegment segments[32]{};
        uint32_t count = 32;
        uint64_t flags = 0;
        result = slot.command->PrepareForDMA(kIODMACommandPrepareForDMANoOptions,
            slot.memory, 0, bytes, &flags, &count, segments);
        if (result != kIOReturnSuccess) return failRegion(slot, result, -5);
        slot.prepared = true;
        const uint64_t address = count ? segments[0].address : 0;
        size_t covered = 0;
        if (!address || address % alignment || address > limit ||
            bytes - 1 > limit - address || count > 32)
            return failRegion(slot, kIOReturnNotAligned, -6);
        for (uint32_t index = 0; index < count; ++index) {
            if (segments[index].address != address + covered ||
                !segments[index].length || segments[index].length > bytes - covered)
                return failRegion(slot, kIOReturnNotAligned, -6);
            covered += segments[index].length;
        }
        if (covered != bytes) return failRegion(slot, kIOReturnUnderrun, -6);
        slot.region = {reinterpret_cast<void *>(virtualRange.address), address, bytes};
        memset(slot.region.cpuAddress, 0, bytes);
        resultRegion = slot.region;
        ++regionCount_;
        return 0;
    }

    void release() {
        for (unsigned index = 0; index < regionCount_; ++index) {
            auto &slot = regions_[index];
            clearRegion(slot);
        }
        regionCount_ = 0;
    }

    // Drop bookkeeping without releasing mappings if IOC reset failed.
    void abandonForSafety() {
        for (unsigned index = 0; index < regionCount_; ++index) regions_[index] = {};
        regionCount_ = 0;
    }

private:
    int failRegion(RegionStorage &slot, kern_return_t result, int error) {
        os_log(OS_LOG_DEFAULT, "H200 DMA region: allocation failed status=0x%x", result);
        clearRegion(slot);
        return error;
    }

    static void clearRegion(RegionStorage &slot) {
        if (slot.prepared && slot.command->CompleteDMA(kIODMACommandCompleteDMANoOptions) != kIOReturnSuccess) {
            os_log(OS_LOG_DEFAULT, "H200 DMA: CompleteDMA failed; retaining the mapping");
            slot = {};
            return;
        }
        if (slot.command) slot.command->release();
        if (slot.memory) slot.memory->release();
        slot = {};
    }

    IOService *device_;
    RegionStorage regions_[kMaximumRegions]{};
    unsigned regionCount_ = 0;
};
