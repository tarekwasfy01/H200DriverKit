// SPDX-License-Identifier: BSD-2-Clause
#pragma once

#include <stddef.h>
#include <stdint.h>

// Fail-closed allowlist for a first hardware run with valuable disks attached.
// Unknown, vendor-specific, and all modifying commands are rejected.
inline bool MPTReadOnlyCDBAllowed(const uint8_t *cdb, size_t length) {
    if (!cdb || !length) return false;
    const uint8_t opcode = cdb[0];
    switch (opcode) {
        case 0x00: // TEST UNIT READY
        case 0x03: // REQUEST SENSE
        case 0x08: // READ(6)
        case 0x12: // INQUIRY
        case 0x1A: // MODE SENSE(6)
            return length == 6;
        case 0x23: // READ FORMAT CAPACITIES
        case 0x25: // READ CAPACITY(10)
        case 0x28: // READ(10)
        case 0x4D: // LOG SENSE
        case 0x5A: // MODE SENSE(10)
            return length == 10;
        case 0x88: // READ(16)
        case 0x9E: // SERVICE ACTION IN(16), READ CAPACITY(16) only
            return length == 16 && (opcode != 0x9E || (cdb[1] & 0x1F) == 0x10);
        case 0xA0: // REPORT LUNS
        case 0xA8: // READ(12)
            return length == 12;
        default:
            return false;
    }
}

inline bool MPTReadOnlyPolicyAllowsTargetCDB(
    const uint8_t *cdb, size_t length, uint8_t targetID,
    uint8_t writableTestTargetID) {
    if (MPTReadOnlyCDBAllowed(cdb, length)) return true;
    return targetID != 0 && targetID == writableTestTargetID;
}
