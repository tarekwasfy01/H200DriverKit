// SPDX-License-Identifier: BSD-2-Clause
// Build with -Itest-assets/simulation for the user-space IOSleep shim.
#include <cassert>
#include <cstdio>
#include <cstring>
#include "MPTConfigTransport.hpp"

struct FakeConfigQueues {
    alignas(16) uint8_t frames[8][256]{};
    alignas(16) uint8_t reply[128]{};
    alignas(16) uint8_t page[4096]{};
    uint64_t ring[16];
    unsigned producer = 0;

    FakeConfigQueues() { for (auto &entry : ring) entry = UINT64_MAX; }
    unsigned requestFrameSizeBytes() const { return 256; }
    unsigned replyFrameSizeBytes() const { return sizeof(reply); }
    unsigned postQueueDepth() const { return 16; }
    unsigned freeQueueIndex() const { return 15; }
    size_t configBufferSize() const { return sizeof(page); }
    void *configBuffer(unsigned) { return page; }
    uint64_t configBufferAddress(unsigned) const { return 0x2000; }
    MPI2_SCSI_IO_REQUEST *requestFrame(unsigned smid) {
        return smid < 8 ? reinterpret_cast<MPI2_SCSI_IO_REQUEST *>(frames[smid]) : nullptr;
    }
    MPI2_REPLY_DESCRIPTORS_UNION *replyPostQueue() {
        return reinterpret_cast<MPI2_REPLY_DESCRIPTORS_UNION *>(ring);
    }
    bool resolveReplyFrame(uint32_t address, void *&frame) {
        frame = address == 0x1000 ? reply : nullptr;
        return frame != nullptr;
    }
    bool recycleReplyFrame(uint32_t address) { return address == 0x1000; }
    void postReply(uint16_t smid) {
        MPI2_REPLY_DESCRIPTORS_UNION descriptor{};
        descriptor.AddressReply.ReplyFlags = MPI2_RPY_DESCRIPT_FLAGS_ADDRESS_REPLY;
        descriptor.AddressReply.SMID = OSSwapHostToLittleInt16(smid);
        descriptor.AddressReply.ReplyFrameAddress = OSSwapHostToLittleInt32(0x1000);
        memcpy(&ring[producer], &descriptor, sizeof(descriptor));
        producer = (producer + 1) % 16;
    }
};

struct FakeConfigRegisters {
    FakeConfigQueues &queues;
    uint32_t low = 0;
    unsigned headers = 0;
    unsigned reads = 0;
    bool rejectHeader = false;

    void write(uint32_t offset, uint32_t value) {
        if (offset == MPI2_REQUEST_DESCRIPTOR_POST_LOW_OFFSET) low = value;
        if (offset != MPI2_REQUEST_DESCRIPTOR_POST_HIGH_OFFSET) return;
        const uint16_t smid = static_cast<uint16_t>(low >> 16);
        MPI2_CONFIG_REQUEST request{};
        memcpy(&request, queues.frames[smid], sizeof(request));
        assert(request.Function == MPI2_FUNCTION_CONFIG);
        MPI2_CONFIG_REPLY reply{};
        reply.Action = request.Action;
        reply.MsgLength = sizeof(reply) / 4;
        reply.Function = MPI2_FUNCTION_CONFIG;
        reply.ExtPageType = MPI2_CONFIG_EXTPAGETYPE_SAS_DEVICE;
        reply.ExtPageLength = OSSwapHostToLittleInt16(16);
        reply.Header.PageVersion = MPI2_SASDEVICE0_PAGEVERSION;
        if (request.Action == MPI2_CONFIG_ACTION_PAGE_HEADER) {
            ++headers;
            assert(request.PageAddress == 0);
            if (rejectHeader) reply.IOCStatus = OSSwapHostToLittleInt16(MPI2_IOCSTATUS_CONFIG_INVALID_PAGE);
        } else {
            assert(request.Action == MPI2_CONFIG_ACTION_PAGE_READ_CURRENT);
            ++reads;
            const uint32_t address = OSSwapLittleToHostInt32(request.PageAddress);
            if (address == 5) {
                reply.IOCStatus = OSSwapHostToLittleInt16(MPI2_IOCSTATUS_CONFIG_INVALID_PAGE);
            } else {
                assert(address == 0xffff);
                MPI2_CONFIG_PAGE_SAS_DEV_0 page{};
                page.DevHandle = OSSwapHostToLittleInt16(5);
                memcpy(queues.page, &page, sizeof(page));
            }
        }
        memcpy(queues.reply, &reply, sizeof(reply));
        queues.postReply(smid);
    }
};

int main() {
    FakeConfigQueues queues;
    FakeConfigRegisters registers{queues};
    MPTCommandSlots slots;
    assert(slots.initialize(4, 1));
    MPTReplyQueue<FakeConfigQueues> replies(queues);
    MPTRequestPoster<FakeConfigRegisters> poster(registers);
    uint16_t ackSMID = 7;
    MPTConfigTransport<FakeConfigRegisters, FakeConfigQueues> config(
        registers, queues, slots, replies, poster, ackSMID);
    MPI2_CONFIG_PAGE_SAS_DEV_0 page{};
    assert(config.readExtendedPageResult(MPI2_CONFIG_EXTPAGETYPE_SAS_DEVICE,
        MPI2_SASDEVICE0_PAGEVERSION, 0xffff, &page, sizeof(page)) == MPTConfigPageResult::success);
    assert(OSSwapLittleToHostInt16(page.DevHandle) == 5 && registers.headers == 1 && registers.reads == 1);
    assert(config.readExtendedPageResult(MPI2_CONFIG_EXTPAGETYPE_SAS_DEVICE,
        MPI2_SASDEVICE0_PAGEVERSION, 5, &page, sizeof(page)) == MPTConfigPageResult::endOfEnumeration);
    registers.rejectHeader = true;
    assert(config.readExtendedPageResult(MPI2_CONFIG_EXTPAGETYPE_SAS_DEVICE,
        MPI2_SASDEVICE0_PAGEVERSION, 5, &page, sizeof(page)) == MPTConfigPageResult::failure);
    puts("CONFIG header, extended page, enumeration end and error checks passed");
}
