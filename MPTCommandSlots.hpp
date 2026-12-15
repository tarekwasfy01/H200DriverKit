// SPDX-License-Identifier: BSD-2-Clause
#pragma once

#include <IOKit/IOLib.h>
#include <libkern/OSByteOrder.h>
#include <stdint.h>
#include <string.h>

#include "vendor/mpi2/mpi2_type.h"
#include "vendor/mpi2/mpi2.h"

// SMID table for the initial single-workloop implementation. Callers must
// serialize all methods on the controller workloop/gate.
class MPTCommandSlots {
public:
    bool initialize(unsigned count, uint16_t firstSMID = 1) {
        if (!count || count > kMaximumSlots || !firstSMID ||
            static_cast<unsigned>(firstSMID) + count > UINT16_MAX + 1U) return false;
        count_ = count;
        firstSMID_ = firstSMID;
        activeCount_ = 0;
        for (unsigned i = 0; i < kMaximumSlots; ++i) {
            tasks_[i] = nullptr;
            active_[i] = false;
        }
        return true;
    }

    bool acquire(void *task, uint16_t &smid) {
        smid = 0;
        if (!task || !count_) return false;
        for (unsigned i = 0; i < count_; ++i) {
            if (!active_[i]) {
                tasks_[i] = task;
                active_[i] = true;
                ++activeCount_;
                smid = static_cast<uint16_t>(firstSMID_ + i);
                return true;
            }
        }
        return false;
    }

    bool complete(uint16_t smid, void *&task) {
        task = nullptr;
        if (!contains(smid) || !active_[smid - firstSMID_]) return false;
        const unsigned slot = smid - firstSMID_;
        task = tasks_[slot];
        tasks_[slot] = nullptr;
        active_[slot] = false;
        --activeCount_;
        return task != nullptr;
    }

    bool cancel(uint16_t smid) {
        void *ignored = nullptr;
        return complete(smid, ignored);
    }

    void *taskForSMID(uint16_t smid) const {
        if (!contains(smid) || !active_[smid - firstSMID_]) return nullptr;
        return tasks_[smid - firstSMID_];
    }

    bool makeRequestDescriptor(uint16_t smid, uint16_t deviceHandle,
                               uint8_t msixIndex,
                               MPI2_REQUEST_DESCRIPTOR_UNION &descriptor) const {
        if (!contains(smid) || !active_[smid - firstSMID_] || !deviceHandle) {
            return false;
        }
        memset(&descriptor, 0, sizeof(descriptor));
        descriptor.SCSIIO.RequestFlags = MPI2_REQ_DESCRIPT_FLAGS_SCSI_IO;
        descriptor.SCSIIO.MSIxIndex = msixIndex;
        descriptor.SCSIIO.SMID = OSSwapHostToLittleInt16(smid);
        descriptor.SCSIIO.DevHandle = OSSwapHostToLittleInt16(deviceHandle);
        return true;
    }

    bool makeDefaultDescriptor(uint16_t smid, uint8_t msixIndex,
                               MPI2_REQUEST_DESCRIPTOR_UNION &descriptor) const {
        if (!contains(smid) || !active_[smid - firstSMID_]) return false;
        memset(&descriptor, 0, sizeof(descriptor));
        descriptor.Default.RequestFlags = MPI2_REQ_DESCRIPT_FLAGS_DEFAULT_TYPE;
        descriptor.Default.MSIxIndex = msixIndex;
        descriptor.Default.SMID = OSSwapHostToLittleInt16(smid);
        return true;
    }

    unsigned activeCount() const { return activeCount_; }
    unsigned capacity() const { return count_; }
    uint16_t firstSMID() const { return firstSMID_; }
    uint16_t lastSMID() const {
        return count_ ? static_cast<uint16_t>(firstSMID_ + count_ - 1) : 0;
    }

private:
    bool contains(uint16_t smid) const {
        return count_ && smid >= firstSMID_ && smid <= lastSMID();
    }
    static constexpr unsigned kMaximumSlots = 64;
    void *tasks_[kMaximumSlots]{};
    bool active_[kMaximumSlots]{};
    unsigned count_ = 0;
    unsigned activeCount_ = 0;
    uint16_t firstSMID_ = 1;
};
