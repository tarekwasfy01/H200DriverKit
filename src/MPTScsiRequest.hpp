// SPDX-License-Identifier: BSD-2-Clause
#pragma once

#include <libkern/OSByteOrder.h>
#include <stdint.h>
#include <string.h>

#include "vendor/mpi2/mpi2_type.h"
#include "vendor/mpi2/mpi2.h"
#include "vendor/mpi2/mpi2_init.h"
#include "MPTScsiSGE.hpp"

// Values mirror the Apple SCSITask.h ABI consumed by H200Probe.cpp.
enum class MPTScsiDataDirection : uint8_t { noData = 0, fromInitiator = 1, fromTarget = 2 };
enum class MPTScsiTaskAttribute : uint8_t { simple = 0, ordered = 1, headOfQueue = 2, aca = 3 };

enum class ScsiRequestBuildResult : uint8_t {
    success,
    invalidArgument,
    unsupportedScatterGather
};

// Request encoder. Multiple task segments are placed in the per-SMID DMA chain
// buffer; the caller must keep that buffer reserved until task completion.
class MPTScsiRequestBuilder {
public:
    template <typename Segment>
    static ScsiRequestBuildResult build(
        MPI2_SCSI_IO_REQUEST &request,
        uint16_t deviceHandle,
        const uint8_t *cdb,
        uint8_t cdbLength,
        const uint8_t lun[8],
        uint8_t taskAttribute,
        uint8_t dataDirection,
        uint64_t dataLength,
        uint32_t senseBufferAddress,
        uint8_t senseBufferLength,
        const Segment *segments,
        uint32_t segmentCount,
        void *chainBuffer,
        uint64_t chainBufferAddress,
        size_t chainBufferBytes) {
        if (!deviceHandle || !cdb || !lun || !cdbLength || cdbLength > 32 ||
            dataLength > UINT32_MAX ||
            (segmentCount && !segments)) {
            return ScsiRequestBuildResult::invalidArgument;
        }
        if ((dataDirection == 0 &&
             (dataLength || segmentCount)) ||
            (dataDirection != 0 &&
             (!dataLength || !segmentCount))) {
            return ScsiRequestBuildResult::invalidArgument;
        }
        uint64_t mappedLength = 0;
        for (uint32_t index = 0; index < segmentCount; ++index) {
            if (!segments[index].fLength ||
                segments[index].fLength > MPI2_SGE_LENGTH_MASK ||
                segments[index].fIOVMAddr > UINT64_MAX - segments[index].fLength ||
                mappedLength > UINT64_MAX - segments[index].fLength) {
                return ScsiRequestBuildResult::invalidArgument;
            }
            mappedLength += segments[index].fLength;
        }
        if (mappedLength != dataLength) return ScsiRequestBuildResult::invalidArgument;
        const size_t chainBytes = segmentCount > 1
            ? static_cast<size_t>(segmentCount) * sizeof(MPI2_SGE_SIMPLE64) : 0;
        if (segmentCount > 1 && (!chainBuffer || !chainBufferAddress ||
            chainBytes > chainBufferBytes || chainBytes > UINT16_MAX)) {
            return ScsiRequestBuildResult::unsupportedScatterGather;
        }
        if (senseBufferAddress == 0 || senseBufferLength == 0) {
            return ScsiRequestBuildResult::invalidArgument;
        }

        uint32_t control = 0;
        switch (dataDirection) {
            case static_cast<uint8_t>(MPTScsiDataDirection::noData):
                control |= MPI2_SCSIIO_CONTROL_NODATATRANSFER;
                break;
            case static_cast<uint8_t>(MPTScsiDataDirection::fromInitiator):
                control |= MPI2_SCSIIO_CONTROL_WRITE;
                break;
            case static_cast<uint8_t>(MPTScsiDataDirection::fromTarget):
                control |= MPI2_SCSIIO_CONTROL_READ;
                break;
            default:
                return ScsiRequestBuildResult::invalidArgument;
        }

        switch (taskAttribute) {
            case static_cast<uint8_t>(MPTScsiTaskAttribute::simple):
                control |= MPI2_SCSIIO_CONTROL_SIMPLEQ;
                break;
            case static_cast<uint8_t>(MPTScsiTaskAttribute::ordered):
                control |= MPI2_SCSIIO_CONTROL_ORDEREDQ;
                break;
            case static_cast<uint8_t>(MPTScsiTaskAttribute::headOfQueue):
                control |= MPI2_SCSIIO_CONTROL_HEADOFQ;
                break;
            case static_cast<uint8_t>(MPTScsiTaskAttribute::aca):
                control |= MPI2_SCSIIO_CONTROL_ACAQ;
                break;
            default:
                return ScsiRequestBuildResult::invalidArgument;
        }

        memset(&request, 0, sizeof(request));
        request.DevHandle = OSSwapHostToLittleInt16(deviceHandle);
        request.Function = MPI2_FUNCTION_SCSI_IO_REQUEST;
        request.SenseBufferLowAddress = OSSwapHostToLittleInt32(senseBufferAddress);
        request.SenseBufferLength = senseBufferLength;
        request.SGLOffset0 = 24; // request byte offset 0x60, in 32-bit words
        request.DataLength = OSSwapHostToLittleInt32(static_cast<uint32_t>(dataLength));
        request.IoFlags = OSSwapHostToLittleInt16(cdbLength);
        if (cdbLength > 16) {
            const uint32_t extraWords = (cdbLength - 16U + 3U) / 4U;
            control |= (extraWords << MPI2_SCSIIO_CONTROL_ADDCDBLEN_SHIFT) &
                       MPI2_SCSIIO_CONTROL_ADDCDBLEN_MASK;
        }
        request.Control = OSSwapHostToLittleInt32(control);
        memcpy(request.LUN, lun, sizeof(request.LUN));
        memcpy(request.CDB.CDB32, cdb, cdbLength);

        if (segmentCount == 1) {
            if (!MPTScsiSGE::encodeSimple64(segments[0], dataDirection, true,
                                            request.SGL.MpiSimple)) {
                memset(&request, 0, sizeof(request));
                return ScsiRequestBuildResult::invalidArgument;
            }
        } else if (segmentCount > 1) {
            // ChainOffset is the first chain element's offset in 32-bit words.
            // This encoder places that element directly at SGLOffset0.
            request.ChainOffset = request.SGLOffset0;
            static_assert(sizeof(MPI2_SGE_SIMPLE_UNION) == sizeof(MPI2_SGE_SIMPLE64),
                          "MPI2 simple SGE layout mismatch");
            memset(chainBuffer, 0, chainBufferBytes);
            auto *chainSGEs = static_cast<uint8_t *>(chainBuffer);
            for (uint32_t index = 0; index < segmentCount; ++index) {
                MPI2_SGE_SIMPLE_UNION sge{};
                const bool final = index + 1 == segmentCount;
                if (!MPTScsiSGE::encodeSimple64(segments[index], dataDirection,
                                                final, sge)) {
                    memset(&request, 0, sizeof(request));
                    memset(chainBuffer, 0, chainBufferBytes);
                    return ScsiRequestBuildResult::invalidArgument;
                }
                memcpy(chainSGEs + index * sizeof(MPI2_SGE_SIMPLE64),
                       &sge, sizeof(MPI2_SGE_SIMPLE64));
            }
            auto &chain = request.SGL.MpiChain;
            chain.Length = OSSwapHostToLittleInt16(static_cast<uint16_t>(chainBytes));
            chain.NextChainOffset = 0;
            chain.Flags = MPI2_SGE_FLAGS_CHAIN_ELEMENT |
                          MPI2_SGE_FLAGS_64_BIT_ADDRESSING;
            chain.u.Address64.Low = OSSwapHostToLittleInt32(
                static_cast<uint32_t>(chainBufferAddress));
            chain.u.Address64.High = OSSwapHostToLittleInt32(
                static_cast<uint32_t>(chainBufferAddress >> 32));
        } else {
            MPTScsiSGE::encodeNullSimple64(dataDirection, request.SGL.MpiSimple);
        }
        return ScsiRequestBuildResult::success;
    }
};
