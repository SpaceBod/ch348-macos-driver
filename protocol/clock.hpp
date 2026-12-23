#pragma once

#include "wire.hpp"

namespace wire {

class SharedClock {
public:
    static constexpr uint32_t kFastFrom = 4500000;
    static constexpr unsigned kFirst = 1;
    static constexpr unsigned kEnd = 8;
    static constexpr LineSettings kFastParked{6000000, 8, 2, Parity::None};
    static constexpr LineSettings kSlowParked{115200, 8, 2, Parity::None};

    static constexpr bool covers(const Chip &chip, unsigned port) { return chip.family == Family::Ch348 && port >= kFirst; }
    static constexpr bool needsFast(const LineSettings &settings) { return settings.baud >= kFastFrom; }

    bool fast() const { return fast_; }

    template <typename Program>
    bool initialize(Program &&program) {
        fast_ = false;
        fastPorts_ = 0;
        parked_ = kAll;
        for (unsigned port = kFirst; port < kEnd; ++port) {
            wanted_[port] = kSlowParked;
            if (!program(port, kSlowParked)) return false;
        }
        stale_ = kAll;
        return refresh(program);
    }

    template <typename Program>
    bool apply(unsigned port, const LineSettings &settings, Program &&program) {
        parked_ &= ~(1u << port);
        return change(port, settings, program);
    }

    template <typename Program>
    bool park(unsigned port, Program &&program) {
        parked_ |= 1u << port;
        if (fast_ && parked_ == kAll) return leaveFast(program);
        return change(port, fast_ ? kFastParked : kSlowParked, program);
    }

private:
    static constexpr unsigned kAll = 0xfe;

    template <typename Program>
    bool change(unsigned port, const LineSettings &settings, Program &&program) {
        wanted_[port] = settings;
        if (needsFast(settings) && !fast_) return enterFast(port, program) && refresh(program);
        return step(port, settings, program) && refresh(program);
    }

    template <typename Program>
    bool step(unsigned port, const LineSettings &settings, Program &&program) {
        if (!program(port, settings)) return false;
        const unsigned bit = 1u << port;
        fastPorts_ = needsFast(settings) ? fastPorts_ | bit : fastPorts_ & ~bit;
        const bool switched = fast_ ? fastPorts_ == 0 : fastPorts_ == kAll;
        if (switched) {
            fast_ = !fast_;
            stale_ = kAll;
        }
        stale_ &= ~bit;
        return true;
    }

    template <typename Program>
    bool enterFast(unsigned port, Program &&program) {
        for (unsigned other = kFirst; other < kEnd; ++other) {
            if ((parked_ & (1u << other)) != 0) wanted_[other] = kFastParked;
            if (other == port || (fastPorts_ & (1u << other)) != 0) continue;
            if (!step(other, kFastParked, program)) return false;
            stale_ |= 1u << other;
        }
        return step(port, wanted_[port], program);
    }

    template <typename Program>
    bool leaveFast(Program &&program) {
        for (unsigned port = kFirst; port < kEnd; ++port) {
            wanted_[port] = kSlowParked;
            if (!step(port, kSlowParked, program)) return false;
        }
        return refresh(program);
    }

    template <typename Program>
    bool refresh(Program &&program) {
        for (unsigned port = kFirst; port < kEnd; ++port)
            if ((stale_ & (1u << port)) != 0 && !step(port, wanted_[port], program)) return false;
        return true;
    }

    LineSettings wanted_[kEnd] = {};
    unsigned fastPorts_ = 0;
    unsigned stale_ = 0;
    unsigned parked_ = 0;
    bool fast_ = false;
};

}
