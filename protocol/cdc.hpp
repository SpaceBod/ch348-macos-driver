#pragma once

#include "wire.hpp"

namespace cdc {

constexpr uint16_t kProductCh344 = 0x55d5;
constexpr unsigned kPortCount = 4;
constexpr uint8_t kRequestIdentify = 0x5f;
constexpr uint32_t kIdentifySize = 8;
constexpr uint32_t kMaximumBaud = 6000000;
constexpr uint32_t kFineBaudFrom = 358401;

enum class Model : uint8_t { L1, L2, Q };

constexpr Model identify(const uint8_t (&reply)[kIdentifySize]) {
    if (reply[1] != 0xc0) return Model::Q;
    return (reply[0] & 0xf0) == 0x40 ? Model::L1 : Model::L2;
}

struct Request {
    uint8_t code;
    uint16_t value;
    uint16_t index;
};

constexpr uint8_t portCode(uint8_t base, unsigned port) { return uint8_t(base + (port < 2 ? port : 0x10 + port - 2)); }

struct BaudCode {
    uint8_t high;
    uint8_t low;
    uint32_t actual;
};

constexpr BaudCode encodeBaud(Model model, uint32_t baud) {
    if (baud == 0) return {};
    if (model == Model::Q && baud >= kFineBaudFrom) {
        const uint32_t units = (baud + 100) / 200;
        return {uint8_t(units), uint8_t(units >> 8), units * 200};
    }
    uint32_t clock = 11719;
    uint8_t prescaler = 0;
    if (baud == 6000000 || baud == 4000000 || baud == 2400000 || baud == 921600 || baud == 307200 || baud == 256000) {
        clock = 12000000;
        prescaler = 7;
    } else if (baud > 6000000 / 255) {
        clock = 6000000;
        prescaler = 3;
    } else if (baud > 750000 / 255) {
        clock = 750000;
        prescaler = 2;
    } else if (baud > 93750 / 255) {
        clock = 93750;
        prescaler = 1;
    }
    uint32_t divisor = clock / baud;
    if (divisor == 0 || divisor >= 255) return {};
    if (clock / divisor - baud > baud - clock / (divisor + 1)) ++divisor;
    return {uint8_t(256 - divisor), prescaler, clock / divisor};
}

constexpr bool supports(Model model, const wire::LineSettings &settings) {
    if (settings.baud > kMaximumBaud || settings.dataBits < 5 || settings.dataBits > 8 ||
        (settings.halfStopBits != 2 && settings.halfStopBits != 4) || settings.parity > wire::Parity::Space)
        return false;
    const uint32_t actual = encodeBaud(model, settings.baud).actual;
    const uint32_t error = actual > settings.baud ? actual - settings.baud : settings.baud - actual;
    return actual != 0 && uint64_t(error) * 100 <= uint64_t(settings.baud) * 3;
}

constexpr Request programLine(Model model, unsigned port, const wire::LineSettings &settings) {
    const BaudCode baud = encodeBaud(model, settings.baud);
    const uint8_t parity = settings.parity == wire::Parity::None ? 0 : uint8_t(0x08 | (uint8_t(settings.parity) - 1) << 4);
    const uint8_t line = uint8_t(0xc0 | parity | (settings.halfStopBits == 4 ? 0x04 : 0) | (settings.dataBits - 5));
    return {portCode(0xa1, port), uint16_t(line << 8 | 0x8c), uint16_t(baud.high << 8 | baud.low)};
}

constexpr Request programOutputs(unsigned port, bool dtr, bool rts, bool automaticFlow) {
    const unsigned outputs = (dtr ? 0x20u : 0u) | (rts || automaticFlow ? 0x40u : 0u) | (automaticFlow ? 0x80u : 0u);
    return {portCode(0xa4, port), uint16_t(~outputs), 0};
}

constexpr Request sendBreak(unsigned port, bool on) { return {0xa8, uint16_t(port | (on ? 0x100 : 0)), 0}; }

struct Status {
    bool hasModem;
    uint8_t modem;
    bool overrun;
    bool breakReceived;
    bool framing;
    bool parity;

    constexpr bool hasError() const { return overrun || breakReceived || framing || parity; }
};

constexpr Status decodeStatus(Model model, const uint8_t *data, uint32_t size) {
    if (size < 4 || (model == Model::L1 && data[0] != 0)) return {};
    const uint8_t kind = data[1];
    const uint8_t wired = model == Model::Q ? 0x0f : 0x01;
    const bool framing = (kind & 0x44) == 0x44;
    return {(kind & 0x08) != 0, uint8_t((~data[size - 1] & wired) << 4), (kind & 0x02) != 0, (kind & 0x01) != 0, framing,
            !framing && (kind & 0x04) != 0};
}

}
