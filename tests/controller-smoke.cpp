// SPDX-License-Identifier: BSD-2-Clause
// In-process MPI2 controller model. No PCI, kernel, or real disk access.
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <array>
#include "vendor/mpi2/mpi2_type.h"
#include "IOCFacts.hpp"
#include "IOCInit.hpp"
#include "IOCReset.hpp"
#include "MPTConfigTransport.hpp"
class OSObject {};
#include "MPTSubmission.hpp"
#include "MPTScsiRequest.hpp"
#include "MPTScsiReply.hpp"
#include "MPTReadOnlyPolicy.hpp"
#include "MPTTaskManagementLease.hpp"
#include "MPTTaskManagement.hpp"
#include "SASDeviceDiscovery.hpp"
#include "MPTControllerSession.hpp"
#include "MPTDmaRegion.hpp"

class SimDma {
    struct Allocation { uint8_t *base = nullptr; size_t bytes = 0; uint64_t bus = 0; };
    std::array<Allocation, 512> allocations_{};
    unsigned allocationCount_ = 0;
    uint8_t *base_ = nullptr;
    size_t bytes_ = 0;
    bool failNext_ = false, highNext_ = false, high_ = false;
public:
    static constexpr bool kSeparateRegions = false;
    static constexpr uint64_t busBase = 0x100000;
    ~SimDma() { release(); }
    void failNextAllocation() { failNext_ = true; }
    void highNextAllocation() { highNext_ = true; }
    int allocateRegion(size_t bytes, size_t alignment, uint64_t, MPTDmaRegion &region) {
        if (failNext_) { failNext_ = false; return -1; }
        if (allocationCount_ == allocations_.size()) return -1;
        void *memory = nullptr;
        if (posix_memalign(&memory, alignment, bytes)) return -1;
        auto *base = static_cast<uint8_t *>(memory);
        memset(base, 0, bytes);
        const uint64_t bus = busBase + static_cast<uint64_t>(allocationCount_) * 0x100000;
        allocations_[allocationCount_++] = {base, bytes, bus};
        region = {base, bus, bytes};
        return 0;
    }
    int allocate(size_t bytes, size_t alignment, uint64_t limit) {
        MPTDmaRegion region{};
        if (allocateRegion(bytes, alignment, limit, region) != 0) return -1;
        base_ = static_cast<uint8_t *>(region.cpuAddress);
        bytes_ = region.length;
        high_ = highNext_;
        highNext_ = false;
        return 0;
    }
    void abandonForSafety() { release(); } // Simulation has no live DMA.
    void release() {
        for (auto &allocation : allocations_) { free(allocation.base); allocation = {}; }
        allocationCount_ = 0; base_ = nullptr; bytes_ = 0; high_ = false;
    }
    void *virtualAddress() const { return base_; }
    uint64_t highAddress() const { return high_ ? 1 : 0; }
    uint64_t busAddress(const void *p) const {
        if (!p) return 0;
        auto address = reinterpret_cast<uintptr_t>(p);
        for (const auto &allocation : allocations_) {
            auto start = reinterpret_cast<uintptr_t>(allocation.base);
            if (allocation.base && address >= start && address - start < allocation.bytes)
                return allocation.bus + address - start;
        }
        return 0;
    }
    void *resolve(uint64_t address, size_t bytes) const {
        for (const auto &allocation : allocations_)
            if (allocation.base && address >= allocation.bus && address - allocation.bus <= allocation.bytes &&
                bytes <= allocation.bytes - (address - allocation.bus))
                return allocation.base + address - allocation.bus;
        return nullptr;
    }
};

template <class Dma>
class SimulatedController {
    Dma &dma_;
    MPTQueues<Dma> *queues_;
    enum class Phase { idle, input, output, done } phase_ = Phase::idle;
    uint32_t state_ = MPI2_IOC_STATE_READY, status_ = 0, low_ = 0;
    unsigned expected_ = 0, outIndex_ = 0, producer_ = 0, replySlot_ = 0;
    std::vector<uint32_t> input_;
    std::vector<uint16_t> output_;
    std::array<std::array<uint8_t, 4096>, 2> disks_{};
    std::array<uint8_t, 4096> data_{};
    bool dropNext_ = false, failScsi_ = false, failAck_ = false, malformedEvent_ = false;
    bool holdNextScsi_ = false, rejectNextTM_ = false;
    bool holdPortEnable_ = false;
    uint16_t heldPortEnableSMID_ = 0;
    bool rejectInit_ = false, corruptInit_ = false, replaceSecond_ = false;
    unsigned configFault_ = 0;
    uint16_t heldSMID_ = 0;
    static constexpr uint64_t dataBus = 0x80000000ULL;
    template<class T> void respond(const T &reply) {
        static_assert(sizeof(T) % 4 == 0, "word reply");
        output_.resize(sizeof(T) / 2);
        memcpy(output_.data(), &reply, sizeof(reply));
    }
    void handshake() {
        assert(input_.size() == expected_);
        const auto *bytes = reinterpret_cast<const uint8_t *>(input_.data());
        if (bytes[3] == MPI2_FUNCTION_IOC_FACTS) {
            MPI2_IOC_FACTS_REPLY reply{};
            reply.MsgLength = sizeof(reply) / 4;
            reply.Function = MPI2_FUNCTION_IOC_FACTS;
            reply.RequestCredit = Dma::kSeparateRegions ? 2879 : 32;
            reply.HighPriorityCredit = 4;
            reply.IOCRequestFrameSize = Dma::kSeparateRegions ? 32 : 64;
            reply.ReplyFrameSize = 32;
            reply.MaxReplyDescriptorPostQueueDepth = Dma::kSeparateRegions ? 65520 : 128;
            reply.MaxChainDepth = 1;
            reply.FWVersion.Struct.Major = 20;
            respond(reply);
        } else {
            assert(bytes[3] == MPI2_FUNCTION_IOC_INIT);
            MPI2_IOC_INIT_REQUEST request{};
            assert(input_.size() * 4 == sizeof(request));
            memcpy(&request, input_.data(), sizeof(request));
            assert(request.SystemRequestFrameSize == queues_->requestFrameSizeWords());
            assert(dma_.resolve(request.SystemRequestFrameBaseAddress.Low + request.SystemRequestFrameSize * 4,
                                request.SystemRequestFrameSize * 4) == queues_->requestFrame(1));
            assert(request.ReplyDescriptorPostQueueAddress.Low == queues_->postAddress());
            assert(request.ReplyFreeQueueAddress.Low == queues_->freeAddress());
            MPI2_IOC_INIT_REPLY reply{};
            reply.MsgLength = sizeof(reply) / 4;
            reply.Function = corruptInit_ ? MPI2_FUNCTION_IOC_FACTS : MPI2_FUNCTION_IOC_INIT;
            corruptInit_ = false;
            if (rejectInit_) reply.IOCStatus = 1;
            else state_ = MPI2_IOC_STATE_OPERATIONAL;
            respond(reply);
        }
        phase_ = Phase::output;
        outIndex_ = 0;
        status_ = MPI2_HIS_IOC2SYS_DB_STATUS;
    }
    void postDescriptor(uint8_t flags, uint16_t smid, uint32_t address = 0) {
        auto *ring = reinterpret_cast<uint64_t *>(queues_->replyPostQueue());
        assert(ring[producer_] == UINT64_MAX);
        MPI2_REPLY_DESCRIPTORS_UNION descriptor{};
        descriptor.Default.ReplyFlags = flags;
        descriptor.Default.DescriptorTypeDependent1 = smid;
        if (flags == MPI2_RPY_DESCRIPT_FLAGS_ADDRESS_REPLY)
            descriptor.AddressReply.ReplyFrameAddress = address;
        memcpy(&ring[producer_], &descriptor, sizeof(descriptor));
        producer_ = (producer_ + 1) % queues_->postQueueDepth();
    }
    template<class T> void addressReply(uint16_t smid, const T &reply) {
        auto *freeRing = static_cast<uint32_t *>(dma_.resolve(queues_->freeAddress(),
            queues_->freeQueueDepth() * sizeof(uint32_t)));
        assert(freeRing && sizeof(T) <= queues_->replyFrameSizeBytes());
        uint32_t address = freeRing[replySlot_];
        replySlot_ = (replySlot_ + 1) % queues_->freeQueueDepth();
        auto *frame = dma_.resolve(address, queues_->replyFrameSizeBytes());
        assert(frame);
        memset(frame, 0, queues_->replyFrameSizeBytes());
        memcpy(frame, &reply, sizeof(reply));
        postDescriptor(MPI2_RPY_DESCRIPT_FLAGS_ADDRESS_REPLY, smid, address);
    }
    void config(uint16_t smid) {
        auto *request = reinterpret_cast<MPI2_CONFIG_REQUEST *>(queues_->requestFrame(smid));
        assert(request);
        MPI2_CONFIG_REPLY reply{};
        reply.MsgLength = sizeof(reply) / 4;
        reply.Function = MPI2_FUNCTION_CONFIG;
        reply.Action = request->Action;
        if (request->Header.PageType == MPI2_CONFIG_PAGETYPE_IOC) {
            assert(request->Action == MPI2_CONFIG_ACTION_PAGE_HEADER &&
                   request->Header.PageNumber == 8 &&
                   request->Header.PageVersion == MPI2_IOCPAGE8_PAGEVERSION);
            // Hardware may return the page attribute in the high nibble.
            reply.Header.PageType = MPI2_CONFIG_PAGEATTR_PERSISTENT |
                                    MPI2_CONFIG_PAGETYPE_IOC;
            reply.Header.PageNumber = 8;
            reply.Header.PageVersion = MPI2_IOCPAGE8_PAGEVERSION;
            addressReply(smid, reply);
            return;
        }
        assert(request->ExtPageType == MPI2_CONFIG_EXTPAGETYPE_SAS_DEVICE);
        reply.ExtPageType = request->ExtPageType;
        reply.ExtPageLength = (sizeof(MPI2_CONFIG_PAGE_SAS_DEV_0) + 3) / 4;
        reply.Header.PageVersion = MPI2_SASDEVICE0_PAGEVERSION;
        reply.Header.PageType = MPI2_CONFIG_PAGEATTR_PERSISTENT |
                                MPI2_CONFIG_PAGETYPE_EXTENDED;
        if (request->Action == MPI2_CONFIG_ACTION_PAGE_HEADER) {
            assert(request->PageAddress == 0);
        } else {
            assert(request->Action == MPI2_CONFIG_ACTION_PAGE_READ_CURRENT);
            auto previous = request->PageAddress & 0xffff;
            unsigned n = previous == 0xffff ? 0 : previous == 10 ? 1 : 2;
            if (n == 2) reply.IOCStatus = MPI2_IOCSTATUS_CONFIG_INVALID_PAGE;
            else {
                uint64_t address = request->PageBufferSGE.MpiSimple.u.Address64.Low;
                auto *page = static_cast<MPI2_CONFIG_PAGE_SAS_DEV_0 *>(
                    dma_.resolve(address, sizeof(MPI2_CONFIG_PAGE_SAS_DEV_0)));
                assert(page);
                page->DevHandle = n ? 20 : 10;
                page->SASAddress.High = 0x50000000;
                page->SASAddress.Low = n + 1 + (replaceSecond_ && n == 1 ? 100 : 0);
                page->DeviceInfo = MPI2_SAS_DEVICE_INFO_END_DEVICE |
                                   MPI2_SAS_DEVICE_INFO_SSP_TARGET;
                page->Flags = MPI2_SAS_DEVICE0_FLAGS_DEVICE_PRESENT;
            }
        }
        unsigned fault = configFault_;
        configFault_ = 0;
        if (fault == 1) { reply.Function = MPI2_FUNCTION_SCSI_IO_REQUEST; }
        if (fault == 2) { reply.MsgLength = 1; }
        if (fault == 3) { addressReply(smid + 1, reply); return; }
        if (fault == 4) {
            postDescriptor(MPI2_RPY_DESCRIPT_FLAGS_ADDRESS_REPLY, smid, 0xdeadbeef);
            return;
        }
        if (fault == 5) { postDescriptor(0x0f, smid); return; }
        if (fault == 6) { postDescriptor(MPI2_RPY_DESCRIPT_FLAGS_SCSI_IO_SUCCESS, smid); return; }
        addressReply(smid, reply);
    }
    void management(uint16_t smid, uint8_t function) {
        if (function == MPI2_FUNCTION_SCSI_TASK_MGMT) {
            assert((low_ & 0xff) == MPI2_REQ_DESCRIPT_FLAGS_HIGH_PRIORITY);
            auto *request = reinterpret_cast<MPI2_SCSI_TASK_MANAGE_REQUEST *>(queues_->requestFrame(smid));
            MPI2_SCSI_TASK_MANAGE_REPLY reply{};
            reply.MsgLength = sizeof(reply) / 4;
            reply.Function = function;
            reply.DevHandle = request->DevHandle;
            reply.TaskType = request->TaskType;
            if (rejectNextTM_) {
                reply.ResponseCode = MPI2_SCSITASKMGMT_RSP_TM_FAILED;
                rejectNextTM_ = false;
            } else {
                assert(request->TaskType == MPI2_SCSITASKMGMT_TASKTYPE_ABORT_TASK &&
                       heldSMID_ && request->TaskMID == heldSMID_);
                MPI2_SCSI_IO_REPLY aborted{};
                aborted.MsgLength = sizeof(aborted) / 4;
                aborted.Function = MPI2_FUNCTION_SCSI_IO_REQUEST;
                aborted.DevHandle = request->DevHandle;
                aborted.SCSIStatus = MPI2_SCSI_STATUS_TASK_ABORTED;
                addressReply(heldSMID_, aborted);
                heldSMID_ = 0;
                reply.TerminationCount = 1;
            }
            addressReply(smid, reply);
        } else if (function == MPI2_FUNCTION_EVENT_NOTIFICATION) {
            MPI2_EVENT_NOTIFICATION_REPLY reply{};
            reply.MsgLength = sizeof(reply) / 4;
            reply.Function = function;
            addressReply(smid, reply);
        } else if (function == MPI2_FUNCTION_PORT_ENABLE) {
            if (holdPortEnable_) {
                assert(!heldPortEnableSMID_);
                heldPortEnableSMID_ = smid;
                holdPortEnable_ = false;
                return;
            }
            completePortEnable(smid);
        } else if (function == MPI2_FUNCTION_EVENT_ACK) {
            auto *request = reinterpret_cast<MPI2_EVENT_ACK_REQUEST *>(queues_->requestFrame(smid));
            assert(request->Event == MPI2_EVENT_SAS_DISCOVERY && request->EventContext == 42);
            MPI2_EVENT_ACK_REPLY reply{};
            reply.MsgLength = sizeof(reply) / 4;
            reply.Function = function;
            if (failAck_) { reply.IOCStatus = 1; failAck_ = false; }
            addressReply(smid, reply);
        } else assert(false);
    }
    void completePortEnable(uint16_t smid) {
            MPI2_PORT_ENABLE_REPLY reply{};
            reply.MsgLength = sizeof(reply) / 4;
            reply.Function = MPI2_FUNCTION_PORT_ENABLE;
            addressReply(smid, reply);
            // Firmware announces discovery completion and requests an ACK.
            struct Event {
                uint8_t header[offsetof(MPI2_EVENT_NOTIFICATION_REPLY, EventData)];
                MPI2_EVENT_DATA_SAS_DISCOVERY data;
            } event{};
            auto *header = reinterpret_cast<MPI2_EVENT_NOTIFICATION_REPLY *>(&event);
            header->MsgLength = sizeof(event) / 4;
            header->Function = MPI2_FUNCTION_EVENT_NOTIFICATION;
            header->EventDataLength = malformedEvent_ ? 0xffff : sizeof(event.data) / 4;
            malformedEvent_ = false;
            header->Event = MPI2_EVENT_SAS_DISCOVERY;
            header->EventContext = 42;
            header->AckRequired = MPI2_EVENT_NOTIFICATION_ACK_REQUIRED;
            event.data.ReasonCode = MPI2_EVENT_SAS_DISC_RC_COMPLETED;
            addressReply(0, event);
    }
    void scsi(uint16_t smid) {
        auto *request = queues_->requestFrame(smid);
        assert(request && request->Function == MPI2_FUNCTION_SCSI_IO_REQUEST);
        if (holdNextScsi_) {
            assert(!heldSMID_);
            heldSMID_ = smid;
            holdNextScsi_ = false;
            return;
        }
        unsigned target = request->DevHandle == 10 ? 0 : request->DevHandle == 20 ? 1 : 2;
        assert(target < 2);
        auto opcode = request->CDB.CDB32[0];
        auto length = request->DataLength;
        assert(length <= data_.size());
        if (failScsi_) {
            failScsi_ = false;
            MPI2_SCSI_IO_REPLY reply{};
            reply.MsgLength = sizeof(reply) / 4;
            reply.Function = MPI2_FUNCTION_SCSI_IO_REQUEST;
            reply.DevHandle = request->DevHandle;
            reply.SCSIStatus = 2; // CHECK CONDITION
            reply.SCSIState = MPI2_SCSI_STATE_AUTOSENSE_VALID;
            addressReply(smid, reply);
            return;
        }
        assert(opcode == 0x28 || opcode == 0x2a);
        const uint8_t *elements = nullptr;
        size_t count = 1;
        MPI2_SGE_SIMPLE64 single{};
        if (request->ChainOffset) {
            assert(request->ChainOffset == request->SGLOffset0);
            const auto &chain = request->SGL.MpiChain;
            assert(chain.Length % sizeof(MPI2_SGE_SIMPLE64) == 0);
            count = chain.Length / sizeof(MPI2_SGE_SIMPLE64);
            uint64_t address = (static_cast<uint64_t>(chain.u.Address64.High) << 32) |
                               chain.u.Address64.Low;
            elements = static_cast<const uint8_t *>(dma_.resolve(address, chain.Length));
            assert(elements && count > 1);
        } else {
            memcpy(&single, &request->SGL.MpiSimple, sizeof(single));
            elements = reinterpret_cast<const uint8_t *>(&single);
        }
        size_t copied = 0;
        for (size_t i = 0; i < count; ++i) {
            MPI2_SGE_SIMPLE64 element{};
            memcpy(&element, elements + i * sizeof(element), sizeof(element));
            size_t bytes = element.FlagsLength & MPI2_SGE_LENGTH_MASK;
            uint64_t address = (static_cast<uint64_t>(element.Address.High) << 32) |
                               element.Address.Low;
            assert(address >= dataBus && address - dataBus <= data_.size() &&
                   bytes <= data_.size() - (address - dataBus) && bytes <= length - copied);
            auto *buffer = data_.data() + (address - dataBus);
            if (opcode == 0x28) memcpy(buffer, disks_[target].data() + copied, bytes);
            else memcpy(disks_[target].data() + copied, buffer, bytes);
            copied += bytes;
        }
        assert(copied == length);
        postDescriptor(MPI2_RPY_DESCRIPT_FLAGS_SCSI_IO_SUCCESS, smid);
    }
public:
    SimulatedController(Dma &dma, MPTQueues<Dma> &queues) : dma_(dma), queues_(&queues) {}
    void bindQueues(MPTQueues<Dma> &queues) { queues_ = &queues; }
    void holdNextPortEnable() { holdPortEnable_ = true; }
    bool portEnableHeld() const { return heldPortEnableSMID_ != 0; }
    void releasePortEnable() {
        assert(heldPortEnableSMID_);
        const uint16_t smid = heldPortEnableSMID_;
        heldPortEnableSMID_ = 0;
        completePortEnable(smid);
    }
    void replaceSecondDevice() { replaceSecond_ = true; }
    void emitDiscoveryEvent() {
        struct Event {
            uint8_t header[offsetof(MPI2_EVENT_NOTIFICATION_REPLY, EventData)];
            MPI2_EVENT_DATA_SAS_DISCOVERY data;
        } event{};
        auto *header = reinterpret_cast<MPI2_EVENT_NOTIFICATION_REPLY *>(&event);
        header->MsgLength = sizeof(event) / 4;
        header->Function = MPI2_FUNCTION_EVENT_NOTIFICATION;
        header->EventDataLength = sizeof(event.data) / 4;
        header->Event = MPI2_EVENT_SAS_DISCOVERY;
        header->EventContext = 42;
        header->AckRequired = MPI2_EVENT_NOTIFICATION_ACK_REQUIRED;
        event.data.ReasonCode = MPI2_EVENT_SAS_DISC_RC_COMPLETED;
        addressReply(0, event);
    }
    void dropNextRequest() { dropNext_ = true; }
    void failNextScsi() { failScsi_ = true; }
    void failNextAck() { failAck_ = true; }
    void corruptNextEvent() { malformedEvent_ = true; }
    void holdNextScsi() { holdNextScsi_ = true; }
    void rejectNextTM() { rejectNextTM_ = true; }
    void corruptNextConfig(unsigned fault) { configFault_ = fault; }
    void rejectInit(bool reject) { rejectInit_ = reject; }
    void corruptNextInit() { corruptInit_ = true; }
    uint8_t *data() { return data_.data(); }
    uint64_t dataAddress() const { return dataBus; }
    uint32_t read(uint32_t offset) const {
        if (offset == MPI2_HOST_INTERRUPT_STATUS_OFFSET) return status_;
        if (offset == MPI2_HOST_INTERRUPT_MASK_OFFSET ||
            offset == MPI2_REPLY_POST_HOST_INDEX_OFFSET ||
            offset == MPI2_REPLY_FREE_HOST_INDEX_OFFSET) return 0;
        assert(offset == MPI2_DOORBELL_OFFSET);
        if (phase_ == Phase::output) return state_ | MPI2_DOORBELL_USED | output_[outIndex_];
        return state_ | (phase_ == Phase::input ? MPI2_DOORBELL_USED : 0);
    }
    void write(uint32_t offset, uint32_t value) {
        if (offset == MPI2_HOST_INTERRUPT_STATUS_OFFSET) {
            assert(value == 0);
            if (phase_ == Phase::output) {
                if (++outIndex_ == output_.size()) {
                    phase_ = Phase::done;
                    status_ = MPI2_HIS_IOC2SYS_DB_STATUS;
                }
            } else if (phase_ == Phase::done) {
                phase_ = Phase::idle;
                status_ = 0;
            } else status_ = 0;
            return;
        }
        if (offset == MPI2_DOORBELL_OFFSET) {
            if (phase_ == Phase::input) {
                input_.push_back(value);
                if (input_.size() == expected_) handshake();
            } else if ((value >> MPI2_DOORBELL_FUNCTION_SHIFT) == MPI2_FUNCTION_HANDSHAKE) {
                assert(phase_ == Phase::idle);
                expected_ = (value >> MPI2_DOORBELL_ADD_DWORDS_SHIFT) & 0xff;
                input_.clear();
                phase_ = Phase::input;
                status_ = MPI2_HIS_IOC2SYS_DB_STATUS;
            } else {
                assert(value == (MPI2_FUNCTION_IOC_MESSAGE_UNIT_RESET << MPI2_DOORBELL_FUNCTION_SHIFT));
                state_ = MPI2_IOC_STATE_READY;
                phase_ = Phase::idle;
                status_ = 0;
                producer_ = replySlot_ = 0;
            }
            return;
        }
        if (offset == MPI2_REQUEST_DESCRIPTOR_POST_LOW_OFFSET) { low_ = value; return; }
        if (offset == MPI2_REQUEST_DESCRIPTOR_POST_HIGH_OFFSET) {
            if (dropNext_) { dropNext_ = false; return; }
            uint16_t smid = static_cast<uint16_t>(low_ >> 16);
            auto *frame = queues_->requestFrame(smid);
            assert(frame);
            if (frame->Function == MPI2_FUNCTION_CONFIG) config(smid);
            else if (frame->Function == MPI2_FUNCTION_SCSI_IO_REQUEST) scsi(smid);
            else management(smid, frame->Function);
            return;
        }
        assert(offset == MPI2_REPLY_FREE_HOST_INDEX_OFFSET ||
               offset == MPI2_REPLY_POST_HOST_INDEX_OFFSET);
    }
    void pauseOneMillisecond() {}
};

using SimIOC = SimulatedController<SimDma>;

struct Segment { uint64_t fIOVMAddr; uint64_t fLength; };
class SeparateSimDma : public SimDma {
public:
    static constexpr bool kSeparateRegions = true;
    bool sync(const void *, size_t, bool) const { return true; }
    bool validateQueueMapping(const MPTDmaRegion &region) {
        return !rejectQueueMapping && resolve(region.deviceAddress, region.length) == region.cpuAddress;
    }
    bool rejectQueueMapping = false;
};

int main() {
    {
        SeparateSimDma dma;
        MPTQueues<SeparateSimDma> queues(dma);
        MPI2_IOC_FACTS_REPLY facts{};
        facts.RequestCredit = 2879;
        facts.HighPriorityCredit = 4;
        facts.IOCRequestFrameSize = 32;
        facts.ReplyFrameSize = 32;
        facts.MaxReplyDescriptorPostQueueDepth = 65520;
        dma.rejectQueueMapping = true;
        assert(queues.allocate(facts) == -6);
        assert(!queues.requestFrame(1) && !queues.replyPostQueue());
        dma.rejectQueueMapping = false;
        assert(queues.allocate(facts) == 0);
        MPI2_IOC_INIT_REQUEST init{};
        queues.prepareInit(facts, init);
        const auto frameBytes = queues.requestFrameSizeBytes();
        const auto lastSMID = queues.requestSlotCount();
        assert((lastSMID + 1) * frameBytes == 4096);
        assert(!queues.requestFrame(0));
        assert(dma.resolve(init.SystemRequestFrameBaseAddress.Low + lastSMID * frameBytes,
                           frameBytes) == queues.requestFrame(lastSMID));
        auto *entries = static_cast<uint32_t *>(dma.resolve(
            init.ReplyFreeQueueAddress.Low, queues.freeQueueDepth() * sizeof(uint32_t)));
        assert(entries && dma.resolve(init.ReplyDescriptorPostQueueAddress.Low,
               queues.postQueueDepth() * sizeof(uint64_t)) == queues.replyPostQueue());
        assert(entries[1] != entries[0] + queues.replyFrameSizeBytes());
        for (unsigned index = 0; index < queues.freeQueueDepth(); ++index) {
            void *frame = nullptr;
            assert(queues.resolveReplyFrame(entries[index], frame));
            assert(frame == dma.resolve(entries[index], queues.replyFrameSizeBytes()));
            assert(!queues.resolveReplyFrame(entries[index] + 1, frame));
        }
        for (unsigned smid = 1; smid <= lastSMID; ++smid) {
            assert(dma.resolve(queues.senseBufferAddress(smid), queues.senseBufferSize()) == queues.senseBuffer(smid));
            assert(dma.resolve(queues.chainBufferAddress(smid), queues.chainBufferSize()) == queues.chainBuffer(smid));
            assert(dma.resolve(queues.configBufferAddress(smid), queues.configBufferSize()) == queues.configBuffer(smid));
        }
        queues.release();
        assert(!dma.resolve(init.SystemRequestFrameBaseAddress.Low, frameBytes));
        SimulatedController<SeparateSimDma> ioc(dma, queues);
        MPTControllerSession<decltype(ioc), SeparateSimDma> session(ioc, dma);
        ioc.bindQueues(session.queues());
        assert(session.start() == MPTSessionResult::success);
        assert(session.targets()[1].eligibleSCSITarget());
        assert(session.targets()[2].eligibleSCSITarget());
        assert(session.stopAfterQuiesce());
        assert(session.start() == MPTSessionResult::success);
        assert(session.stopAfterQuiesce());
        puts("PASS separate DMA regions, IOC_INIT, SAS discovery, reset and restart with H200 parameters");
    }
    {
        SimDma dma;
        MPTDmaRegion requestRing{}, replyRing{};
        assert(dma.allocateRegion(2048, 16, UINT32_MAX, requestRing) == 0);
        assert(dma.allocateRegion(1024, 16, UINT32_MAX, replyRing) == 0);
        assert(requestRing.valid() && replyRing.valid());
        assert(requestRing.deviceAddress != replyRing.deviceAddress);
        assert(dma.busAddress(requestRing.cpuAddress) == requestRing.deviceAddress);
        assert(dma.busAddress(replyRing.cpuAddress) == replyRing.deviceAddress);
        assert(dma.resolve(requestRing.deviceAddress, requestRing.length) == requestRing.cpuAddress);
        assert(dma.resolve(replyRing.deviceAddress, replyRing.length) == replyRing.cpuAddress);
    }
    {
        SimDma dma;
        MPTQueues<SimDma> initialQueues(dma);
        SimIOC ioc(dma, initialQueues);
        MPTControllerSession<SimIOC, SimDma> session(ioc, dma);
        ioc.bindQueues(session.queues());
        ioc.holdNextPortEnable();
        // DriverKit's InitializeController must return before the asynchronous
        // firmware PortEnable completion can arrive on the timer queue.
        assert(session.start(false, true) == MPTSessionResult::success);
        assert(session.running() && ioc.portEnableHeld());
        assert(!session.discoveryCompleteAndAcksDrained());
        ioc.releasePortEnable();
        assert(session.config().waitForDiscovery(10));
        assert(session.refreshTopologyAfterDrain());
        assert(session.targets()[1].eligibleSCSITarget());
        assert(session.stopAfterQuiesce());
        puts("PASS deferred startup returns before delayed PORT_ENABLE and completes discovery later");
    }
    {
        SimDma dma;
        MPTQueues<SimDma> initialQueues(dma);
        SimIOC ioc(dma, initialQueues);
        MPTControllerSession<SimIOC, SimDma> session(ioc, dma);
        ioc.bindQueues(session.queues());
        assert(session.start() == MPTSessionResult::success);
        assert(session.running() && session.targets()[1].eligibleSCSITarget());
        unsigned eventCount = 0;
        session.config().setEventCallback([](const MPI2_EVENT_NOTIFICATION_REPLY *, void *context) {
            ++*static_cast<unsigned *>(context);
        }, &eventCount);
        ioc.emitDiscoveryEvent();
        auto event = session.replies().pop();
        assert(session.config().isAsyncReply(event));
        assert(session.config().consumeAsyncReply(event) && eventCount == 1);
        assert(!session.config().idleForPolledConfig());
        auto ack = session.replies().pop();
        assert(session.config().isAsyncReply(ack));
        assert(session.config().consumeAsyncReply(ack));
        assert(session.config().idleForPolledConfig());
        assert(session.refreshTopologyAfterDrain());
        assert(session.targets()[1].eligibleSCSITarget());
        puts("PASS asynchronous event, ACK and topology refresh");
        assert(session.start() == MPTSessionResult::alreadyStarted);
        const uint64_t originalAddress = session.targets()[1].sasAddress;
        assert(session.stopAfterQuiesce(true) && !session.running());
        assert(session.targets()[1].sasAddress == originalAddress);
        ioc.replaceSecondDevice();
        assert(session.start(true) == MPTSessionResult::success);
        assert(session.targets()[1].sasAddress == originalAddress);
        assert(!session.targets()[2].eligibleSCSITarget());
        assert(session.targets()[3].eligibleSCSITarget());
        assert(session.stopAfterQuiesce() && !session.running());
        assert(!dma.virtualAddress());
        assert(session.start() == MPTSessionResult::success);
        assert(session.stopAfterQuiesce());
        puts("PASS shared controller session startup, discovery, stop and restart");
    }

    MPTTaskManagementLease lease;
    assert(lease.begin() && !lease.begin());
    lease.abandonPending();
    assert(lease.quarantined() && !lease.begin() && !lease.acceptReply());
    lease.resetAfterConfirmedIOCReset();
    assert(lease.begin() && lease.acceptReply() && lease.available());
    puts("PASS task-management timeout quarantine and late reply rejection");
    SimDma dma;
    MPTQueues<SimDma> queues(dma);
    SimIOC ioc(dma, queues);
    MPI2_IOC_FACTS_REPLY facts{};
    assert(IOCFactsReader(ioc).read(facts) == FactsResult::success);
    printf("PASS IOC_FACTS firmware %u\n", facts.FWVersion.Struct.Major);
    IOCInitializer<SimIOC, MPTQueues<SimDma>> initializer(ioc, queues);
    dma.failNextAllocation();
    assert(initializer.initialize(facts) == IOCInitResult::queueAllocationFailed);
    assert(!dma.virtualAddress());
    dma.highNextAllocation();
    assert(initializer.initialize(facts) == IOCInitResult::queueAllocationFailed);
    assert(!dma.virtualAddress());
    ioc.rejectInit(true);
    assert(initializer.initialize(facts) == IOCInitResult::firmwareRejected);
    assert(!dma.virtualAddress());
    ioc.rejectInit(false);
    ioc.corruptNextInit();
    assert(initializer.initialize(facts) == IOCInitResult::handshakeFailed);
    assert(initializer.retainsDmaForRecovery() && dma.virtualAddress());
    assert(!initializer.releaseAfterConfirmedReset());
    assert(MPIMessageUnitResetToReady(ioc, 3, 3) == IOCResetResult::success);
    assert(initializer.releaseAfterConfirmedReset() && !dma.virtualAddress());
    puts("PASS allocation failure, 32-bit DMA limit, rejected and ambiguous IOC_INIT");
    assert(initializer.initialize(facts) == IOCInitResult::success);
    puts("PASS IOC_INIT and production DMA queue layout");
    MPTCommandSlots slots;
    assert(slots.initialize(31, 2));
    MPTReplyQueue<MPTQueues<SimDma>> replies(queues);
    MPTRequestPoster<SimIOC> poster(ioc);
    uint16_t ackSMID = 33;
    MPTConfigTransport<SimIOC, MPTQueues<SimDma>> config(ioc, queues, slots, replies, poster, ackSMID);
    assert(config.enableSASDiscovery());
    assert(config.waitForDiscovery(10));
    assert(!config.poisoned() && slots.activeCount() == 0);
    puts("PASS event subscription, port enable, discovery completion and ACK");
    SASDeviceDiscovery discovery(config);
    std::vector<uint16_t> handles;
    assert(discovery.enumerate([&](const SASDeviceRecord &record) {
        handles.push_back(record.handle); return true;
    }));
    assert((handles == std::vector<uint16_t>{10, 20}));
    puts("PASS CONFIG and SAS discovery: two simulated targets");
    MPTSubmission<MPTQueues<SimDma>, SimIOC> submission(queues, slots, poster);
    OSObject task;
    uint8_t lun[8]{};
    Segment segment{ioc.dataAddress(), 512};
    auto transfer = [&](uint8_t opcode, uint16_t handle, uint8_t direction) {
        uint8_t cdb[10]{};
        cdb[0] = opcode;
        cdb[8] = 1;
        MPI2_SCSI_IO_REQUEST request{};
        assert(MPTScsiRequestBuilder::build(request, handle, cdb, sizeof(cdb), lun,
            0, direction, 512, queues.senseBufferAddress(2), 96, &segment, 1,
            nullptr, 0, 0) == ScsiRequestBuildResult::success);
        uint16_t smid = 0;
        assert(submission.submit(&task, handle, request, 0, smid) == MPTSubmitResult::success);
        auto completion = replies.pop();
        assert(completion.kind == MPTReplyKind::scsiSuccess && completion.smid == smid);
        void *done = nullptr;
        assert(slots.complete(smid, done) && done == &task);
        ioc.write(MPI2_REPLY_POST_HOST_INDEX_OFFSET, replies.index());
    };
    memset(ioc.data(), 0x5a, 512);
    transfer(0x2a, 10, 1); // Only simulated memory is written.
    memset(ioc.data(), 0, 512);
    transfer(0x28, 10, 2);
    for (unsigned i = 0; i < 512; ++i) assert(ioc.data()[i] == 0x5a);
    memset(ioc.data(), 0xff, 512);
    transfer(0x28, 20, 2);
    for (unsigned i = 0; i < 512; ++i) assert(ioc.data()[i] == 0);
    puts("PASS SCSI submit, completion, simulated write/read and target isolation");
    // Exercise the real chain encoder and the simulated IOC's DMA walk.
    Segment scatter[] = {{ioc.dataAddress(), 128}, {ioc.dataAddress() + 128, 128},
                         {ioc.dataAddress() + 256, 256}};
    auto chainedTransfer = [&](uint8_t opcode, uint8_t direction) {
        uint8_t cdb[10]{};
        cdb[0] = opcode;
        cdb[8] = 1;
        MPI2_SCSI_IO_REQUEST request{};
        assert(MPTScsiRequestBuilder::build(request, 20, cdb, sizeof(cdb), lun,
            0, direction, 512, queues.senseBufferAddress(2), 96, scatter, 3,
            queues.chainBuffer(2), queues.chainBufferAddress(2), queues.chainBufferSize())
            == ScsiRequestBuildResult::success);
        uint16_t smid = 0;
        assert(submission.submit(&task, 20, request, 0, smid) == MPTSubmitResult::success);
        assert(smid == 2);
        auto reply = replies.pop();
        assert(reply.kind == MPTReplyKind::scsiSuccess && reply.smid == smid);
        void *done = nullptr;
        assert(slots.complete(smid, done) && done == &task);
        ioc.write(MPI2_REPLY_POST_HOST_INDEX_OFFSET, replies.index());
    };
    memset(ioc.data(), 0x37, 512);
    chainedTransfer(0x2a, 1);
    memset(ioc.data(), 0, 512);
    chainedTransfer(0x28, 2);
    for (unsigned i = 0; i < 512; ++i) assert(ioc.data()[i] == 0x37);
    puts("PASS chained scatter/gather DMA read/write");
    // Inject a SCSI CHECK CONDITION and decode the actual reply layout.
    uint8_t cdb[10]{};
    cdb[0] = 0x28;
    cdb[8] = 1;
    MPI2_SCSI_IO_REQUEST request{};
    assert(MPTScsiRequestBuilder::build(request, 10, cdb, sizeof(cdb), lun,
        0, 2, 512, queues.senseBufferAddress(2), 96, &segment, 1,
        nullptr, 0, 0) == ScsiRequestBuildResult::success);
    // Hold a real submitted request in the model, then abort it with a
    // high-priority task-management request.
    ioc.holdNextScsi();
    uint16_t held = 0;
    assert(submission.submit(&task, 10, request, 0, held) == MPTSubmitResult::success);
    assert(replies.pop().kind == MPTReplyKind::empty);
    MPI2_SCSI_TASK_MANAGE_REQUEST tm{};
    assert(MPTTaskManagement::build(tm, 10, MPI2_SCSITASKMGMT_TASKTYPE_ABORT_TASK, 0, held));
    auto postTM = [&]() {
        auto *frame = queues.requestFrame(1);
        memset(frame, 0, queues.requestFrameSizeBytes());
        memcpy(frame, &tm, sizeof(tm));
        MPI2_REQUEST_DESCRIPTOR_UNION descriptor{};
        assert(MPTTaskManagement::buildHighPriorityDescriptor(1, descriptor));
        assert(lease.begin());
        poster.post(descriptor);
    };
    postTM();
    auto aborted = replies.pop();
    MPTScsiCompletion abortedStatus{};
    assert(aborted.kind == MPTReplyKind::addressReply && aborted.smid == held);
    assert(MPTDecodeScsiReply(aborted.frame, queues.replyFrameSizeBytes(), abortedStatus));
    assert(abortedStatus.scsiStatus == MPI2_SCSI_STATUS_TASK_ABORTED);
    void *abortedTask = nullptr;
    assert(slots.complete(held, abortedTask) && abortedTask == &task);
    assert(replies.recycle(aborted));
    auto tmCompletion = replies.pop();
    MPI2_SCSI_TASK_MANAGE_REPLY tmReply{};
    assert(tmCompletion.kind == MPTReplyKind::addressReply && tmCompletion.smid == 1);
    assert(lease.acceptReply());
    assert(MPTTaskManagement::decodeReplyFor(tmCompletion.frame, queues.replyFrameSizeBytes(),
        10, tm.TaskType, tmReply) == MPTTaskManagementResult::success);
    assert(MPTTaskManagement::decodeReplyFor(tmCompletion.frame, queues.replyFrameSizeBytes(),
        20, tm.TaskType, tmReply) == MPTTaskManagementResult::malformedReply);
    assert(MPTTaskManagement::decodeReplyFor(tmCompletion.frame, queues.replyFrameSizeBytes(),
        10, MPI2_SCSITASKMGMT_TASKTYPE_TARGET_RESET, tmReply) == MPTTaskManagementResult::malformedReply);
    assert(replies.recycle(tmCompletion));
    ioc.rejectNextTM();
    postTM();
    tmCompletion = replies.pop();
    assert(tmCompletion.kind == MPTReplyKind::addressReply && lease.acceptReply());
    assert(MPTTaskManagement::decodeReplyFor(tmCompletion.frame, queues.replyFrameSizeBytes(),
        10, tm.TaskType, tmReply) == MPTTaskManagementResult::rejected);
    assert(replies.recycle(tmCompletion));
    ioc.write(MPI2_REPLY_POST_HOST_INDEX_OFFSET, replies.index());
    ioc.write(MPI2_REPLY_FREE_HOST_INDEX_OFFSET, queues.freeQueueIndex());
    puts("PASS high-priority abort, rejection and mismatched task-management replies");
    // More completions than ring entries, including address-reply recycling.
    for (unsigned i = 0; i < 1024; ++i) {
        transfer(0x28, 10, 2);
        if (i % 8 == 0) {
            ioc.failNextScsi();
            uint16_t id = 0;
            assert(submission.submit(&task, 10, request, 0, id) == MPTSubmitResult::success);
            auto reply = replies.pop();
            assert(reply.kind == MPTReplyKind::addressReply && reply.smid == id);
            assert(replies.recycle(reply));
            void *completed = nullptr;
            assert(slots.complete(id, completed) && completed == &task);
            ioc.write(MPI2_REPLY_POST_HOST_INDEX_OFFSET, replies.index());
            ioc.write(MPI2_REPLY_FREE_HOST_INDEX_OFFSET, queues.freeQueueIndex());
        }
    }
    assert(slots.activeCount() == 0 && replies.pop().kind == MPTReplyKind::empty);
    puts("PASS 1152 completions across reply-ring wraps");
    ioc.failNextScsi();
    uint16_t smid = 0;
    assert(submission.submit(&task, 10, request, 0, smid) == MPTSubmitResult::success);
    auto error = replies.pop();
    MPTScsiCompletion decoded{};
    assert(error.kind == MPTReplyKind::addressReply && error.smid == smid);
    assert(MPTDecodeScsiReply(error.frame, queues.replyFrameSizeBytes(), decoded));
    assert(MPTScsiReplyMatchesRequest(error.frame, queues.replyFrameSizeBytes(), 10, 512, 96));
    assert(!MPTScsiReplyMatchesRequest(error.frame, queues.replyFrameSizeBytes(), 20, 512, 96));
    auto corrupt = *static_cast<MPI2_SCSI_IO_REPLY *>(error.frame);
    corrupt.TransferCount = 513;
    assert(!MPTScsiReplyMatchesRequest(&corrupt, sizeof(corrupt), 10, 512, 96));
    corrupt.TransferCount = 0;
    corrupt.SenseCount = 97;
    assert(!MPTScsiReplyMatchesRequest(&corrupt, sizeof(corrupt), 10, 512, 96));
    assert(decoded.scsiStatus == 2 && MPTScsiStateAllowsCompletion(decoded.scsiState));
    assert(replies.recycle(error));
    void *done = nullptr;
    assert(slots.complete(smid, done) && done == &task);
    ioc.write(MPI2_REPLY_POST_HOST_INDEX_OFFSET, replies.index());
    ioc.write(MPI2_REPLY_FREE_HOST_INDEX_OFFSET, queues.freeQueueIndex());
    puts("PASS CHECK CONDITION reply and frame recycling");
    // A lost CONFIG reply must poison the transport and retain the slot until reset.
    ioc.dropNextRequest();
    MPI2_CONFIG_PAGE_SAS_DEV_0 page{};
    assert(config.readExtendedPageResult(MPI2_CONFIG_EXTPAGETYPE_SAS_DEVICE,
        MPI2_SASDEVICE0_PAGEVERSION, 0xffff, &page, sizeof(page)) == MPTConfigPageResult::failure);
    assert(config.poisoned() && slots.activeCount() == 1);
    puts("PASS missing CONFIG reply fails closed");
    assert(MPIMessageUnitResetToReady(ioc, 3, 3) == IOCResetResult::success);
    assert(initializer.releaseAfterConfirmedReset());
    replies.resetAfterConfirmedIOCReset();
    assert(slots.initialize(31, 2)); // Clear retained commands only after confirmed reset.
    assert(initializer.initialize(facts) == IOCInitResult::success);
    MPTConfigTransport<SimIOC, MPTQueues<SimDma>> recovered(ioc, queues, slots, replies, poster, ackSMID);
    SASDeviceDiscovery recoveredDiscovery(recovered);
    unsigned recoveredCount = 0;
    assert(recoveredDiscovery.enumerate([&](const SASDeviceRecord &) {
        ++recoveredCount; return true;
    }) && recoveredCount == 2);
    assert(MPIMessageUnitResetToReady(ioc, 3, 3) == IOCResetResult::success);
    assert(initializer.releaseAfterConfirmedReset());
    puts("PASS reset, DMA release, reinitialization and rediscovery");
    for (unsigned fault = 0; fault < 2; ++fault) {
        replies.resetAfterConfirmedIOCReset();
        assert(slots.initialize(31, 2));
        assert(initializer.initialize(facts) == IOCInitResult::success);
        MPTConfigTransport<SimIOC, MPTQueues<SimDma>> faulty(ioc, queues, slots, replies, poster, ackSMID);
        if (fault == 0) ioc.failNextAck(); else ioc.corruptNextEvent();
        assert(faulty.enableSASDiscovery());
        assert(!faulty.waitForDiscovery(10) && faulty.poisoned());
        assert(MPIMessageUnitResetToReady(ioc, 3, 3) == IOCResetResult::success);
        assert(initializer.releaseAfterConfirmedReset());
    }
    puts("PASS rejected event ACK and malformed event fail closed");
    for (unsigned fault = 1; fault <= 6; ++fault) {
        replies.resetAfterConfirmedIOCReset();
        assert(slots.initialize(31, 2));
        assert(initializer.initialize(facts) == IOCInitResult::success);
        MPTConfigTransport<SimIOC, MPTQueues<SimDma>> faulty(ioc, queues, slots, replies, poster, ackSMID);
        ioc.corruptNextConfig(fault);
        MPI2_CONFIG_PAGE_SAS_DEV_0 result{};
        assert(faulty.readExtendedPageResult(MPI2_CONFIG_EXTPAGETYPE_SAS_DEVICE,
            MPI2_SASDEVICE0_PAGEVERSION, 0xffff, &result, sizeof(result)) ==
            MPTConfigPageResult::failure);
        assert(faulty.poisoned() && slots.activeCount() == 1);
        assert(MPIMessageUnitResetToReady(ioc, 3, 3) == IOCResetResult::success);
        assert(initializer.releaseAfterConfirmedReset());
    }
    puts("PASS six corrupt CONFIG replies retain the slot until confirmed reset");
    // Exercise odd pool sizes and firmware frame sizes across credit counts.
    for (unsigned credits = 2; credits <= 64; ++credits) {
        for (unsigned extra = 0; extra < 4; ++extra) {
            MPI2_IOC_FACTS_REPLY varied = facts;
            varied.RequestCredit = credits;
            varied.IOCRequestFrameSize = 64 + extra;
            varied.ReplyFrameSize = 32 + extra;
            assert(queues.allocate(varied) == 0);
            assert(reinterpret_cast<uintptr_t>(queues.replyPostQueue()) % 16 == 0);
            assert(queues.configBufferAddress(1) % 16 == 0);
            queues.release();
        }
    }
    puts("PASS DMA alignment matrix: 252 credit/frame combinations");
}
