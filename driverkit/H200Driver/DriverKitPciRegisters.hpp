// SPDX-License-Identifier: BSD-2-Clause
#pragma once
#include <PCIDriverKit/IOPCIDevice.h>
#include <DriverKit/IOLib.h>
#include <stdint.h>
#include "MPTRegisterWindow.hpp"

// The caller owns an exclusive Open() session for the entire lifetime.
// BAR1 is the SAS2008 register aperture. MemoryRead32 returns host order.
class DriverKitPciRegisters {
public:
    bool attach(IOPCIDevice *device) {
        if (!device) return false;
        uint8_t index = 0, type = 0;
        uint64_t size = 0;
        if (device->GetBARInfo(kPCIMemoryRangeBAR1, &index, &size, &type) != kIOReturnSuccess ||
            !MPTRegisterWindowFits(size) || (type & kPCIBARTypeIO)) return false;
        device_ = device;
        index_ = index;
        size_ = size;
        return true;
    }
    void detach() { device_ = nullptr; size_ = 0; }
    uint32_t read(uint32_t offset) const {
        if (!device_ || (offset & 3) || offset > size_ || size_ - offset < 4) return UINT32_MAX;
        uint32_t value = UINT32_MAX;
        device_->MemoryRead32(index_, offset, &value);
        return value;
    }
    void write(uint32_t offset, uint32_t value) {
        if (device_ && !(offset & 3) && offset <= size_ && size_ - offset >= 4)
            device_->MemoryWrite32(index_, offset, value);
    }
    void pauseOneMillisecond() { IOSleep(1); }
private:
    IOPCIDevice *device_ = nullptr;
    uint64_t size_ = 0;
    uint8_t index_ = 0;
};
