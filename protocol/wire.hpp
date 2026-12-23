#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace wire {

constexpr uint16_t kVendorWch = 0x1a86;
constexpr uint16_t kProductCh348 = 0x55d9;
constexpr uint16_t kProductCh9344 = 0xe018;

constexpr unsigned kMaxPorts = 8;
constexpr uint32_t kPacketSize = 512;
constexpr uint32_t kReceiveRecordSize = 32;
constexpr uint32_t kReceiveDataSize = 30;
constexpr uint32_t kTransmitHeaderSize = 3;
constexpr uint32_t kTransmitDataSize = kPacketSize - kTransmitHeaderSize;
constexpr uint8_t kRequestVersion = 0x96;

enum class Family : uint8_t { Ch348, Ch9344 };

struct Chip {
    Family family;
    uint8_t version;
    uint8_t portCount;
    uint8_t firstWirePort;
    bool smallPackage;

    static constexpr Chip identify(uint16_t product, const uint8_t (&reply)[4]) {
        if (product == kProductCh9344)
            return {Family::Ch9344, reply[0], 4, 4, reply[0] >= 0x40};
        return {Family::Ch348, reply[0], 8, 0, (reply[1] & 0x80) != 0};
    }

    constexpr bool ownsWirePort(unsigned wirePort) const {
        return wirePort >= firstWirePort && wirePort < unsigned(firstWirePort) + portCount;
    }

    constexpr uint8_t registerBase(unsigned port) const {
        if (family == Family::Ch9344) return uint8_t(0x10 * port + 0x08);
        return uint8_t(0x10 * (port % 4) + (port >= 4 ? 0x08 : 0x00));
    }

    constexpr bool hasModemOutputs(unsigned port) const {
        return !(family == Family::Ch348 && smallPackage && port >= 4);
    }
};

template <typename Deliver>
bool decodeReceive(const Chip &chip, const uint8_t *data, uint32_t size, Deliver &&deliver) {
    for (uint32_t offset = 0; offset + 2 <= size; offset += kReceiveRecordSize) {
        const uint8_t *record = data + offset;
        const uint32_t count = record[1];
        if (!chip.ownsWirePort(record[0]) || count > kReceiveDataSize || offset + 2 + count > size)
            return false;
        if (count != 0) deliver(unsigned(record[0] - chip.firstWirePort), record + 2, count);
    }
    return true;
}

namespace reg {
constexpr uint8_t kInterruptEnable = 1;
constexpr uint8_t kFifoControl = 2;
constexpr uint8_t kLineControl = 3;
constexpr uint8_t kModemControl = 4;
constexpr uint8_t kModemStatus = 6;
}

namespace modem {
constexpr uint8_t kDtrBit = 0;
constexpr uint8_t kRtsBit = 1;
constexpr uint8_t kInterruptGateBit = 3;
constexpr uint8_t kAutoFlowBit = 5;
constexpr uint8_t kCts = 0x10;
constexpr uint8_t kDsr = 0x20;
constexpr uint8_t kRing = 0x40;
constexpr uint8_t kCarrier = 0x80;
}

namespace line {
constexpr uint8_t kBreakBit = 6;
constexpr uint8_t kOverrun = 0x02;
constexpr uint8_t kParity = 0x04;
constexpr uint8_t kFraming = 0x08;
constexpr uint8_t kBreak = 0x10;
}

constexpr uint8_t kAllInterrupts = 0x0f;
constexpr uint8_t kFifoEnable = 0x81;
constexpr uint8_t kFifoClearReceive = 0x02;
constexpr uint8_t kFifoClearTransmit = 0x04;

struct Command {
    uint8_t bytes[12];
    uint8_t size;
};

struct CommandList {
    Command items[4];
    unsigned count;
    constexpr void add(Command command) { items[count++] = command; }
};

enum class Parity : uint8_t { None, Odd, Even, Mark, Space };

struct LineSettings {
    uint32_t baud;
    uint8_t dataBits;
    uint8_t halfStopBits;
    Parity parity;
    uint8_t idleTimeout = 0;

    constexpr uint64_t nanosecondsPerByte() const {
        const uint64_t halfBits = 2u * (1u + dataBits + (parity == Parity::None ? 0u : 1u)) + halfStopBits;
        return halfBits * 500000000ull / baud;
    }
};

constexpr uint32_t maximumBaud(const Chip &chip) { return chip.family == Family::Ch9344 ? 12000000 : 6000000; }

constexpr bool supports(const Chip &chip, const LineSettings &settings) {
    return settings.baud >= 1200 && settings.baud <= maximumBaud(chip) && settings.dataBits >= 5 &&
           settings.dataBits <= 8 && (settings.halfStopBits == 2 || settings.halfStopBits == 4) &&
           settings.parity <= Parity::Space;
}

constexpr Command writeRegister(const Chip &chip, unsigned port, uint8_t registerIndex, uint8_t value) {
    return {{0xc0, uint8_t(chip.registerBase(port) + registerIndex), value}, 3};
}

constexpr Command writeBit(const Chip &chip, unsigned port, uint8_t registerIndex, uint8_t bit, bool on) {
    return {{0x80, uint8_t(chip.registerBase(port) + registerIndex), uint8_t(bit << 4 | (on ? 1 : 0))}, 3};
}

constexpr Command queryModem(const Chip &chip, unsigned port) {
    return {{uint8_t(0x90 | (chip.firstWirePort + port)), 0x85, uint8_t(chip.registerBase(port) + reg::kModemStatus)}, 3};
}

constexpr bool supportsIndependentUpload(const Chip &chip) {
    if (chip.family == Family::Ch348) return chip.version >= 0x8a;
    return chip.version >= 0x39;
}

constexpr Command enableIndependentUpload(const Chip &chip) {
    return {{uint8_t(0x90 | chip.firstWirePort), 0x9d, 1}, 8};
}

constexpr uint32_t kIdleTimeoutMicroseconds = 100;
constexpr uint8_t kDefaultIdleTimeout = 2;

constexpr uint8_t idleTimeoutFor(uint32_t latencyMicroseconds) {
    const uint32_t units = latencyMicroseconds / kIdleTimeoutMicroseconds;
    return uint8_t(units < 1 ? 1 : units > 255 ? 255 : units);
}

constexpr uint8_t idleTimeout(const Chip &chip, const LineSettings &settings) {
    if (settings.idleTimeout != 0) return settings.idleTimeout;
    if (chip.family == Family::Ch348) return kDefaultIdleTimeout;
    const uint32_t units = 150000 / settings.baud + 1;
    return uint8_t(units < 5 ? 5 : units);
}

constexpr uint8_t fractionalBaudCode(uint32_t baud) {
    switch (baud) {
    case 250000: return 1;
    case 500000: return 2;
    case 1000000: return 3;
    case 1500000: return 4;
    case 3000000: return 5;
    case 12000000: return 6;
    default: return 0;
    }
}

constexpr uint16_t baudDivisor(uint32_t baud) {
    if (baud == 2000000) return 2;
    const uint32_t clock = (baud > 115200 ? 44236800 : 1843200) / 16;
    return uint16_t((clock + baud / 2) / baud);
}

constexpr CommandList programLine(const Chip &chip, unsigned port, const LineSettings &settings) {
    CommandList list{};
    const uint32_t baud = settings.baud;
    const uint8_t wirePort = uint8_t(chip.firstWirePort + port);
    if (chip.family == Family::Ch348) {
        list.add({{uint8_t(0x90 | wirePort), 0xa1, wirePort, uint8_t(baud >> 24), uint8_t(baud >> 16), uint8_t(baud >> 8),
                   uint8_t(baud), uint8_t(settings.halfStopBits == 4 ? 2 : 0), uint8_t(settings.parity), settings.dataBits,
                   idleTimeout(chip, settings), 0}, 12});
        return list;
    }
    const uint8_t base = chip.registerBase(port);
    list.add(writeBit(chip, port, reg::kInterruptEnable, 5, baud > 115200));
    if (chip.smallPackage) {
        list.add({{0x20, uint8_t(base + reg::kLineControl), 0, 0, 0, uint8_t(baud), uint8_t(baud >> 8), uint8_t(baud >> 16),
                   uint8_t(baud >> 24)}, 9});
    } else {
        const uint16_t divisor = baudDivisor(baud);
        list.add({{0x20, uint8_t(base + reg::kLineControl), uint8_t(divisor), uint8_t(divisor >> 8), fractionalBaudCode(baud)}, 6});
    }
    const uint8_t parity = settings.parity == Parity::None ? 0 : uint8_t(0x08 | (uint8_t(settings.parity) - 1) << 4);
    const uint8_t stop = settings.halfStopBits == 4 ? 0x04 : 0;
    list.add(writeRegister(chip, port, reg::kLineControl, uint8_t(settings.dataBits - 5) | parity | stop));
    list.add({{uint8_t(0x90 | wirePort), 0x9c, wirePort, idleTimeout(chip, settings)}, 4});
    return list;
}

constexpr CommandList programFlow(const Chip &chip, unsigned port, bool enable, uint8_t flowPorts) {
    CommandList list{};
    if (chip.family == Family::Ch9344) {
        uint8_t modes = 0;
        for (unsigned i = 0; i < chip.portCount; ++i)
            if ((flowPorts & (1u << i)) != 0) modes |= uint8_t(3u << (2 * i));
        list.add({{uint8_t(0x90 | (chip.firstWirePort + port)), 0x97, modes, 0}, 4});
    }
    list.add(writeBit(chip, port, reg::kModemControl, modem::kAutoFlowBit, enable));
    return list;
}

inline void writeTransmitHeader(const Chip &chip, uint8_t *packet, unsigned port, uint32_t size) {
    packet[0] = uint8_t(chip.firstWirePort + port);
    packet[1] = uint8_t(size);
    packet[2] = uint8_t(size >> 8);
}

constexpr uint32_t statusRecordSize(uint8_t kind) {
    if (kind == 0xa1) return 12;
    if (kind == 0xa7) return 10;
    if (kind == 0x85 || kind == 0xa9 || (kind >= 0x97 && kind <= 0x9d)) return 4;
    return 3;
}

template <typename Handler>
bool decodeStatus(const Chip &chip, const uint8_t *data, uint32_t size, Handler &&handler) {
    for (uint32_t offset = 0; offset < size;) {
        if (size - offset < 3) return false;
        const uint8_t *record = data + offset;
        const uint8_t kind = record[1];
        const uint32_t length = statusRecordSize(kind);
        if (length > size - offset) return false;
        offset += length;
        const unsigned wirePort = record[0] & 0x0f;
        if (!chip.ownsWirePort(wirePort)) continue;
        const unsigned port = wirePort - chip.firstWirePort;
        if (kind == 0x85) {
            if (record[2] == chip.registerBase(port) + reg::kModemStatus) handler.modemAnswered(port, uint8_t(record[3] | 0x0f));
        } else if (length == 3 && !(kind >= 0xa3 && kind <= 0xa6)) {
            switch (kind & 0x0f) {
            case 0x00: handler.modemChanged(port, record[2]); break;
            case 0x02: handler.transmitReported(port); break;
            case 0x06: handler.lineError(port, record[2]); break;
            }
        }
    }
    return true;
}

constexpr uint8_t mergeModem(uint8_t previous, uint8_t report) {
    const uint8_t changed = uint8_t(report << 4);
    return uint8_t((previous & ~changed) | (report & changed));
}

}
