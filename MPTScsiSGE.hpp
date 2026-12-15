// SPDX-License-Identifier: BSD-2-Clause
#pragma once

#include <stdint.h>
#include <libkern/OSByteOrder.h>
#include "vendor/mpi2/mpi2_type.h"
#include "vendor/mpi2/mpi2.h"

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
