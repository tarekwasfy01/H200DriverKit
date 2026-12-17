// SPDX-License-Identifier: BSD-2-Clause
#pragma once

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODMACommand.h>
#include <IOKit/IOLib.h>
#include <stdint.h>

// Small, deliberately restrictive DMA backend for MPI2 control structures.
// Map through IODMACommand (and the system IOMapper) because physical addresses
// are not necessarily bus addresses on a macOS host with an IOMMU.
class KextDmaBuffer {
public:
    static constexpr bool kSeparateRegions = false;
    KextDmaBuffer() = default;
    KextDmaBuffer(const KextDmaBuffer &) = delete;
    KextDmaBuffer &operator=(const KextDmaBuffer &) = delete;

    ~KextDmaBuffer() { release(); }

    int allocate(size_t bytes, size_t alignment, uint64_t addressLimit) {
        release();
        if (!bytes || !alignment || addressLimit != 0xFFFFFFFFULL) return -1;

        descriptor_ = new IOBufferMemoryDescriptor;
        if (!descriptor_ || !descriptor_->initWithPhysicalMask(
                nullptr,
                kIODirectionInOut | kIOMapInhibitCache,
                bytes, alignment, UINT64_MAX)) {
            release();
            return -2;
        }
        dmaCommand_ = IODMACommand::withSpecification(
            kIODMACommandOutputHost64, 32, bytes, IODMACommand::kMapped,
            bytes, static_cast<UInt32>(alignment));
        if (!dmaCommand_) {
            release();
            return -3;
        }
        if (dmaCommand_->setMemoryDescriptor(descriptor_, true) != kIOReturnSuccess) {
            release();
            return -4;
        }
        mapped_ = true;

        IODMACommand::Segment64 segment{};
        UInt64 offset = 0;
        UInt32 segmentCount = 1;
        const IOReturn segmentResult = dmaCommand_->gen64IOVMSegments(
            &offset, &segment, &segmentCount);
        const bool mappedAll = segmentResult == kIOReturnSuccess ||
            (segmentResult == kIOReturnOverrun && offset == bytes);
        if (!mappedAll || segmentCount != 1 || offset != bytes ||
            segment.fLength < bytes || !segment.fIOVMAddr ||
            segment.fIOVMAddr > addressLimit ||
            bytes - 1 > addressLimit - segment.fIOVMAddr) {
            release();
            return -5;
        }
        virtual_ = static_cast<uint8_t *>(descriptor_->getBytesNoCopy());
        physical_ = segment.fIOVMAddr;
        length_ = bytes;
        if (!virtual_) {
            release();
            return -6;
        }
        bzero(virtual_, length_);
        return 0;
    }

    void release() {
        if (descriptor_) {
            if (dmaCommand_) {
                if (mapped_ && dmaCommand_->clearMemoryDescriptor(true) !=
                                   kIOReturnSuccess) {
                    abandonForSafety();
                    return;
                }
                dmaCommand_->release();
            }
            descriptor_->release();
        }
        else if (dmaCommand_) dmaCommand_->release();
        dmaCommand_ = nullptr;
        descriptor_ = nullptr;
        virtual_ = nullptr;
        physical_ = 0;
        length_ = 0;
        mapped_ = false;
    }

    // Deliberately pin/leak the prepared descriptor if firmware may still DMA.
    // This is a last-resort safety path: freeing these pages would permit DMA
    // into memory subsequently reused by the kernel.
    void abandonForSafety() {
        descriptor_ = nullptr;
        dmaCommand_ = nullptr;
        virtual_ = nullptr;
        physical_ = 0;
        length_ = 0;
        mapped_ = false;
    }

    void *virtualAddress() const { return virtual_; }
    uint64_t busAddress(const void *pointer) const {
        const auto *bytePointer = static_cast<const uint8_t *>(pointer);
        if (!virtual_ || bytePointer < virtual_ ||
            static_cast<size_t>(bytePointer - virtual_) > length_) return 0;
        return physical_ + static_cast<size_t>(bytePointer - virtual_);
    }
    uint64_t highAddress() const { return physical_ >> 32; }
    size_t length() const { return length_; }

private:
    IOBufferMemoryDescriptor *descriptor_ = nullptr;
    IODMACommand *dmaCommand_ = nullptr;
    uint8_t *virtual_ = nullptr;
    uint64_t physical_ = 0;
    size_t length_ = 0;
    bool mapped_ = false;
};
