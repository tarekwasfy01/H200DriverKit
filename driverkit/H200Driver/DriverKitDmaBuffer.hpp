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
        mutable IOBufferMemoryDescriptor *syncMemory = nullptr;
        mutable IOAddressSegment syncRange{};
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
        // Create() allocates capacity but leaves the descriptor's valid length
        // at zero. PrepareForDMA requires a range inside that valid length.
        result = slot.memory->SetLength(bytes);
        if (result != kIOReturnSuccess) return failRegion(slot, result, -3);
        IOAddressSegment virtualRange{};
        result = slot.memory->GetAddressRange(&virtualRange);
        if (result != kIOReturnSuccess || !virtualRange.address || virtualRange.length < bytes)
            return failRegion(slot, result, -4);
        IODMACommandSpecification specification{};
        specification.maxAddressBits = 32;
        result = IODMACommand::Create(device_, kIODMACommandCreateNoOptions,
                                      &specification, &slot.command);
        if (result != kIOReturnSuccess) return failRegion(slot, result, -5);
        IOAddressSegment segments[32]{};
        uint32_t count = 32;
        uint64_t flags = 0;
        result = slot.command->PrepareForDMA(kIODMACommandPrepareForDMANoOptions,
            slot.memory, 0, bytes, &flags, &count, segments);
        if (result != kIOReturnSuccess) return failRegion(slot, result, -6);
        slot.prepared = true;
        const uint64_t address = count ? segments[0].address : 0;
        size_t covered = 0;
        if (!address || address % alignment || address > limit ||
            bytes - 1 > limit - address || count > 32)
            return failRegion(slot, kIOReturnNotAligned, -7);
        for (uint32_t index = 0; index < count; ++index) {
            if (segments[index].address != address + covered ||
                !segments[index].length || segments[index].length > bytes - covered)
                return failRegion(slot, kIOReturnNotAligned, -7);
            covered += segments[index].length;
        }
        if (covered != bytes) return failRegion(slot, kIOReturnUnderrun, -7);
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

    bool sync(const void *pointer, size_t length, bool toDevice) const {
        for (unsigned index = 0; index < regionCount_; ++index) {
            const auto &slot = regions_[index];
            if (!slot.region.contains(pointer, length)) continue;
            const size_t offset = reinterpret_cast<uintptr_t>(pointer) -
                reinterpret_cast<uintptr_t>(slot.region.cpuAddress);
            kern_return_t result = kIOReturnSuccess;
            if (toDevice) {
                result = slot.command->PerformOperation(
                    kIODMACommandPerformOperationOptionWrite,
                    offset, length, offset, slot.memory);
            } else {
                // Use a distinct destination descriptor for reads from the
                // DMA mapping. DriverKit's PerformOperation copies into its
                // data argument. Reading into the descriptor that backs the
                // mapping itself can leave the driver's CPU view stale when
                // the mapper uses separate backing pages.
                result = ensureSyncBuffer(slot);
                if (result == kIOReturnSuccess) {
                    result = slot.command->PerformOperation(
                        kIODMACommandPerformOperationOptionRead,
                        offset, length, 0, slot.syncMemory);
                    if (result == kIOReturnSuccess)
                        memcpy(static_cast<uint8_t *>(slot.region.cpuAddress) + offset,
                            reinterpret_cast<const void *>(slot.syncRange.address), length);
                }
            }
            if (result != kIOReturnSuccess)
                os_log(OS_LOG_DEFAULT, "H200 DMA sync failed: toDevice=%u offset=%zu bytes=%zu status=%x",
                    toDevice, offset, length, result);
            return result == kIOReturnSuccess;
        }
        return false;
    }

    // Compare the prepared DMA view with the CPU view before publishing a
    // queue. A device-specific DMA mapping may use different backing pages.
    bool validateQueueMapping(const MPTDmaRegion &region) const {
        const RegionStorage *storage = nullptr;
        for (unsigned index = 0; index < regionCount_; ++index) {
            if (regions_[index].region.cpuAddress == region.cpuAddress) {
                storage = &regions_[index];
                break;
            }
        }
        if (!storage || !storage->prepared || region.length != storage->region.length)
            return false;
        IOBufferMemoryDescriptor *snapshot = nullptr;
        auto result = IOBufferMemoryDescriptor::Create(kIOMemoryDirectionInOut,
            region.length, 0, &snapshot);
        if (result != kIOReturnSuccess) return false;
        result = snapshot->SetLength(region.length);
        IOAddressSegment view{};
        if (result == kIOReturnSuccess) result = snapshot->GetAddressRange(&view);
        bool matches = false;
        if (result == kIOReturnSuccess && view.address && view.length >= region.length) {
            result = storage->command->PerformOperation(
                kIODMACommandPerformOperationOptionRead, 0, region.length, 0, snapshot);
            if (result == kIOReturnSuccess)
                matches = memcmp(reinterpret_cast<const void *>(view.address),
                    region.cpuAddress, region.length) == 0;
        }
        snapshot->release();
        os_log(OS_LOG_DEFAULT, "H200 DMA validation: address=%08x bytes=%zu status=%x matches=%u",
            static_cast<uint32_t>(region.deviceAddress), region.length, result, matches);
        return matches;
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
        if (slot.syncMemory) slot.syncMemory->release();
        if (slot.memory) slot.memory->release();
        slot = {};
    }

    static kern_return_t ensureSyncBuffer(const RegionStorage &constSlot) {
        const auto &slot = constSlot;
        if (slot.syncMemory) return kIOReturnSuccess;
        kern_return_t result = IOBufferMemoryDescriptor::Create(
            kIOMemoryDirectionInOut, slot.region.length, 0, &slot.syncMemory);
        if (result != kIOReturnSuccess) return result;
        result = slot.syncMemory->SetLength(slot.region.length);
        if (result != kIOReturnSuccess) {
            slot.syncMemory->release();
            slot.syncMemory = nullptr;
            return result;
        }
        result = slot.syncMemory->GetAddressRange(&slot.syncRange);
        if (result != kIOReturnSuccess || !slot.syncRange.address ||
            slot.syncRange.length < slot.region.length) {
            slot.syncMemory->release();
            slot.syncMemory = nullptr;
            slot.syncRange = {};
            return result == kIOReturnSuccess ? kIOReturnUnderrun : result;
        }
        return kIOReturnSuccess;
    }

    IOService *device_;
    RegionStorage regions_[kMaximumRegions]{};
    unsigned regionCount_ = 0;
};
