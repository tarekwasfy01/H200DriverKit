// SPDX-License-Identifier: BSD-2-Clause
#pragma once

#include <stddef.h>
#include <string.h>
#include "SASDeviceDiscovery.hpp"

struct SASDeviceList {
    SASDeviceRecord records[kSASMaximumTargets]{};
    unsigned count = 0;

    bool append(const SASDeviceRecord &record) {
        if (count >= kSASMaximumTargets || !record.eligibleSCSITarget() ||
            !record.sasAddress)
            return false;
        records[count++] = record;
        return true;
    }
};

// Keep a discovered device on its previous SCSI target ID by SAS address.
// New devices receive the lowest unused target ID; ID 0 remains the initiator.
class SASDeviceTargetMap {
public:
    static bool rebuild(const SASDeviceRecord current[128],
                        const SASDeviceList &discovered,
                        SASDeviceRecord output[128], const bool *retiredOrUsed = nullptr) {
        if (!current || !output || discovered.count > kSASMaximumTargets) return false;
        memset(output, 0, sizeof(SASDeviceRecord) * 128);
        bool assigned[128]{};

        for (unsigned index = 0; index < discovered.count; ++index) {
            const auto &record = discovered.records[index];
            if (!record.eligibleSCSITarget() || !record.sasAddress) return false;
            for (unsigned prior = 0; prior < index; ++prior) {
                if (discovered.records[prior].sasAddress == record.sasAddress)
                    return false;
            }
            for (unsigned target = kSASFirstTargetIdentifier;
                 target <= kSASHighestTargetIdentifier; ++target) {
                if (current[target].eligibleSCSITarget() &&
                    current[target].sasAddress == record.sasAddress) {
                    output[target] = record;
                    assigned[index] = true;
                    break;
                }
            }
        }

        for (unsigned index = 0; index < discovered.count; ++index) {
            if (assigned[index]) continue;
            unsigned target = kSASFirstTargetIdentifier;
            while (target <= kSASHighestTargetIdentifier &&
                   (output[target].eligibleSCSITarget() ||
                    (retiredOrUsed && retiredOrUsed[target]))) ++target;
            if (target > kSASHighestTargetIdentifier) return false;
            output[target] = discovered.records[index];
        }
        return true;
    }

    static unsigned highWaterMark(const SASDeviceRecord records[128]) {
        for (unsigned target = kSASHighestTargetIdentifier;
             target >= kSASFirstTargetIdentifier; --target) {
            if (records[target].eligibleSCSITarget()) return target + 1;
        }
        return kSASFirstTargetIdentifier;
    }
};
