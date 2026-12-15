// SPDX-License-Identifier: BSD-2-Clause
#pragma once

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <libkern/OSByteOrder.h>
#include "MPTConfigResult.hpp"
#include "vendor/mpi2/mpi2_type.h"
#include "vendor/mpi2/mpi2.h"
#include "vendor/mpi2/mpi2_cnfg.h"
#include "vendor/mpi2/mpi2_sas.h"

// Target zero is reported as the SAS initiator ID to IOSCSIParallelFamily
// and its CreateTargetForID implementation rejects creating a device there.
static constexpr uint8_t kSASInitiatorIdentifier = 0;
static constexpr uint8_t kSASFirstTargetIdentifier = 1;
static constexpr uint8_t kSASHighestTargetIdentifier = 127;
static constexpr unsigned kSASMaximumTargets =
    kSASHighestTargetIdentifier - kSASFirstTargetIdentifier + 1;
static constexpr unsigned kSASMaximumConfigPages = 4096;

struct SASDeviceRecord {
    uint16_t handle;
    uint64_t sasAddress;
    uint32_t deviceInfo;
    uint8_t phyNumber;
    uint8_t accessStatus;
    uint8_t physicalPort;
    uint16_t flags;
    uint16_t parentHandle;
    uint64_t deviceName;
    bool endDevice;
    bool sataDevice;
    bool present;

    bool eligibleSCSITarget() const {
        return handle != 0 && endDevice && present &&
               accessStatus == MPI2_SAS_DEVICE0_ASTATUS_NO_ERRORS;
    }
};

// Enumerates SAS Device Page 0 by asking MPI for the next device handle.
// Transport owns the request/reply handshake and the DMA page buffer.
template <typename Transport>
class SASDeviceDiscovery {
public:
    explicit SASDeviceDiscovery(Transport &transport) : transport(transport) {}

    template <typename Consumer>
    bool enumerate(Consumer consume,
                   unsigned maximumPages = kSASMaximumConfigPages) {
        if (!maximumPages || maximumPages > kSASMaximumConfigPages) return false;
        pagesVisited_ = 0;
        uint32_t pageAddress = MPI2_SAS_DEVICE_PGAD_FORM_GET_NEXT_HANDLE | 0xFFFFU;
        uint16_t previousHandle = 0;
        for (unsigned index = 0; index < maximumPages; ++index) {
            pagesVisited_ = index + 1;
            MPI2_CONFIG_PAGE_SAS_DEV_0 page{};
            const auto pageResult = transport.readExtendedPageResult(
                MPI2_CONFIG_EXTPAGETYPE_SAS_DEVICE, MPI2_SASDEVICE0_PAGEVERSION,
                pageAddress, &page, sizeof(page));
            if (pageResult == MPTConfigPageResult::endOfEnumeration) return true;
            if (pageResult != MPTConfigPageResult::success) return false;
            const uint16_t handle = OSSwapLittleToHostInt16(page.DevHandle);
            if (handle == 0) {
                return true;
            }
            if (previousHandle && handle <= previousHandle) return false;
            previousHandle = handle;
            SASDeviceRecord record{};
            record.handle = handle;
            record.sasAddress = (static_cast<uint64_t>(
                OSSwapLittleToHostInt32(page.SASAddress.High)) << 32) |
                OSSwapLittleToHostInt32(page.SASAddress.Low);
            record.deviceInfo = OSSwapLittleToHostInt32(page.DeviceInfo);
            record.phyNumber = page.PhyNum;
            record.accessStatus = page.AccessStatus;
            record.physicalPort = page.PhysicalPort;
            record.flags = OSSwapLittleToHostInt16(page.Flags);
            record.parentHandle = OSSwapLittleToHostInt16(page.ParentDevHandle);
            record.deviceName = (static_cast<uint64_t>(
                OSSwapLittleToHostInt32(page.DeviceName.High)) << 32) |
                OSSwapLittleToHostInt32(page.DeviceName.Low);
            record.endDevice = (record.deviceInfo & MPI2_SAS_DEVICE_INFO_END_DEVICE) != 0;
            record.sataDevice = (record.deviceInfo & MPI2_SAS_DEVICE_INFO_SATA_DEVICE) != 0;
            record.present = (record.flags & MPI2_SAS_DEVICE0_FLAGS_DEVICE_PRESENT) != 0;
            // Only publish devices that can actually receive SCSI commands.
            // The controller assigns target IDs by this compact enumeration;
            // retaining expanders/absent devices would make target ID != array index.
            if (!record.eligibleSCSITarget()) {
                pageAddress = MPI2_SAS_DEVICE_PGAD_FORM_GET_NEXT_HANDLE | handle;
                continue;
            }
            if (!consume(record)) {
                return false;
            }
            pageAddress = MPI2_SAS_DEVICE_PGAD_FORM_GET_NEXT_HANDLE | handle;
        }
        return false;
    }

    unsigned pagesVisited() const { return pagesVisited_; }

private:
    Transport &transport;
    unsigned pagesVisited_ = 0;
};
