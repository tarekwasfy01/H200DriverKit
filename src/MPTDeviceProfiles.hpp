// SPDX-License-Identifier: BSD-2-Clause
#pragma once

#include <stddef.h>
#include <stdint.h>

enum class MPT2ControllerFamily : uint8_t {
    sas2004,
    sas2008,
    sas2108,
    sas2116,
    sas2208,
    sas2308
};

struct MPT2ControllerProfile {
    uint16_t vendorID;
    uint16_t deviceID;
    MPT2ControllerFamily family;
    const char *name;
};

static constexpr uint16_t kMPT2LSIVendorID = 0x1000;

// Device IDs from FreeBSD sys/dev/mps/mps_pci.c. The FreeBSD mps backend
// treats these as the shared Fusion-MPT 2 controller family. SSS6200 is
// intentionally excluded because it is not a SAS HBA.
static constexpr MPT2ControllerProfile kMPT2ControllerProfiles[] = {
    {kMPT2LSIVendorID, 0x0070, MPT2ControllerFamily::sas2004, "SAS2004"},
    {kMPT2LSIVendorID, 0x0072, MPT2ControllerFamily::sas2008, "SAS2008"},
    {kMPT2LSIVendorID, 0x0074, MPT2ControllerFamily::sas2108, "SAS2108"},
    {kMPT2LSIVendorID, 0x0076, MPT2ControllerFamily::sas2108, "SAS2108"},
    {kMPT2LSIVendorID, 0x0077, MPT2ControllerFamily::sas2108, "SAS2108"},
    {kMPT2LSIVendorID, 0x0064, MPT2ControllerFamily::sas2116, "SAS2116"},
    {kMPT2LSIVendorID, 0x0065, MPT2ControllerFamily::sas2116, "SAS2116"},
    {kMPT2LSIVendorID, 0x0080, MPT2ControllerFamily::sas2208, "SAS2208"},
    {kMPT2LSIVendorID, 0x0081, MPT2ControllerFamily::sas2208, "SAS2208"},
    {kMPT2LSIVendorID, 0x0082, MPT2ControllerFamily::sas2208, "SAS2208"},
    {kMPT2LSIVendorID, 0x0083, MPT2ControllerFamily::sas2208, "SAS2208"},
    {kMPT2LSIVendorID, 0x0084, MPT2ControllerFamily::sas2208, "SAS2208"},
    {kMPT2LSIVendorID, 0x0085, MPT2ControllerFamily::sas2208, "SAS2208"},
    {kMPT2LSIVendorID, 0x0086, MPT2ControllerFamily::sas2308, "SAS2308"},
    {kMPT2LSIVendorID, 0x0087, MPT2ControllerFamily::sas2308, "SAS2308"},
    {kMPT2LSIVendorID, 0x006e, MPT2ControllerFamily::sas2308, "SAS2308"}
};

static constexpr size_t kMPT2ControllerProfileCount =
    sizeof(kMPT2ControllerProfiles) / sizeof(kMPT2ControllerProfiles[0]);

inline const MPT2ControllerProfile *MPT2ProfileForPCIIdentity(uint32_t identity) {
    const uint16_t vendorID = static_cast<uint16_t>(identity & 0xffffU);
    const uint16_t deviceID = static_cast<uint16_t>((identity >> 16) & 0xffffU);
    for (size_t i = 0; i < kMPT2ControllerProfileCount; ++i) {
        const auto &profile = kMPT2ControllerProfiles[i];
        if (profile.vendorID == vendorID && profile.deviceID == deviceID)
            return &profile;
    }
    return nullptr;
}
