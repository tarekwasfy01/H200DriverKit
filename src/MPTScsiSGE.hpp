// SPDX-License-Identifier: BSD-2-Clause
#pragma once

#include <stdint.h>
#include <libkern/OSByteOrder.h>
#include "vendor/mpi2/mpi2_type.h"
#include "vendor/mpi2/mpi2.h"

// Conservative first-hardware-test limits. A DriverKit SCSI task arrives as
// one contiguous DMA range; split it into smaller MPI SGEs to avoid relying on
// large single-command DMA behavior across different IOC firmware revisions.
static constexpr uint64_t kMPT2MaximumSCSITransferBytes = 512ULL * 1024ULL;
static constexpr uint64_t kMPT2MaximumSGLSegmentBytes = 64ULL * 1024ULL;
static constexpr uint32_t kMPT2MaximumSGLSegments = static_cast<uint32_t>(
    (kMPT2MaximumSCSITransferBytes + kMPT2MaximumSGLSegmentBytes - 1) /
    kMPT2MaximumSGLSegmentBytes);

struct MPTScsiDmaSegment {
    uint64_t fIOVMAddr = 0;
    uint64_t fLength = 0;
};

inline bool MPTSplitContiguousSCSIDMA(uint64_t address, uint64_t length,
                                      MPTScsiDmaSegment *segments,
                                      uint32_t capacity, uint32_t &count) {
    count = 0;
    if (!length) return true;
    if (!address || !segments || length > kMPT2MaximumSCSITransferBytes ||
        address > UINT64_MAX - length) return false;
    const uint64_t needed = (length + kMPT2MaximumSGLSegmentBytes - 1) /
                            kMPT2MaximumSGLSegmentBytes;
    if (needed > capacity || needed > kMPT2MaximumSGLSegments) return false;
    uint64_t offset = 0;
    while (offset < length) {
        const uint64_t chunk = length - offset < kMPT2MaximumSGLSegmentBytes
            ? length - offset : kMPT2MaximumSGLSegmentBytes;
        segments[count++] = {address + offset, chunk};
        offset += chunk;
    }
    return true;
}

class MPTScsiSGE {
public:
    template <typename Segment>
    static bool encodeSimple64(const Segment &segment, uint8_t taskDirection,
                               bool final, MPI2_SGE_SIMPLE_UNION &sge) {
        return encodeSimple64(segment.fIOVMAddr, segment.fLength,
                              taskDirection, final, sge);
    }

    static bool encodeSimple64(uint64_t address, uint64_t length,
                               uint8_t taskDirection, bool final,
                               MPI2_SGE_SIMPLE_UNION &sge) {
        if (!length || length > MPI2_SGE_LENGTH_MASK ||
            address > UINT64_MAX - length ||
            (taskDirection != 1 && taskDirection != 2)) return false;
        uint32_t flags = MPI2_SGE_FLAGS_SIMPLE_ELEMENT |
                         MPI2_SGE_FLAGS_64_BIT_ADDRESSING;
        if (taskDirection == 2) flags |= MPI2_SGE_FLAGS_IOC_TO_HOST;
        else flags |= MPI2_SGE_FLAGS_HOST_TO_IOC;
        if (final) flags |= MPI2_SGE_FLAGS_LAST_ELEMENT |
                            MPI2_SGE_FLAGS_END_OF_BUFFER |
                            MPI2_SGE_FLAGS_END_OF_LIST;
        sge.FlagsLength = OSSwapHostToLittleInt32(
            (flags << MPI2_SGE_FLAGS_SHIFT) |
            static_cast<uint32_t>(length & MPI2_SGE_LENGTH_MASK));
        sge.u.Address64.Low = OSSwapHostToLittleInt32(static_cast<uint32_t>(address));
        sge.u.Address64.High = OSSwapHostToLittleInt32(
            static_cast<uint32_t>(address >> 32));
        return true;
    }

    static void encodeNullSimple64(uint8_t taskDirection,
                                   MPI2_SGE_SIMPLE_UNION &sge) {
        uint32_t flags = MPI2_SGE_FLAGS_SIMPLE_ELEMENT |
                         MPI2_SGE_FLAGS_LAST_ELEMENT |
                         MPI2_SGE_FLAGS_END_OF_BUFFER |
                         MPI2_SGE_FLAGS_END_OF_LIST |
                         MPI2_SGE_FLAGS_64_BIT_ADDRESSING;
        if (taskDirection == 2) flags |= MPI2_SGE_FLAGS_IOC_TO_HOST;
        else flags |= MPI2_SGE_FLAGS_HOST_TO_IOC;
        sge.FlagsLength = OSSwapHostToLittleInt32(flags << MPI2_SGE_FLAGS_SHIFT);
        sge.u.Address64.Low = 0;
        sge.u.Address64.High = 0;
    }
};
