#pragma once

#include "ring.hpp"

namespace wire {

class SerialQueue {
public:
    static constexpr uint32_t kSystemBlock = 1024;

    struct Indexes {
        uint32_t *receiveProduced;
        const uint32_t *receiveConsumed;
        const uint32_t *transmitProduced;
        uint32_t *transmitConsumed;
    };

    void connect(const Indexes &indexes, const Ring &receive, const Ring &transmit) {
        shared_ = indexes;
        receive_ = receive;
        transmit_ = transmit;
        received_ = load(shared_.receiveProduced);
        taken_ = load(shared_.transmitConsumed);
    }

    void disconnect() { *this = {}; }
    bool connected() const { return shared_.receiveProduced != nullptr; }
    uint32_t receiveSize() const { return receive_.size; }
    uint32_t transmitSize() const { return transmit_.size; }

    uint32_t receive(const uint8_t *data, uint32_t count) {
        const uint32_t space = receive_.size - 1 - (received_ - load(shared_.receiveConsumed));
        const uint32_t accepted = count < space ? count : space;
        receive_.write(received_, data, accepted);
        received_ += accepted;
        return accepted;
    }

    void publishReceived() { store(shared_.receiveProduced, received_); }

    uint32_t waiting() const { return load(shared_.transmitProduced) - taken_; }
    uint32_t taken() const { return taken_; }

    uint32_t take(uint8_t *out, uint32_t limit) {
        const uint32_t ready = waiting();
        const uint32_t count = ready < limit ? ready : limit;
        transmit_.read(taken_, out, count);
        taken_ += count;
        return count;
    }

    void release(uint32_t upTo) { store(shared_.transmitConsumed, upTo); }

    void releaseBlocks() {
        const uint32_t released = load(shared_.transmitConsumed);
        const uint32_t held = taken_ - released;
        release(waiting() == 0 ? taken_ : released + held / kSystemBlock * kSystemBlock);
    }

    void discardTransmit() {
        taken_ = load(shared_.transmitProduced);
        release(taken_);
    }

private:
    static uint32_t load(const uint32_t *index) { return __atomic_load_n(index, __ATOMIC_ACQUIRE); }
    static void store(uint32_t *index, uint32_t value) { __atomic_store_n(index, value, __ATOMIC_RELEASE); }

    Indexes shared_{};
    Ring receive_{};
    Ring transmit_{};
    uint32_t received_ = 0;
    uint32_t taken_ = 0;
};

class CompletionLedger {
public:
    void restart(uint32_t index, uint32_t inFlight) {
        completed_ = index;
        ignored_ = inFlight;
    }

    bool complete(uint32_t length) {
        if (ignored_ != 0) {
            --ignored_;
            return false;
        }
        completed_ += length;
        return true;
    }

    void advance(uint32_t length) {
        if (ignored_ == 0) completed_ += length;
    }

    uint32_t completed() const { return completed_; }

private:
    uint32_t completed_ = 0;
    uint32_t ignored_ = 0;
};

}
