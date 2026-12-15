// SPDX-License-Identifier: BSD-2-Clause
#pragma once
#include <DriverKit/IOBufferMemoryDescriptor.h>
#include <DriverKit/IODMACommand.h>
#include <DriverKit/IOService.h>
#include <DriverKit/IOReturn.h>
#include <stdint.h>
#include <string.h>

// DMA mappings are created for the PCI device, never from virtual addresses.
// MPI queue memory must fit in one contiguous 32-bit device address range.
class DriverKitDmaBuffer {
public:
    explicit DriverKitDmaBuffer(IOService *device) : device_(device) {}
    DriverKitDmaBuffer(const DriverKitDmaBuffer &) = delete;
    DriverKitDmaBuffer &operator=(const DriverKitDmaBuffer &) = delete;
    ~DriverKitDmaBuffer() { release(); }

    int allocate(size_t bytes, size_t alignment, uint64_t limit) {
        release();
        if (!device_ || !bytes || !alignment || limit > UINT32_MAX) return -1;
        if (IOBufferMemoryDescriptor::Create(kIOMemoryDirectionInOut, bytes, alignment,
                &memory_) != kIOReturnSuccess) return -2;
        if (memory_->SetLength(bytes) != kIOReturnSuccess) { release(); return -3; }
        IOAddressSegment virtualRange{};
        if (memory_->GetAddressRange(&virtualRange) != kIOReturnSuccess ||
            !virtualRange.address || virtualRange.length < bytes) { release(); return -4; }
        IODMACommandSpecification specification{};
        specification.maxAddressBits = 32;
        if (IODMACommand::Create(device_, kIODMACommandCreateNoOptions, &specification,
                &command_) != kIOReturnSuccess) { release(); return -5; }
        IOAddressSegment segments[32]{};
        uint32_t count = 32;
        uint64_t flags = 0;
        if (command_->PrepareForDMA(kIODMACommandPrepareForDMANoOptions, memory_, 0, bytes,
                &flags, &count, segments) != kIOReturnSuccess) { release(); return -6; }
        prepared_ = true;
        if (count != 1 || segments[0].length < bytes || !segments[0].address ||
            segments[0].address > limit || bytes - 1 > limit - segments[0].address) {
            release(); return -7;
        }
        address_ = reinterpret_cast<uint8_t *>(virtualRange.address);
        bus_ = segments[0].address;
        length_ = bytes;
        memset(address_, 0, bytes);
        return 0;
    }
    void release() {
        if (prepared_ && command_->CompleteDMA(kIODMACommandCompleteDMANoOptions) != kIOReturnSuccess) {
            abandonForSafety();
            return;
        }
        if (command_) command_->release();
        if (memory_) memory_->release();
        command_ = nullptr;
        memory_ = nullptr;
        prepared_ = false;
        address_ = nullptr;
        bus_ = 0;
        length_ = 0;
    }
    // Call when firmware may still access the mapping after a failed reset.
    void abandonForSafety() {
        command_ = nullptr;
        memory_ = nullptr;
        prepared_ = false;
        address_ = nullptr;
        bus_ = 0;
        length_ = 0;
    }
    void *virtualAddress() const { return address_; }
    uint64_t busAddress(const void *pointer) const {
        if (!address_ || !pointer) return 0;
        auto p = reinterpret_cast<uintptr_t>(pointer);
        auto base = reinterpret_cast<uintptr_t>(address_);
        return p >= base && p - base < length_ ? bus_ + (p - base) : 0;
    }
    uint64_t highAddress() const { return bus_ >> 32; }
    size_t length() const { return length_; }
private:
    IOService *device_;
    IOBufferMemoryDescriptor *memory_ = nullptr;
    IODMACommand *command_ = nullptr;
    bool prepared_ = false;
    uint8_t *address_ = nullptr;
    uint64_t bus_ = 0;
    size_t length_ = 0;
};
