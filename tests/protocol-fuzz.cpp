// SPDX-License-Identifier: BSD-2-Clause
// Deterministic mutation tests for the production MPI parsers and encoders.
#include <cassert>
#include <cstdio>
#include <cstring>
#include <cstdint>
#include "vendor/mpi2/mpi2_type.h"
#include "MPTEventPolicy.hpp"
#include "MPTScsiReply.hpp"
#include "MPTScsiRequest.hpp"
#include "MPTTaskManagement.hpp"
#include "MPTReadOnlyPolicy.hpp"
#include "MPTReplyQueue.hpp"
#include "MPTConfigResult.hpp"

static uint32_t randomState = 0x20081000;
static uint32_t nextRandom() {
    randomState ^= randomState << 13;
    randomState ^= randomState >> 17;
    randomState ^= randomState << 5;
    return randomState;
}

struct FuzzRing {
    unsigned replyFrameSizeBytes() const { return sizeof(frame); }
    bool syncForCPU(const void *, size_t) const { return true; }
    bool syncForDevice(const void *, size_t) const { return true; }
    alignas(16) uint64_t ring[16]{};
    alignas(16) uint8_t frame[128]{};
    MPI2_REPLY_DESCRIPTORS_UNION *replyPostQueue() {
        return reinterpret_cast<MPI2_REPLY_DESCRIPTORS_UNION *>(ring);
    }
    unsigned postQueueDepth() const { return 16; }
    bool resolveReplyFrame(uint32_t address, void *&out) {
        out = address == 0x1000 ? frame : nullptr;
        return out != nullptr;
    }
    bool recycleReplyFrame(uint32_t address) { return address == 0x1000; }
};

struct Segment { uint64_t fIOVMAddr; uint64_t fLength; };
int main() {
    alignas(16) uint8_t bytes[256]{};
    alignas(16) uint8_t chain[4096]{};
    unsigned validScsi = 0, validEvents = 0, validTM = 0, accepted = 0;
    for (unsigned iteration = 0; iteration < 100000; ++iteration) {
        memset(bytes, 0, sizeof(bytes));
        switch (iteration % 4) {
            case 0: {
                MPI2_SCSI_IO_REPLY r{};
                r.MsgLength = sizeof(r) / 4;
                r.Function = MPI2_FUNCTION_SCSI_IO_REQUEST;
                memcpy(bytes, &r, sizeof(r));
                break;
            }
            case 1: {
                MPI2_EVENT_NOTIFICATION_REPLY r{};
                r.MsgLength = sizeof(r) / 4 + 1;
                r.Function = MPI2_FUNCTION_EVENT_NOTIFICATION;
                r.Event = MPI2_EVENT_SAS_DISCOVERY;
                r.EventDataLength = 2;
                memcpy(bytes, &r, sizeof(r));
                break;
            }
            case 2: {
                MPI2_SCSI_TASK_MANAGE_REPLY r{};
                r.MsgLength = sizeof(r) / 4;
                r.Function = MPI2_FUNCTION_SCSI_TASK_MGMT;
                r.DevHandle = 10;
                r.TaskType = MPI2_SCSITASKMGMT_TASKTYPE_ABORT_TASK;
                memcpy(bytes, &r, sizeof(r));
                break;
            }
            default:
                for (auto &byte : bytes) byte = static_cast<uint8_t>(nextRandom());
        }
        unsigned mutations = nextRandom() % 5;
        for (unsigned n = 0; n < mutations; ++n)
            bytes[nextRandom() % sizeof(bytes)] ^= static_cast<uint8_t>(1U << (nextRandom() % 8));
        size_t capacity = nextRandom() % (sizeof(bytes) + 1);
        MPTScsiCompletion scsi{};
        if (MPTDecodeScsiReply(bytes, capacity, scsi)) {
            ++validScsi;
            assert(bytes[3] == MPI2_FUNCTION_SCSI_IO_REQUEST && bytes[2] * 4U <= capacity);
        }
        if (MPTScsiReplyMatchesRequest(bytes, capacity, 10, 512, 96)) {
            assert(scsi.transferCount <= 512 && scsi.senseCount <= 96);
            assert(reinterpret_cast<const MPI2_SCSI_IO_REPLY *>(bytes)->DevHandle == 10);
        }
        auto *event = reinterpret_cast<const MPI2_EVENT_NOTIFICATION_REPLY *>(bytes);
        if (MPTEventNotificationIsValid(event, capacity)) {
            ++validEvents;
            assert(event->MsgLength * 4U <= capacity);
        }
        (void)MPTGetSASDiscoveryStatus(event, capacity);
        MPI2_SCSI_TASK_MANAGE_REPLY tm{};
        if (MPTTaskManagement::decodeReplyFor(bytes, capacity, 10,
            MPI2_SCSITASKMGMT_TASKTYPE_ABORT_TASK, tm) == MPTTaskManagementResult::success) {
            ++validTM;
            assert(tm.DevHandle == 10 && tm.TaskType == MPI2_SCSITASKMGMT_TASKTYPE_ABORT_TASK);
        }
        (void)MPTReadOnlyCDBAllowed(bytes, capacity > 32 ? 32 : capacity);
        FuzzRing ring;
        for (auto &entry : ring.ring) entry = UINT64_MAX;
        memcpy(&ring.ring[0], bytes, sizeof(uint64_t));
        MPTReplyQueue<FuzzRing> replies(ring);
        auto reply = replies.pop();
        assert(replies.index() == (reply.kind == MPTReplyKind::empty ? 0U : 1U));
        if (reply.kind == MPTReplyKind::addressReply) {
            assert(reply.frame == ring.frame && reply.replyFrameAddress == 0x1000);
            assert(replies.recycle(reply));
        }

        uint8_t cdb[32]{};
        memcpy(cdb, bytes, sizeof(cdb));
        uint8_t lun[8]{};
        Segment segments[3] = {{0x1000, 128}, {0x2000, 128}, {0x3000, 256}};
        if (nextRandom() & 1) segments[nextRandom() % 3].fLength = nextRandom();
        MPI2_SCSI_IO_REQUEST request{};
        uint8_t count = nextRandom() % 4;
        uint64_t length = count ? 512 : 0;
        uint8_t direction = nextRandom() % 4;
        auto built = MPTScsiRequestBuilder::build(request, 10, cdb, 1 + nextRandom() % 32,
            lun, nextRandom() % 6, direction, length, 0x4000, 96,
            segments, count, chain, 0x5000, sizeof(chain));
        if (built == ScsiRequestBuildResult::success) ++accepted;
    }
    printf("PASS 100000 deterministic mutations: SCSI=%u events=%u TM=%u encoded=%u\n",
           validScsi, validEvents, validTM, accepted);
}
