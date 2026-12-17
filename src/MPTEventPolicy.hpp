// SPDX-License-Identifier: BSD-2-Clause
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <libkern/OSByteOrder.h>

#include "vendor/mpi2/mpi2_type.h"
#include "vendor/mpi2/mpi2.h"
#include "vendor/mpi2/mpi2_ioc.h"

struct MPTEventAck {
    uint16_t event = 0;
    uint32_t context = 0;
};

template <unsigned Capacity>
class MPTEventAckQueue {
public:
    static_assert(Capacity > 0, "event ACK queue must have capacity");

    bool push(uint16_t event, uint32_t context) {
        if (count_ == Capacity) return false;
        const unsigned tail = (head_ + count_) % Capacity;
        entries_[tail] = {event, context};
        ++count_;
        return true;
    }

    bool pop(MPTEventAck &entry) {
        if (!count_) return false;
        entry = entries_[head_];
        head_ = (head_ + 1) % Capacity;
        --count_;
        return true;
    }

    void reset() {
        head_ = 0;
        count_ = 0;
    }

    unsigned count() const { return count_; }
    bool empty() const { return count_ == 0; }
    bool full() const { return count_ == Capacity; }

private:
    MPTEventAck entries_[Capacity]{};
    unsigned head_ = 0;
    unsigned count_ = 0;
};

inline void MPTBuildSASDiscoveryEventMask(uint32_t mask[MPI2_EVENT_NOTIFY_EVENTMASK_WORDS]) {
    for (unsigned i = 0; i < MPI2_EVENT_NOTIFY_EVENTMASK_WORDS; ++i)
        mask[i] = UINT32_MAX;
    const uint16_t wanted[] = {
        MPI2_EVENT_SAS_DEVICE_STATUS_CHANGE,
        MPI2_EVENT_SAS_DISCOVERY,
        MPI2_EVENT_SAS_TOPOLOGY_CHANGE_LIST,
        MPI2_EVENT_SAS_ENCL_DEVICE_STATUS_CHANGE
    };
    for (uint16_t event : wanted) mask[event / 32] &= ~(1U << (event % 32));
}

enum class MPTSASDiscoveryStatus : uint8_t {
    invalid,
    other,
    inProgress,
    complete
};

inline bool MPTEventNotificationIsValid(
    const MPI2_EVENT_NOTIFICATION_REPLY *event, size_t capacity) {
    if (!event || capacity < offsetof(MPI2_EVENT_NOTIFICATION_REPLY, EventData))
        return false;
    const size_t messageBytes = static_cast<size_t>(event->MsgLength) * 4;
    const size_t eventDataBytes = static_cast<size_t>(
        OSSwapLittleToHostInt16(event->EventDataLength)) * 4;
    return event->Function == MPI2_FUNCTION_EVENT_NOTIFICATION &&
        event->AckRequired <= MPI2_EVENT_NOTIFICATION_ACK_REQUIRED &&
        messageBytes >= offsetof(MPI2_EVENT_NOTIFICATION_REPLY, EventData) &&
        messageBytes <= capacity &&
        offsetof(MPI2_EVENT_NOTIFICATION_REPLY, EventData) + eventDataBytes <=
            messageBytes;
}

inline MPTSASDiscoveryStatus MPTGetSASDiscoveryStatus(
    const MPI2_EVENT_NOTIFICATION_REPLY *event, size_t capacity) {
    if (!MPTEventNotificationIsValid(event, capacity))
        return MPTSASDiscoveryStatus::invalid;
    if (OSSwapLittleToHostInt16(event->Event) != MPI2_EVENT_SAS_DISCOVERY)
        return MPTSASDiscoveryStatus::other;
    if ((OSSwapLittleToHostInt16(event->IOCStatus) & MPI2_IOCSTATUS_MASK) !=
        MPI2_IOCSTATUS_SUCCESS)
        return MPTSASDiscoveryStatus::invalid;
    if (static_cast<size_t>(OSSwapLittleToHostInt16(event->EventDataLength)) * 4 <
        sizeof(MPI2_EVENT_DATA_SAS_DISCOVERY))
        return MPTSASDiscoveryStatus::invalid;
    const auto *discovery = reinterpret_cast<const MPI2_EVENT_DATA_SAS_DISCOVERY *>(
        event->EventData);
    if (discovery->ReasonCode == MPI2_EVENT_SAS_DISC_RC_COMPLETED)
        return MPTSASDiscoveryStatus::complete;
    if (discovery->ReasonCode == MPI2_EVENT_SAS_DISC_RC_STARTED)
        return MPTSASDiscoveryStatus::inProgress;
    return MPTSASDiscoveryStatus::other;
}

inline bool MPTIsSASDiscoveryComplete(const MPI2_EVENT_NOTIFICATION_REPLY *event,
                                      size_t capacity) {
    return MPTGetSASDiscoveryStatus(event, capacity) ==
           MPTSASDiscoveryStatus::complete;
}

struct MPTSASTopologySummary {
    uint16_t expanderHandle = 0;
    uint8_t physicalPort = 0;
    uint8_t numPhys = 0;
    uint8_t expanderStatus = 0;
    uint8_t startPhy = 0;
    uint8_t numEntries = 0;
    unsigned changedPhys = 0;
};

// FreeBSD mps_sas defers topology work out of the event path, then refreshes
// SAS device pages. Decode only enough of this variable-length event to
// validate it and schedule that same deferred refresh in the platform layer.
inline bool MPTDecodeSASTopologyChange(
    const MPI2_EVENT_NOTIFICATION_REPLY *event, size_t capacity,
    MPTSASTopologySummary &summary) {
    if (!MPTEventNotificationIsValid(event, capacity) ||
        OSSwapLittleToHostInt16(event->Event) != MPI2_EVENT_SAS_TOPOLOGY_CHANGE_LIST)
        return false;
    const size_t dataBytes = static_cast<size_t>(
        OSSwapLittleToHostInt16(event->EventDataLength)) * 4;
    constexpr size_t headerBytes = offsetof(MPI2_EVENT_DATA_SAS_TOPOLOGY_CHANGE_LIST, PHY);
    if (dataBytes < headerBytes) return false;
    const auto *data = reinterpret_cast<const uint8_t *>(event->EventData);
    summary = {};
    memcpy(&summary.expanderHandle, data + 2, sizeof(summary.expanderHandle));
    summary.expanderHandle = OSSwapLittleToHostInt16(summary.expanderHandle);
    summary.numPhys = data[4];
    summary.expanderStatus = data[10];
    summary.numEntries = data[8];
    summary.startPhy = data[9];
    summary.physicalPort = data[11];
    const size_t entryBytes = static_cast<size_t>(summary.numEntries) *
        sizeof(MPI2_EVENT_SAS_TOPO_PHY_ENTRY);
    if (entryBytes > dataBytes - headerBytes ||
        summary.startPhy > summary.numPhys ||
        summary.numEntries > summary.numPhys - summary.startPhy)
        return false;
    for (unsigned index = 0; index < summary.numEntries; ++index) {
        const uint8_t reason = data[headerBytes +
            index * sizeof(MPI2_EVENT_SAS_TOPO_PHY_ENTRY) + 3] &
            MPI2_EVENT_SAS_TOPO_RC_MASK;
        if (reason != MPI2_EVENT_SAS_TOPO_RC_NO_CHANGE) ++summary.changedPhys;
    }
    return true;
}

inline bool MPTTopologySummaryRequiresRescan(const MPTSASTopologySummary &summary) {
    return summary.changedPhys != 0 ||
        summary.expanderStatus != MPI2_EVENT_SAS_TOPO_ES_NO_EXPANDER;
}

inline bool MPTEventAckReplyIsSuccess(const MPI2_EVENT_ACK_REPLY *reply,
                                      size_t capacity) {
    return reply && capacity >= sizeof(*reply) &&
        static_cast<size_t>(reply->MsgLength) * 4 >= sizeof(*reply) &&
        static_cast<size_t>(reply->MsgLength) * 4 <= capacity &&
        reply->Function == MPI2_FUNCTION_EVENT_ACK &&
        (OSSwapLittleToHostInt16(reply->IOCStatus) & MPI2_IOCSTATUS_MASK) ==
            MPI2_IOCSTATUS_SUCCESS;
}

inline bool MPTDiscoveryAndAcksDrained(bool discoveryComplete,
                                       bool ackInFlight,
                                       unsigned pendingAckCount) {
    return discoveryComplete && !ackInFlight && pendingAckCount == 0;
}
