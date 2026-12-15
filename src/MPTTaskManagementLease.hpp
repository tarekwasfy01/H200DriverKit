// SPDX-License-Identifier: BSD-2-Clause
#pragma once

// Serialized by the controller command gate. A timed-out management request
// may still be owned by the IOC. Never reuse its SMID or frame before reset.
class MPTTaskManagementLease {
public:
    bool available() const { return state_ == State::idle; }
    bool begin() {
        if (!available()) return false;
        state_ = State::awaitingReply;
        return true;
    }
    bool acceptReply() {
        if (state_ != State::awaitingReply) return false;
        state_ = State::idle;
        return true;
    }
    void abandonPending() {
        if (state_ == State::awaitingReply) state_ = State::quarantined;
    }
    bool quarantined() const { return state_ == State::quarantined; }
    void resetAfterConfirmedIOCReset() { state_ = State::idle; }
private:
    enum class State { idle, awaitingReply, quarantined };
    State state_ = State::idle;
};
