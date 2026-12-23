#pragma once

#include "wire.hpp"

namespace wire {

class Pacer {
public:
    static constexpr uint32_t kChipSlots = 2;
    static constexpr uint32_t kSlowPacketSize = 128;
    static constexpr uint64_t kClockMargin = 150000;
    static constexpr uint64_t kReportGrace = 20000000;
    static constexpr uint64_t kIdleMargin = 5000000;

    void configure(const LineSettings &settings, uint64_t now) {
        const uint64_t byteTime = settings.nanosecondsPerByte();
        if (idleAt_ > now) {
            idleAt_ = now + (idleAt_ - now) * byteTime / byteTime_;
            if (startsAt_ > now) startsAt_ = now + (startsAt_ - now) * byteTime / byteTime_;
            overdueAt_ = now + 2 * (idleAt_ - now) + kReportGrace;
        }
        if (latestEnd_ > now) latestEnd_ = now + (latestEnd_ - now) * byteTime / byteTime_ + kClockMargin;
        byteTime_ = byteTime;
        packetSize_ = settings.baud < 9600 ? kSlowPacketSize : kTransmitDataSize;
    }

    uint32_t packetSize() const { return packetSize_; }
    bool busy() const { return packet_ != 0; }
    bool sending(uint64_t now) const { return busy() || latestEnd_ > now; }
    uint64_t certainlyIdleAt(uint64_t now) const { return now + (latestEnd_ > now ? (latestEnd_ - now) * 65 / 64 : 0) + kIdleMargin; }
    uint64_t overdueAt() const { return overdueAt_; }

    void submitted(uint32_t bytes, uint64_t now) {
        startsAt_ = idleAt_ > now ? idleAt_ : now;
        packet_ = bytes;
        submittedAt_ = now;
        loadedEarly_ = false;
        idleAt_ = startsAt_ + bytes * byteTime_;
        latestEnd_ = (latestEnd_ > now ? latestEnd_ : now) + bytes * byteTime_ + kClockMargin;
        overdueAt_ = now + 2 * (idleAt_ - now) + kReportGrace;
    }

    bool reported(uint64_t now) {
        if (!busy()) return false;
        if (now < startsAt_) {
            loadedEarly_ = true;
            return false;
        }
        const uint64_t packetEnd = now + packet_ * byteTime_;
        if (idleAt_ > packetEnd) idleAt_ = packetEnd;
        latestEnd_ = packetEnd + kClockMargin;
        packet_ = 0;
        return true;
    }

    bool loadedEarly() const { return busy() && loadedEarly_; }
    uint64_t previousDoneAt() const { return startsAt_ + kClockMargin + (startsAt_ - submittedAt_) / 64; }

    bool previousDone(uint64_t now) {
        if (!loadedEarly() || now < previousDoneAt()) return false;
        packet_ = 0;
        return true;
    }

    void reset() {
        packet_ = 0;
        idleAt_ = 0;
        startsAt_ = 0;
        latestEnd_ = 0;
    }

private:
    uint64_t byteTime_ = 86805;
    uint64_t startsAt_ = 0;
    uint64_t submittedAt_ = 0;
    uint64_t idleAt_ = 0;
    uint64_t overdueAt_ = 0;
    uint64_t latestEnd_ = 0;
    uint32_t packetSize_ = kTransmitDataSize;
    uint32_t packet_ = 0;
    bool loadedEarly_ = false;
};

}
