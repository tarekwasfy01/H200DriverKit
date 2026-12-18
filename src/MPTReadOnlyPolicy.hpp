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

// The initial hardware diagnostic mode permits only data from the target.
// TEST UNIT READY has no data phase. Reject inconsistent requests before DMA.
inline bool MPTReadOnlyTransferAllowed(const uint8_t *cdb, size_t length,
                                       uint8_t direction, uint64_t bytes) {
    if (!MPTReadOnlyCDBAllowed(cdb, length)) return false;
    if (cdb[0] == 0x00) return direction == 0 && bytes == 0;
    if (!bytes) return direction == 0 || direction == 2;
    return direction == 2;
}

// Commands that can alter media or device configuration. These must never be
// submitted to the HBA in the initial read-only mode. Return DATA PROTECT for
// these commands so the SCSI stack can distinguish policy rejection from a
// transport failure and avoid retrying an operation the driver will not run.
inline bool MPTReadOnlyWriteCDB(const uint8_t *cdb, size_t length) {
    if (!cdb || !length) return false;
    switch (cdb[0]) {
        case 0x04: // FORMAT UNIT
        case 0x0A: // WRITE(6)
        case 0x15: // MODE SELECT(6)
        case 0x2A: // WRITE(10)
        case 0x2E: // WRITE AND VERIFY(10)
        case 0x41: // WRITE SAME(10)
        case 0x42: // UNMAP
        case 0x55: // MODE SELECT(10)
        case 0x8A: // WRITE(16)
        case 0x8E: // WRITE AND VERIFY(16)
        case 0x89: // COMPARE AND WRITE
        case 0x93: // WRITE SAME(16)
        case 0xAA: // WRITE(12)
        case 0xAE: // WRITE AND VERIFY(12)
            return true;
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
