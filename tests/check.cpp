// SPDX-License-Identifier: BSD-2-Clause
#include <cassert>
#include <cstdio>
#include <vector>

#include "IOCFacts.hpp"
#include "IOCReset.hpp"
#include "MPTScsiReply.hpp"
#include "MPTScsiRequest.hpp"
#include "MPTTaskManagement.hpp"
#include "MPTRequestSlotLayout.hpp"
#include "MPTEventPolicy.hpp"
#include "MPTReadOnlyPolicy.hpp"
#include "MPTReplyQueue.hpp"
#include "MPTDmaLimits.hpp"
#include "MPTDmaRegion.hpp"
#include "MPTRegisterWindow.hpp"
#include "MPTConfigResult.hpp"
#include "SASDeviceDiscovery.hpp"
#include "SASDeviceTargetMap.hpp"
#include "MPTWriteAuthorization.hpp"
#include "MPTDeviceProfiles.hpp"
#include "MPTScsiSGE.hpp"

// The fake emits one reply halfword per acknowledgement, as the IOC does.
struct FakeIOC {
    uint32_t state = MPI2_IOC_STATE_READY;
    uint32_t initialState = MPI2_IOC_STATE_READY;
    std::vector<uint32_t> request;
    std::vector<uint16_t> reply = std::vector<uint16_t>(32);
    unsigned replyIndex = 0;
    unsigned sleeps = 0;
    unsigned writes = 0;
    bool started = false;
    bool ready = false;
    bool stall = false;
    bool lost = false;

    FakeIOC() {
        reply[0] = 0x0200;
        reply[1] = static_cast<uint16_t>((MPI2_FUNCTION_IOC_FACTS << 8) | 16);
        reply[12] = 256;
        reply[16] = 0x0700;
        reply[17] = 0x1400;
        reply[25] = 8; // IOC HighPriorityCredit, offset 0x32
        reply[26] = 1024;
    }

    uint32_t read(uint32_t offset) const {
        if (lost) {
            return UINT32_MAX;
        }
        if (offset == MPI2_HOST_INTERRUPT_STATUS_OFFSET) {
            return ready && !stall ? MPI2_HIS_IOC2SYS_DB_STATUS : 0;
        }
        assert(offset == MPI2_DOORBELL_OFFSET);
        if (!started) {
            return initialState;
        }
        if (replyIndex >= reply.size()) {
            return state;
        }
        return state | MPI2_DOORBELL_USED | reply[replyIndex];
    }

    void write(uint32_t offset, uint32_t value) {
        ++writes;
        if (offset == MPI2_HOST_INTERRUPT_STATUS_OFFSET) {
            assert(value == 0);
            if (request.size() == 3 && replyIndex < reply.size()) {
                ++replyIndex;
            }
            ready = request.size() == 3 && replyIndex <= reply.size();
            return;
        }

        assert(offset == MPI2_DOORBELL_OFFSET);
        if (!started) {
            assert(value == ((MPI2_FUNCTION_HANDSHAKE << 24) | (3U << 16)));
            started = true;
            ready = true;
        } else {
            request.push_back(value);
            ready = request.size() == 3;
        }
    }

    void pauseOneMillisecond() {
        ++sleeps;
    }
};

struct FakeSASPages {
    std::vector<MPI2_CONFIG_PAGE_SAS_DEV_0> pages;
    std::vector<uint32_t> addresses;
    size_t index = 0;
    size_t failAt = SIZE_MAX;

    MPTConfigPageResult readExtendedPageResult(uint8_t, uint8_t,
        uint32_t address, void *output, size_t capacity) {
        addresses.push_back(address);
        if (index == failAt || capacity < sizeof(MPI2_CONFIG_PAGE_SAS_DEV_0))
            return MPTConfigPageResult::failure;
        if (index >= pages.size()) return MPTConfigPageResult::endOfEnumeration;
        memcpy(output, &pages[index++], sizeof(MPI2_CONFIG_PAGE_SAS_DEV_0));
        return MPTConfigPageResult::success;
    }
};

struct FakeResetRegisters {
    uint32_t status = 0;
    uint32_t state = MPI2_IOC_STATE_READY;
    uint32_t stateAfterReset = MPI2_IOC_STATE_READY;
    bool unavailable = false;
    uint32_t resetWrite = 0;
    unsigned sleeps = 0;

    uint32_t read(uint32_t offset) const {
        if (unavailable) return UINT32_MAX;
        if (offset == MPI2_HOST_INTERRUPT_STATUS_OFFSET) return status;
        assert(offset == MPI2_DOORBELL_OFFSET);
        return state;
    }
    void write(uint32_t offset, uint32_t value) {
        assert(offset == MPI2_DOORBELL_OFFSET);
        resetWrite = value;
        state = stateAfterReset;
    }
    void pauseOneMillisecond() { ++sleeps; }
};

struct FakeDiagnosticRegisters {
    uint32_t doorbell = MPI2_IOC_STATE_FAULT | 0x0501;
    uint32_t diagnostic = 0;
    unsigned sleeps = 0, sequences = 0, position = 0, resets = 0;
    bool unlock = true, recover = true;
    uint32_t read(uint32_t offset) const {
        if (offset == MPI2_DOORBELL_OFFSET) return doorbell;
        if (offset == MPI2_HOST_DIAGNOSTIC_OFFSET) return diagnostic;
        assert(false); return UINT32_MAX;
    }
    void write(uint32_t offset, uint32_t value) {
        if (offset == MPI2_HOST_INTERRUPT_STATUS_OFFSET) { assert(value == 0); return; }
        if (offset == MPI2_WRITE_SEQUENCE_OFFSET) {
            static constexpr uint8_t expected[] = {0, 15, 4, 11, 2, 7, 13};
            if (position == 7) { assert(value == 0); position = 0; return; }
            assert(value == expected[position]);
            ++position;
            if (position == 7) {
                ++sequences;
                if (unlock) diagnostic |= MPI2_DIAG_DIAG_WRITE_ENABLE;
                else position = 0;
            }
            return;
        }
        assert(offset == MPI2_HOST_DIAGNOSTIC_OFFSET && (value & MPI2_DIAG_RESET_ADAPTER));
        ++resets;
        if (recover) { diagnostic &= ~MPI2_DIAG_RESET_ADAPTER; doorbell = MPI2_IOC_STATE_READY; }
        else diagnostic = value;
    }
    void pauseOneMillisecond() { ++sleeps; }
};

struct TestDmaSegment {
    uint64_t fIOVMAddr = 0;
    uint64_t fLength = 0;
};

static MPI2_CONFIG_PAGE_SAS_DEV_0 sasPage(uint16_t handle, uint32_t deviceInfo,
                                           uint16_t flags, uint8_t access = 0) {
    MPI2_CONFIG_PAGE_SAS_DEV_0 page{};
    page.DevHandle = OSSwapHostToLittleInt16(handle);
    page.DeviceInfo = OSSwapHostToLittleInt32(deviceInfo);
    page.Flags = OSSwapHostToLittleInt16(flags);
    page.AccessStatus = access;
    return page;
}

static SASDeviceRecord sasRecord(uint16_t handle, uint64_t address) {
    SASDeviceRecord record{};
    record.handle = handle;
    record.sasAddress = address;
    record.deviceInfo = MPI2_SAS_DEVICE_INFO_END_DEVICE;
    record.flags = MPI2_SAS_DEVICE0_FLAGS_DEVICE_PRESENT;
    record.accessStatus = MPI2_SAS_DEVICE0_ASTATUS_NO_ERRORS;
    record.endDevice = true;
    record.present = true;
    return record;
}

struct FakeReplyRing {
    unsigned replyFrameSizeBytes() const { return 128; }
    bool syncForCPU(const void *, size_t) const { return true; }
    bool syncForDevice(const void *, size_t) const { return true; }
    uint64_t entries[4] = {UINT64_MAX, UINT64_MAX, UINT64_MAX, UINT64_MAX};
    unsigned postQueueDepth() const { return 4; }
    MPI2_REPLY_DESCRIPTORS_UNION *replyPostQueue() {
        return reinterpret_cast<MPI2_REPLY_DESCRIPTORS_UNION *>(entries);
    }
    bool resolveReplyFrame(uint32_t, void *&) { return false; }
    bool recycleReplyFrame(uint32_t) { return false; }
    void postSuccess(unsigned index, uint16_t smid) {
        MPI2_REPLY_DESCRIPTORS_UNION descriptor{};
        descriptor.Default.ReplyFlags = MPI2_RPY_DESCRIPT_FLAGS_SCSI_IO_SUCCESS;
        descriptor.Default.DescriptorTypeDependent1 = OSSwapHostToLittleInt16(smid);
        memcpy(&entries[index], &descriptor, sizeof(descriptor));
    }
};

int main() {
    {
        FakeDiagnosticRegisters ok;
        assert(MPIDiagnosticResetFaultToReady(ok, 2, 3) == IOCDiagnosticResetResult::success);
        assert(ok.resets == 1 && ok.sleeps == 356 && ok.position == 0);
        FakeDiagnosticRegisters locked;
        locked.unlock = false;
        assert(MPIDiagnosticResetFaultToReady(locked, 2, 3) == IOCDiagnosticResetResult::unlockTimeout);
        assert(locked.resets == 0 && locked.sleeps == 200);
        FakeDiagnosticRegisters stuck;
        stuck.recover = false;
        assert(MPIDiagnosticResetFaultToReady(stuck, 2, 3) == IOCDiagnosticResetResult::resetTimeout);
        assert(stuck.resets == 1);
        FakeDiagnosticRegisters peer;
        peer.doorbell |= MPI2_WHOINIT_PCI_PEER << MPI2_DOORBELL_WHO_INIT_SHIFT;
        assert(MPIDiagnosticResetFaultToReady(peer, 2, 3) == IOCDiagnosticResetResult::unsafeState);
        assert(peer.sequences == 0 && peer.resets == 0);
    }
    {
        MPTScsiDmaSegment segments[kMPT2MaximumSGLSegments]{};
        uint32_t count = 99;
        assert(MPTSplitContiguousSCSIDMA(0x100000, 1, segments,
            kMPT2MaximumSGLSegments, count));
        assert(count == 1 && segments[0].fIOVMAddr == 0x100000 &&
               segments[0].fLength == 1);
        assert(MPTSplitContiguousSCSIDMA(0x200000,
            kMPT2MaximumSGLSegmentBytes + 1, segments,
            kMPT2MaximumSGLSegments, count));
        assert(count == 2 && segments[0].fLength == 65536 &&
               segments[1].fIOVMAddr == 0x210000 && segments[1].fLength == 1);
        assert(MPTSplitContiguousSCSIDMA(0x300000,
            kMPT2MaximumSCSITransferBytes, segments,
            kMPT2MaximumSGLSegments, count));
        assert(count == kMPT2MaximumSGLSegments &&
               segments[count - 1].fIOVMAddr == 0x370000 &&
               segments[count - 1].fLength == kMPT2MaximumSGLSegmentBytes);
        assert(!MPTSplitContiguousSCSIDMA(0x400000,
            kMPT2MaximumSCSITransferBytes + 1, segments,
            kMPT2MaximumSGLSegments, count) && count == 0);
        assert(!MPTSplitContiguousSCSIDMA(0, 1, segments,
            kMPT2MaximumSGLSegments, count) && count == 0);
        assert(!MPTSplitContiguousSCSIDMA(UINT64_MAX - 4, 8, segments,
            kMPT2MaximumSGLSegments, count) && count == 0);
        assert(!MPTSplitContiguousSCSIDMA(0x500000,
            kMPT2MaximumSCSITransferBytes, segments,
            kMPT2MaximumSGLSegments - 1, count) && count == 0);
    }
    for (size_t i = 0; i < kMPT2ControllerProfileCount; ++i) {
        const auto &profile = kMPT2ControllerProfiles[i];
        const uint32_t identity = (static_cast<uint32_t>(profile.deviceID) << 16) |
                                  profile.vendorID;
        assert(MPT2ProfileForPCIIdentity(identity) == &profile);
    }
    assert(MPT2ProfileForPCIIdentity(0x00721000)->family == MPT2ControllerFamily::sas2008);
    assert(MPT2ProfileForPCIIdentity(0x00971000) == nullptr); // SAS3008 uses MPR/MPI 2.5.
    assert(MPT2ProfileForPCIIdentity(0x007e1000) == nullptr); // SSS6200 is not a SAS HBA.
    assert(MPT2ProfileForPCIIdentity(0x00721001) == nullptr); // Reject non-LSI vendors.

    {
        alignas(16) uint8_t first[64]{};
        alignas(16) uint8_t second[64]{};
        const MPTDmaRegion firstRegion{first, 0x100000, sizeof(first)};
        const MPTDmaRegion secondRegion{second, 0x200000, sizeof(second)};
        assert(firstRegion.valid() && secondRegion.valid());
        assert(firstRegion.deviceAddressFor(first + 16, 16) == 0x100010);
        assert(secondRegion.deviceAddressFor(second + 16, 16) == 0x200010);
        assert(firstRegion.deviceAddressFor(first + 63, 2) == 0);
        assert(firstRegion.deviceAddressFor(second, 1) == 0);
    }
    static_assert(!MPTRegisterWindowFits(0xC7) && MPTRegisterWindowFits(0xC8),
                  "Register window must include the complete request post register");
    static_assert(MPTRegisterWindowFits(65536), "H200 BAR1 window");
    static_assert(MPTConfigPageFits(14, 4096, 56), "Known page");
    static_assert(MPTConfigPageFits(16, 4096, 56), "Extended page prefix");
    static_assert(!MPTConfigPageFits(13, 4096, 56), "Truncated page");
    static_assert(!MPTConfigPageFits(1025, 4096, 56), "Oversized page");
    assert(MPTIsSASDeviceEnumerationEnd(MPI2_IOCSTATUS_CONFIG_INVALID_PAGE,
        MPI2_CONFIG_EXTPAGETYPE_SAS_DEVICE, 0xffff));
    assert(!MPTIsSASDeviceEnumerationEnd(MPI2_IOCSTATUS_CONFIG_INVALID_PAGE,
        MPI2_CONFIG_EXTPAGETYPE_SAS_DEVICE, MPI2_SAS_DEVICE_PGAD_FORM_HANDLE | 1));
    static_assert(MPTMaxSegmentsForChainDepth(0) == 1, "No chain credit");
    static_assert(MPTMaxSegmentsForChainDepth(1) == 341, "One chain buffer");
    FakeReplyRing ring;
    MPTReplyQueue<FakeReplyRing> replyQueue(ring);
    ring.postSuccess(0, 7);
    assert(replyQueue.pop().smid == 7 && replyQueue.index() == 1);
    // A confirmed reset replaces the ring and restarts the IOC producer at zero.
    ring.postSuccess(0, 9);
    replyQueue.resetAfterConfirmedIOCReset();
    const auto afterReset = replyQueue.pop();
    assert(afterReset.kind == MPTReplyKind::scsiSuccess && afterReset.smid == 9 &&
           replyQueue.index() == 1);
    static_assert(kSASInitiatorIdentifier == 0, "initiator ID contract");
    static_assert(kSASFirstTargetIdentifier == kSASInitiatorIdentifier + 1,
                  "first SAS target must not alias the initiator");
    static_assert(kSASHighestTargetIdentifier == 127,
                  "SAS target range must fit the controller map");
    SASDeviceRecord oldMap[128]{};
    SASDeviceList firstScan;
    assert(firstScan.append(sasRecord(10, 0x5000000000000001ULL)));
    assert(firstScan.append(sasRecord(11, 0x5000000000000002ULL)));
    SASDeviceRecord mapped[128]{};
    assert(SASDeviceTargetMap::rebuild(oldMap, firstScan, mapped));
    assert(mapped[1].sasAddress == 0x5000000000000001ULL &&
           mapped[2].sasAddress == 0x5000000000000002ULL &&
           SASDeviceTargetMap::highWaterMark(mapped) == 3);
    SASDeviceList reorderedScan;
    assert(reorderedScan.append(sasRecord(21, 0x5000000000000002ULL)));
    assert(reorderedScan.append(sasRecord(22, 0x5000000000000001ULL)));
    assert(reorderedScan.append(sasRecord(23, 0x5000000000000003ULL)));
    SASDeviceRecord remapped[128]{};
    assert(SASDeviceTargetMap::rebuild(mapped, reorderedScan, remapped));
    assert(remapped[1].sasAddress == 0x5000000000000001ULL &&
           remapped[1].handle == 22 && remapped[2].handle == 21 &&
           remapped[3].sasAddress == 0x5000000000000003ULL);
    SASDeviceList removedScan;
    assert(removedScan.append(sasRecord(31, 0x5000000000000002ULL)));
    assert(removedScan.append(sasRecord(32, 0x5000000000000003ULL)));
    assert(SASDeviceTargetMap::rebuild(remapped, removedScan, mapped));
    assert(!mapped[1].eligibleSCSITarget() && mapped[2].handle == 31 &&
           mapped[3].handle == 32);
    SASDeviceList duplicateScan;
    assert(duplicateScan.append(sasRecord(40, 0x5000000000000004ULL)));
    assert(duplicateScan.append(sasRecord(41, 0x5000000000000004ULL)));
    assert(!SASDeviceTargetMap::rebuild(mapped, duplicateScan, remapped));
    bool usedIDs[128]{};
    usedIDs[1] = usedIDs[2] = usedIDs[3] = true;
    SASDeviceList newScan;
    assert(newScan.append(sasRecord(50, 0x5000000000000009ULL)));
    assert(SASDeviceTargetMap::rebuild(mapped, newScan, remapped, usedIDs));
    assert(!remapped[1].eligibleSCSITarget() && remapped[4].handle == 50);
    for (unsigned target = 1; target < 128; ++target) usedIDs[target] = true;
    assert(!SASDeviceTargetMap::rebuild(mapped, newScan, remapped, usedIDs));
    assert(MPTParseWritableSASAddress("5000abcdef123456", 16) == 0x5000abcdef123456ULL);
    assert(!MPTParseWritableSASAddress("5000abcdef12345z", 16));
    assert(!MPTParseWritableSASAddress("5000abcdef123456", 15));
    assert(!MPTParseWritableSASAddress("0000000000000000", 16));
    SASDeviceList fullTargetList;
    for (unsigned target = 0; target < kSASMaximumTargets; ++target) {
        assert(fullTargetList.append(sasRecord(static_cast<uint16_t>(target + 1),
            0x5000000000001000ULL + target)));
    }
    assert(fullTargetList.count == kSASMaximumTargets &&
           !fullTargetList.append(sasRecord(500, 0x5000000000002000ULL)));
    MPI2_IOC_FACTS_REPLY facts{};
    FakeIOC valid;
    assert(IOCFactsReader(valid).read(facts) == FactsResult::success);
    assert((valid.request == std::vector<uint32_t>{MPI2_FUNCTION_IOC_FACTS << 24, 0, 0}));
    assert(facts.FWVersion.Struct.Major == 20 && facts.FWVersion.Struct.Unit == 7);
    assert(facts.RequestCredit == 256 && facts.HighPriorityCredit == 8 &&
           facts.MaxReplyDescriptorPostQueueDepth == 1024);
    MPTRequestSlotLayout requestLayout{};
    assert(MPTRequestSlotLayout::make(facts, requestLayout));
    assert(requestLayout.normalCreditCount == 64 &&
           requestLayout.highPriorityCreditCount == 1 &&
           requestLayout.totalFrameCount == 65 &&
           requestLayout.normalTaskCount == 63 &&
           requestLayout.taskManagementSMID == 1 &&
           requestLayout.firstNormalSMID == 2 &&
           requestLayout.eventAckSMID == 65);
    MPI2_IOC_FACTS_REPLY noHighPriorityCredits = facts;
    noHighPriorityCredits.HighPriorityCredit = 0;
    assert(!MPTRequestSlotLayout::make(noHighPriorityCredits, requestLayout));
    MPI2_IOC_FACTS_REPLY oneNormalCredit = facts;
    oneNormalCredit.RequestCredit = 1;
    assert(!MPTRequestSlotLayout::make(oneNormalCredit, requestLayout));

    FakeIOC extended;
    extended.reply.resize(36);
    extended.reply[1] += 2;
    assert(IOCFactsReader(extended).read(facts) == FactsResult::success);
    assert(extended.replyIndex == 36);

    FakeIOC shortReply;
    shortReply.reply.resize(10);
    shortReply.reply[1] = (MPI2_FUNCTION_IOC_FACTS << 8) | 5;
    assert(IOCFactsReader(shortReply).read(facts) == FactsResult::badReply);

    FakeIOC rejected;
    rejected.reply[7] = 1;
    assert(IOCFactsReader(rejected).read(facts) == FactsResult::firmwareError);

    FakeIOC wrongFunction;
    wrongFunction.reply[1] = (MPI2_FUNCTION_IOC_INIT << 8) | 16;
    assert(IOCFactsReader(wrongFunction).read(facts) == FactsResult::badReply);

    FakeIOC operational;
    operational.initialState = MPI2_IOC_STATE_OPERATIONAL;
    assert(IOCFactsReader(operational).read(facts) == FactsResult::notReady);
    assert(operational.writes == 0);

    FakeIOC busy;
    busy.initialState |= MPI2_DOORBELL_USED;
    assert(IOCFactsReader(busy).read(facts) == FactsResult::busy);
    assert(busy.writes == 0);

    FakeIOC disconnected;
    disconnected.lost = true;
    assert(IOCFactsReader(disconnected).read(facts) == FactsResult::unavailable);
    assert(disconnected.writes == 0);

    FakeIOC stalled;
    stalled.stall = true;
    assert(IOCFactsReader(stalled).read(facts) == FactsResult::timeout);
    assert(stalled.sleeps == 2000);

    FakeIOC fault;
    fault.state = MPI2_IOC_STATE_FAULT;
    assert(IOCFactsReader(fault).read(facts) == FactsResult::fault);

    FakeSASPages sasPages;
    sasPages.pages = {
        sasPage(5, 0, MPI2_SAS_DEVICE0_FLAGS_DEVICE_PRESENT), // expander
        sasPage(9, MPI2_SAS_DEVICE_INFO_END_DEVICE,
                MPI2_SAS_DEVICE0_FLAGS_DEVICE_PRESENT)
    };
    unsigned sasCount = 0;
    SASDeviceDiscovery<FakeSASPages> sasDiscovery(sasPages);
    const bool sasRead = sasDiscovery.enumerate([&](const SASDeviceRecord &record) {
        ++sasCount;
        assert(record.handle == 9 && record.endDevice && record.present);
        return true;
    }, 8);
    assert(sasRead && sasCount == 1);
    assert(sasDiscovery.pagesVisited() == 3);
    assert(sasPages.addresses.size() == 3 &&
           sasPages.addresses[0] == 0xFFFFU &&
           sasPages.addresses[1] == 5 && sasPages.addresses[2] == 9);
    FakeSASPages failedSASPages;
    failedSASPages.failAt = 0;
    SASDeviceDiscovery<FakeSASPages> failedSASDiscovery(failedSASPages);
    assert(!failedSASDiscovery.enumerate([](const SASDeviceRecord &) { return true; }, 8));
    FakeSASPages emptySASPages;
    SASDeviceDiscovery<FakeSASPages> emptySASDiscovery(emptySASPages);
    unsigned emptyCount = 0;
    assert(emptySASDiscovery.enumerate([&](const SASDeviceRecord &) {
        ++emptyCount;
        return true;
    }, 8));
    assert(emptyCount == 0 && emptySASPages.addresses.size() == 1 &&
           emptySASPages.addresses[0] == 0xFFFFU);
    assert(emptySASDiscovery.pagesVisited() == 1);

    FakeSASPages expandedTopology;
    for (uint16_t handle = 1; handle <= 130; ++handle) {
        expandedTopology.pages.push_back(sasPage(
            handle, 0, MPI2_SAS_DEVICE0_FLAGS_DEVICE_PRESENT));
    }
    expandedTopology.pages.push_back(sasPage(
        140, MPI2_SAS_DEVICE_INFO_END_DEVICE,
        MPI2_SAS_DEVICE0_FLAGS_DEVICE_PRESENT));
    unsigned expandedTargetCount = 0;
    SASDeviceDiscovery<FakeSASPages> expandedDiscovery(expandedTopology);
    assert(expandedDiscovery.enumerate([&](const SASDeviceRecord &record) {
        ++expandedTargetCount;
        return record.handle == 140;
    }));
    assert(expandedTargetCount == 1 && expandedTopology.addresses.size() == 132);
    assert(expandedDiscovery.pagesVisited() == 132);

    FakeSASPages repeatedHandleTopology;
    repeatedHandleTopology.pages = {
        sasPage(5, 0, MPI2_SAS_DEVICE0_FLAGS_DEVICE_PRESENT),
        sasPage(5, 0, MPI2_SAS_DEVICE0_FLAGS_DEVICE_PRESENT)
    };
    SASDeviceDiscovery<FakeSASPages> repeatedHandleDiscovery(repeatedHandleTopology);
    assert(!repeatedHandleDiscovery.enumerate(
        [](const SASDeviceRecord &) { return true; }, 8));
    assert(repeatedHandleDiscovery.pagesVisited() == 2);

    MPI2_SCSI_IO_REPLY scsiReply{};
    scsiReply.Function = MPI2_FUNCTION_SCSI_IO_REQUEST;
    scsiReply.MsgLength = sizeof(scsiReply) / 4;
    scsiReply.IOCStatus = OSSwapHostToLittleInt16(MPI2_IOCSTATUS_SUCCESS);
    scsiReply.TransferCount = OSSwapHostToLittleInt32(4096);
    MPTScsiCompletion scsiCompletion{};
    assert(MPTDecodeScsiReply(&scsiReply, sizeof(scsiReply), scsiCompletion));
    assert(scsiCompletion.iocStatus == MPI2_IOCSTATUS_SUCCESS &&
           scsiCompletion.transferCount == 4096);
    assert(MPTScsiIOCStatusAllowsCompletion(MPI2_IOCSTATUS_SUCCESS));
    assert(MPTScsiIOCStatusAllowsCompletion(MPI2_IOCSTATUS_SCSI_RECOVERED_ERROR));
    assert(MPTScsiIOCStatusAllowsCompletion(MPI2_IOCSTATUS_SCSI_DATA_UNDERRUN));
    assert(!MPTScsiIOCStatusAllowsCompletion(MPI2_IOCSTATUS_SCSI_DATA_OVERRUN));
    assert(MPTScsiStateAllowsCompletion(0));
    assert(!MPTScsiStateAllowsCompletion(MPI2_SCSI_STATE_NO_SCSI_STATUS));
    assert(!MPTScsiStateAllowsCompletion(MPI2_SCSI_STATE_TERMINATED));
    assert(!MPTScsiStateAllowsCompletion(MPI2_SCSI_STATE_AUTOSENSE_FAILED));
    assert(!MPTDecodeScsiReply(&scsiReply, sizeof(scsiReply) - 1, scsiCompletion));
    scsiReply.MsgLength = 0xff;
    assert(!MPTDecodeScsiReply(&scsiReply, sizeof(scsiReply), scsiCompletion));

    uint8_t lun[8]{};
    uint8_t cdb[32]{};
    cdb[0] = 0x28;
    MPI2_SCSI_IO_REQUEST scsiRequest{};
    auto *noSegments = static_cast<const TestDmaSegment *>(nullptr);
    assert(MPTScsiRequestBuilder::build(scsiRequest, 0x123, cdb, 10, lun,
        0, 0, 0, 0x1000, 96, noSegments, 0, nullptr, 0, 0) ==
        ScsiRequestBuildResult::success);
    assert(OSSwapLittleToHostInt16(scsiRequest.DevHandle) == 0x123 &&
           scsiRequest.SGLOffset0 == 24 &&
           OSSwapLittleToHostInt32(scsiRequest.Control) ==
               (MPI2_SCSIIO_CONTROL_NODATATRANSFER | MPI2_SCSIIO_CONTROL_SIMPLEQ));
    TestDmaSegment oneSegment{0x12345000, 4096};
    assert(MPTScsiRequestBuilder::build(scsiRequest, 0x123, cdb, 10, lun,
        0, 2, 4096, 0x1000, 96, &oneSegment, 1, nullptr, 0, 0) ==
        ScsiRequestBuildResult::success);
    const uint32_t oneFlags = OSSwapLittleToHostInt32(
        scsiRequest.SGL.MpiSimple.FlagsLength);
    assert(OSSwapLittleToHostInt32(scsiRequest.DataLength) == 4096 &&
           (oneFlags & (MPI2_SGE_FLAGS_64_BIT_ADDRESSING << MPI2_SGE_FLAGS_SHIFT)) &&
           (oneFlags & (MPI2_SGE_FLAGS_LAST_ELEMENT << MPI2_SGE_FLAGS_SHIFT)) &&
           !(oneFlags & (MPI2_SGE_FLAGS_HOST_TO_IOC << MPI2_SGE_FLAGS_SHIFT)) &&
           OSSwapLittleToHostInt32(scsiRequest.SGL.MpiSimple.u.Address64.Low) ==
               0x12345000);
    TestDmaSegment chainSegments[2]{{0x200000, 2048}, {0x300000, 2048}};
    uint8_t chainBuffer[4096]{};
    assert(MPTScsiRequestBuilder::build(scsiRequest, 0x123, cdb, 10, lun,
        1, 1, 4096, 0x1000, 96, chainSegments, 2,
        chainBuffer, 0x400000, sizeof(chainBuffer)) == ScsiRequestBuildResult::success);
    assert((scsiRequest.SGL.MpiChain.Flags & MPI2_SGE_FLAGS_CHAIN_ELEMENT) &&
           OSSwapLittleToHostInt16(scsiRequest.SGL.MpiChain.Length) ==
               2 * sizeof(MPI2_SGE_SIMPLE64));
    auto *chainEntries = reinterpret_cast<MPI2_SGE_SIMPLE_UNION *>(chainBuffer);
    const uint32_t lastChainFlags = OSSwapLittleToHostInt32(
        chainEntries[1].FlagsLength);
    assert((lastChainFlags & (MPI2_SGE_FLAGS_LAST_ELEMENT << MPI2_SGE_FLAGS_SHIFT)) &&
           (lastChainFlags & (MPI2_SGE_FLAGS_HOST_TO_IOC << MPI2_SGE_FLAGS_SHIFT)));
    std::vector<TestDmaSegment> maximumChainSegments(341);
    uint64_t maximumChainLength = 0;
    for (size_t index = 0; index < maximumChainSegments.size(); ++index) {
        maximumChainSegments[index] = {
            0x800000ULL + static_cast<uint64_t>(index) * 4096ULL, 512};
        maximumChainLength += maximumChainSegments[index].fLength;
    }
    uint8_t maximumChainBuffer[4096]{};
    assert(MPTScsiRequestBuilder::build(scsiRequest, 0x123, cdb, 10, lun,
        1, 1, maximumChainLength, 0x1000, 96, maximumChainSegments.data(),
        static_cast<uint32_t>(maximumChainSegments.size()), maximumChainBuffer,
        0x500000, sizeof(maximumChainBuffer)) == ScsiRequestBuildResult::success);
    assert(OSSwapLittleToHostInt16(scsiRequest.SGL.MpiChain.Length) ==
           341 * sizeof(MPI2_SGE_SIMPLE64));
    auto *maximumChainEntries =
        reinterpret_cast<MPI2_SGE_SIMPLE_UNION *>(maximumChainBuffer);
    assert(OSSwapLittleToHostInt32(maximumChainEntries[340].FlagsLength) &
           (MPI2_SGE_FLAGS_LAST_ELEMENT << MPI2_SGE_FLAGS_SHIFT));
    assert(MPTScsiRequestBuilder::build(scsiRequest, 0x123, cdb, 32, lun,
        0, 0, 0, 0x1000, 96, noSegments, 0, nullptr, 0, 0) ==
        ScsiRequestBuildResult::success);
    assert(((OSSwapLittleToHostInt32(scsiRequest.Control) &
             MPI2_SCSIIO_CONTROL_ADDCDBLEN_MASK) >>
            MPI2_SCSIIO_CONTROL_ADDCDBLEN_SHIFT) == 4);
    assert(MPTScsiRequestBuilder::build(scsiRequest, 0x123, cdb, 10, lun,
        0, 2, 4096, 0x1000, 96, &oneSegment, 1, nullptr, 0, 0) ==
        ScsiRequestBuildResult::success);
    oneSegment.fLength = 1024;
    assert(MPTScsiRequestBuilder::build(scsiRequest, 0x123, cdb, 10, lun,
        0, 2, 4096, 0x1000, 96, &oneSegment, 1, nullptr, 0, 0) ==
        ScsiRequestBuildResult::invalidArgument);
    assert(MPTScsiRequestBuilder::build(scsiRequest, 0x123, cdb, 10, nullptr,
        0, 2, 4096, 0x1000, 96, &oneSegment, 1, nullptr, 0, 0) ==
        ScsiRequestBuildResult::invalidArgument);
    oneSegment.fLength = 4096;
    oneSegment.fIOVMAddr = UINT64_MAX - 100;
    assert(MPTScsiRequestBuilder::build(scsiRequest, 0x123, cdb, 10, lun,
        0, 2, 4096, 0x1000, 96, &oneSegment, 1, nullptr, 0, 0) ==
        ScsiRequestBuildResult::invalidArgument);

    FakeResetRegisters resetOK;
    assert(MPIMessageUnitResetToReady(resetOK, 3, 3) == IOCResetResult::success);
    assert(resetOK.resetWrite ==
        (MPI2_FUNCTION_IOC_MESSAGE_UNIT_RESET << MPI2_DOORBELL_FUNCTION_SHIFT));
    FakeResetRegisters resetAckTimeout;
    resetAckTimeout.status = MPI2_HIS_SYS2IOC_DB_STATUS;
    assert(MPIMessageUnitResetToReady(resetAckTimeout, 3, 3) ==
           IOCResetResult::handshakeTimeout);
    assert(resetAckTimeout.sleeps == 3);
    FakeResetRegisters resetReadyTimeout;
    resetReadyTimeout.stateAfterReset = MPI2_IOC_STATE_OPERATIONAL;
    assert(MPIMessageUnitResetToReady(resetReadyTimeout, 3, 2) ==
           IOCResetResult::readyTimeout);
    FakeResetRegisters resetFault;
    resetFault.stateAfterReset = MPI2_IOC_STATE_FAULT;
    assert(MPIMessageUnitResetToReady(resetFault, 3, 2) == IOCResetResult::fault);
    FakeResetRegisters recoveredFault;
    recoveredFault.state = MPI2_IOC_STATE_FAULT | 0x0501;
    uint16_t observedFaultCode = 0;
    assert(MPIRecoverFaultedIOCToReady(recoveredFault, &observedFaultCode, 3, 3) ==
           IOCFaultRecoveryResult::recovered);
    assert(observedFaultCode == 0x0501 &&
           (recoveredFault.state & MPI2_IOC_STATE_MASK) == MPI2_IOC_STATE_READY);
    assert(MPIRecoverFaultedIOCToReady(resetOK) == IOCFaultRecoveryResult::notFaulted);
    FakeResetRegisters peerOwnedFault;
    peerOwnedFault.state = MPI2_IOC_STATE_FAULT | (MPI2_WHOINIT_PCI_PEER <<
        MPI2_DOORBELL_WHO_INIT_SHIFT) | 0x0501;
    assert(MPIRecoverFaultedIOCToReady(peerOwnedFault) == IOCFaultRecoveryResult::peerOwned);
    assert(peerOwnedFault.resetWrite == 0);

    MPI2_SCSI_TASK_MANAGE_REQUEST tmRequest{};
    assert(MPTTaskManagement::build(tmRequest, 0x123,
        MPI2_SCSITASKMGMT_TASKTYPE_ABORT_TASK, 7, 42));
    assert(OSSwapLittleToHostInt16(tmRequest.DevHandle) == 0x123 &&
           tmRequest.TaskMID == 42 && tmRequest.LUN[0] == 0 && tmRequest.LUN[1] == 7);
    assert(MPTTaskManagement::build(tmRequest, 0x123,
        MPI2_SCSITASKMGMT_TASKTYPE_LOGICAL_UNIT_RESET, 0x1234));
    assert(tmRequest.LUN[0] == 0x52 && tmRequest.LUN[1] == 0x34);
    assert(MPTTaskManagement::build(tmRequest, 0x123,
        MPI2_SCSITASKMGMT_TASKTYPE_LOGICAL_UNIT_RESET, 0x123456));
    assert(tmRequest.LUN[0] == 0xD2 && tmRequest.LUN[1] == 0x12 &&
           tmRequest.LUN[2] == 0x34 && tmRequest.LUN[3] == 0x56);
    assert(MPTTaskManagement::build(tmRequest, 0x123,
        MPI2_SCSITASKMGMT_TASKTYPE_LOGICAL_UNIT_RESET,
        MPTTaskManagement::kMaximumLogicalUnitNumber));
    assert(tmRequest.LUN[0] == 0xD2 && tmRequest.LUN[1] == 0xFF &&
           tmRequest.LUN[2] == 0xFF && tmRequest.LUN[3] == 0xFF);
    assert(!MPTTaskManagement::build(tmRequest, 0x123,
        MPI2_SCSITASKMGMT_TASKTYPE_LOGICAL_UNIT_RESET,
        MPTTaskManagement::kMaximumLogicalUnitNumber + 1));
    assert(!MPTTaskManagement::build(tmRequest, 0,
        MPI2_SCSITASKMGMT_TASKTYPE_ABORT_TASK, 0, 1));
    MPI2_REQUEST_DESCRIPTOR_UNION tmDescriptor{};
    assert(MPTTaskManagement::buildHighPriorityDescriptor(257, tmDescriptor));
    assert(tmDescriptor.HighPriority.RequestFlags ==
               MPI2_REQ_DESCRIPT_FLAGS_HIGH_PRIORITY &&
           OSSwapLittleToHostInt16(tmDescriptor.HighPriority.SMID) == 257);
    assert(!MPTTaskManagement::buildHighPriorityDescriptor(0, tmDescriptor));
    MPI2_SCSI_TASK_MANAGE_REPLY tmReply{};
    tmReply.Function = MPI2_FUNCTION_SCSI_TASK_MGMT;
    tmReply.MsgLength = sizeof(tmReply) / 4;
    tmReply.IOCStatus = OSSwapHostToLittleInt16(MPI2_IOCSTATUS_SUCCESS);
    tmReply.ResponseCode = MPI2_SCSITASKMGMT_RSP_TM_COMPLETE;
    MPI2_SCSI_TASK_MANAGE_REPLY decodedTM{};
    assert(MPTTaskManagement::decodeReply(&tmReply, sizeof(tmReply), decodedTM) ==
           MPTTaskManagementResult::success);
    tmReply.ResponseCode = MPI2_SCSITASKMGMT_RSP_TM_FAILED;
    assert(MPTTaskManagement::decodeReply(&tmReply, sizeof(tmReply), decodedTM) ==
           MPTTaskManagementResult::rejected);

    uint32_t eventMask[MPI2_EVENT_NOTIFY_EVENTMASK_WORDS]{};
    MPTBuildSASDiscoveryEventMask(eventMask);
    assert((eventMask[MPI2_EVENT_SAS_DISCOVERY / 32] &
            (1U << (MPI2_EVENT_SAS_DISCOVERY % 32))) == 0);
    assert((eventMask[MPI2_EVENT_SAS_TOPOLOGY_CHANGE_LIST / 32] &
            (1U << (MPI2_EVENT_SAS_TOPOLOGY_CHANGE_LIST % 32))) == 0);
    assert((eventMask[MPI2_EVENT_LOG_DATA / 32] &
            (1U << (MPI2_EVENT_LOG_DATA % 32))) != 0);
    struct DiscoveryEventBuffer {
        MPI2_EVENT_NOTIFICATION_REPLY event{};
        uint32_t tail = 0;
    } discoveryBuffer;
    auto &discoveryEvent = discoveryBuffer.event;
    discoveryEvent.Function = MPI2_FUNCTION_EVENT_NOTIFICATION;
    discoveryEvent.MsgLength = sizeof(discoveryBuffer) / 4;
    discoveryEvent.EventDataLength = OSSwapHostToLittleInt16(
        sizeof(MPI2_EVENT_DATA_SAS_DISCOVERY) / 4);
    discoveryEvent.Event = OSSwapHostToLittleInt16(MPI2_EVENT_SAS_DISCOVERY);
    assert(MPTEventNotificationIsValid(
        &discoveryEvent, sizeof(discoveryBuffer)));
    auto *discoveryData = reinterpret_cast<MPI2_EVENT_DATA_SAS_DISCOVERY *>(
        discoveryEvent.EventData);
    discoveryData->ReasonCode = MPI2_EVENT_SAS_DISC_RC_COMPLETED;
    assert(MPTIsSASDiscoveryComplete(&discoveryEvent, sizeof(discoveryBuffer)) &&
           MPTGetSASDiscoveryStatus(&discoveryEvent, sizeof(discoveryBuffer)) ==
               MPTSASDiscoveryStatus::complete);
    discoveryData->ReasonCode = MPI2_EVENT_SAS_DISC_RC_COMPLETED | 0x80;
    assert(!MPTIsSASDiscoveryComplete(&discoveryEvent, sizeof(discoveryBuffer)));
    discoveryData->ReasonCode = MPI2_EVENT_SAS_DISC_RC_STARTED;
    assert(!MPTIsSASDiscoveryComplete(&discoveryEvent, sizeof(discoveryBuffer)) &&
           MPTGetSASDiscoveryStatus(&discoveryEvent, sizeof(discoveryBuffer)) ==
               MPTSASDiscoveryStatus::inProgress);
    assert(!MPTIsSASDiscoveryComplete(&discoveryEvent, sizeof(discoveryBuffer) - 1));
    discoveryEvent.MsgLength = 1;
    assert(!MPTEventNotificationIsValid(&discoveryEvent, sizeof(discoveryBuffer)));
    discoveryEvent.MsgLength = sizeof(discoveryBuffer) / 4;

    MPI2_EVENT_ACK_REPLY ackReply{};
    ackReply.MsgLength = sizeof(ackReply) / 4;
    ackReply.Function = MPI2_FUNCTION_EVENT_ACK;
    ackReply.IOCStatus = OSSwapHostToLittleInt16(MPI2_IOCSTATUS_SUCCESS);
    assert(MPTEventAckReplyIsSuccess(&ackReply, sizeof(ackReply)));
    assert(!MPTDiscoveryAndAcksDrained(true, true, 0));
    assert(!MPTDiscoveryAndAcksDrained(true, false, 1));
    assert(!MPTDiscoveryAndAcksDrained(false, false, 0));
    assert(MPTDiscoveryAndAcksDrained(true, false, 0));
    ackReply.IOCStatus = OSSwapHostToLittleInt16(MPI2_IOCSTATUS_INVALID_FUNCTION);
    assert(!MPTEventAckReplyIsSuccess(&ackReply, sizeof(ackReply)));
    ackReply.IOCStatus = OSSwapHostToLittleInt16(MPI2_IOCSTATUS_SUCCESS);
    assert(!MPTEventAckReplyIsSuccess(&ackReply, sizeof(ackReply) - 1));

    MPTEventAckQueue<1024> ackQueue;
    MPTEventAck poppedAck{};
    assert(ackQueue.empty() && !ackQueue.pop(poppedAck));
    for (uint32_t i = 0; i < 1024; ++i)
        assert(ackQueue.push(static_cast<uint16_t>(i), i ^ 0xA5A5U));
    assert(ackQueue.full() && ackQueue.count() == 1024);
    assert(!ackQueue.push(0xFFFF, 0xFFFFFFFFU));
    for (uint32_t i = 0; i < 512; ++i) {
        assert(ackQueue.pop(poppedAck));
        assert(poppedAck.event == i && poppedAck.context == (i ^ 0xA5A5U));
    }
    for (uint32_t i = 1024; i < 1536; ++i)
        assert(ackQueue.push(static_cast<uint16_t>(i), i ^ 0xA5A5U));
    while (ackQueue.pop(poppedAck)) {}
    assert(ackQueue.empty() && !ackQueue.pop(poppedAck));

    const uint8_t read10[10] = {0x28};
    const uint8_t write10[10] = {0x2A};
    const uint8_t synchronizeCache10[10] = {0x35};
    const uint8_t synchronizeCache16[16] = {0x91};
    const uint8_t unmap[10] = {0x42};
    const uint8_t readCapacity16[16] = {0x9E, 0x10};
    const uint8_t otherServiceAction16[16] = {0x9E, 0x11};
    const uint8_t vendorCommand[6] = {0xC0};
    assert(MPTReadOnlyCDBAllowed(read10, sizeof(read10)));
    assert(MPTReadOnlyTransferAllowed(read10, sizeof(read10), 2, 4096));
    assert(!MPTReadOnlyTransferAllowed(read10, sizeof(read10), 1, 4096));
    assert(!MPTReadOnlyTransferAllowed(read10, sizeof(read10), 0, 4096));
    const uint8_t testUnitReady[6] = {};
    assert(MPTReadOnlyTransferAllowed(testUnitReady, sizeof(testUnitReady), 0, 0));
    assert(!MPTReadOnlyTransferAllowed(testUnitReady, sizeof(testUnitReady), 2, 512));
    assert(MPTReadOnlyCDBAllowed(readCapacity16, sizeof(readCapacity16)));
    const uint8_t modeSelect6[6] = {0x15};
    assert(MPTReadOnlyWriteCDB(modeSelect6, sizeof(modeSelect6)));
    assert(MPTReadOnlyWriteCDB(write10, sizeof(write10)));
    assert(MPTReadOnlyWriteCDB(unmap, sizeof(unmap)));
    assert(!MPTReadOnlyWriteCDB(read10, sizeof(read10)));
    assert(MPTReadOnlyPolicyAllowsTargetCDB(write10, sizeof(write10), 1, 1));
    assert(!MPTReadOnlyPolicyAllowsTargetCDB(write10, sizeof(write10), 2, 1));
    assert(!MPTReadOnlyPolicyAllowsTargetCDB(write10, sizeof(write10), 0, 0));
    assert(MPTReadOnlyPolicyAllowsTargetCDB(read10, sizeof(read10), 2, 1));
    assert(!MPTReadOnlyCDBAllowed(write10, sizeof(write10)));
    assert(!MPTReadOnlyPolicyAllowsTargetCDB(synchronizeCache10, sizeof(synchronizeCache10), 2, 1));
    assert(MPTReadOnlyPolicyAllowsTargetCDB(synchronizeCache10, sizeof(synchronizeCache10), 1, 1));
    assert(MPTReadOnlyPolicyAllowsTargetCDB(synchronizeCache16, sizeof(synchronizeCache16), 1, 1));
    assert(MPTScsiRequestBuilder::build(scsiRequest, 0x123, synchronizeCache10, 10, lun,
        0, 0, 0, 0x1000, 96, noSegments, 0, nullptr, 0, 0) == ScsiRequestBuildResult::success);
    assert(memcmp(scsiRequest.CDB.CDB32, synchronizeCache10, sizeof(synchronizeCache10)) == 0);
    assert(!MPTReadOnlyCDBAllowed(unmap, sizeof(unmap)));
    assert(!MPTReadOnlyCDBAllowed(otherServiceAction16, sizeof(otherServiceAction16)));
    assert(!MPTReadOnlyCDBAllowed(vendorCommand, sizeof(vendorCommand)));
    assert(!MPTReadOnlyCDBAllowed(read10, sizeof(read10) - 1));
    assert(!MPTReadOnlyCDBAllowed(nullptr, 0));

    std::puts("IOC Facts, SAS, SCSI request/reply, read-only policy, DMA SGL, reset, task management, and event checks passed");
}
