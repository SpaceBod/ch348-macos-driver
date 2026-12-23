#include "cdc.hpp"
#include "clock.hpp"
#include "pacer.hpp"
#include "queue.hpp"
#include "wire.hpp"

#include <algorithm>
#include <stdio.h>
#include <stdlib.h>
#include <vector>

#define CHECK(condition) \
    do { if (!(condition)) { fprintf(stderr, "%s:%d %s\n", __FILE__, __LINE__, #condition); exit(1); } } while (0)

static const wire::Chip ch348 = wire::Chip::identify(wire::kProductCh348, {0x90, 0x80, 0, 0});
static const wire::Chip ch9344 = wire::Chip::identify(wire::kProductCh9344, {0x40, 0, 0, 0});

static void identifiesChips() {
    CHECK(ch348.portCount == 8 && ch348.smallPackage && ch348.registerBase(5) == 0x18);
    CHECK(ch9344.portCount == 4 && ch9344.registerBase(3) == 0x38);
    CHECK(ch348.hasModemOutputs(3) && !ch348.hasModemOutputs(4));
}

static void routesReceiveRecords() {
    uint8_t packet[64] = {5, 2, 'h', 'i'};
    packet[32] = 7;
    packet[33] = 1;
    packet[34] = '!';
    std::vector<unsigned> ports;
    const auto collect = [&](unsigned port, const uint8_t *, uint32_t) { ports.push_back(port); };
    CHECK(wire::decodeReceive(ch348, packet, 64, collect));
    CHECK((ports == std::vector<unsigned>{5, 7}));
    ports.clear();
    CHECK(wire::decodeReceive(ch9344, packet, 64, collect));
    CHECK((ports == std::vector<unsigned>{1, 3}));
}

static void rejectsMalformedReceive() {
    uint8_t packet[32] = {9, 1, 'x'};
    const auto ignore = [](unsigned, const uint8_t *, uint32_t) {};
    CHECK(!wire::decodeReceive(ch348, packet, 32, ignore));
    packet[0] = 0;
    packet[1] = 31;
    CHECK(!wire::decodeReceive(ch348, packet, 32, ignore));
}

struct Events {
    std::vector<unsigned> transmit, errors;
    uint8_t modem[8] = {};
    void transmitReported(unsigned port) { transmit.push_back(port); }
    void modemChanged(unsigned port, uint8_t report) { modem[port] = wire::mergeModem(modem[port], report); }
    void modemAnswered(unsigned port, uint8_t report) { modem[port] = wire::mergeModem(modem[port], report); }
    void lineError(unsigned port, uint8_t) { errors.push_back(port); }
};

static void decodesStatusCapturedFromBoard() {
    const uint8_t captured[] = {0xc0, 0xa1, 0x00, 0x00, 0x01, 0xc2, 0x00, 0x00, 0x00, 0x08, 0x05, 0x00, 0x80, 0x02, 0x00,
                                0xc0, 0x85, 0x06, 0xe0, 0x80, 0x00, 0x0e, 0x81, 0x02, 0x00};
    Events events;
    CHECK(wire::decodeStatus(ch348, captured, sizeof(captured), events));
    CHECK((events.transmit == std::vector<unsigned>{0, 1}));
    CHECK(events.modem[0] == 0 && events.errors.empty());
    CHECK(!wire::decodeStatus(ch348, captured, 11, events));
}

static void encodesLineSettings() {
    const auto octal = wire::programLine(ch348, 2, {6000000, 8, 2, wire::Parity::None});
    const uint8_t expected[] = {0x92, 0xa1, 2, 0x00, 0x5b, 0x8d, 0x80, 0, 0, 8, 2, 0};
    CHECK(octal.count == 1 && octal.items[0].size == 12 && !memcmp(octal.items[0].bytes, expected, 12));
    const auto quad = wire::programLine(ch9344, 1, {115200, 7, 4, wire::Parity::Even});
    CHECK(quad.count == 4 && quad.items[2].bytes[1] == 0x1b && quad.items[2].bytes[2] == 0x1e);
    CHECK(quad.items[3].bytes[0] == 0x95 && quad.items[3].bytes[2] == 5);
    const auto flow = wire::programFlow(ch9344, 1, true, 0x02);
    CHECK(flow.count == 2 && flow.items[0].bytes[2] == 0x0c && flow.items[1].bytes[2] == 0x51);
    CHECK(wire::programFlow(ch348, 0, false, 0).count == 1);
    CHECK(wire::baudDivisor(9600) == 12 && wire::baudDivisor(921600) == 3);
    CHECK(!wire::supports(ch348, {12000000, 8, 2, wire::Parity::None}));
    CHECK(wire::supports(ch9344, {12000000, 8, 2, wire::Parity::None}));
}

static void pacesPackets() {
    wire::Pacer pacer;
    const wire::LineSettings fast{6000000, 8, 2, wire::Parity::None};
    pacer.configure(fast, 0);
    const uint64_t packetTime = 509 * fast.nanosecondsPerByte();
    pacer.submitted(509, 1000);
    CHECK(pacer.reported(1100) && !pacer.busy());
    pacer.submitted(509, 1200);
    CHECK(!pacer.reported(1300) && pacer.busy());
    CHECK(pacer.reported(1000 + packetTime + 200));
    const wire::LineSettings half{3000000, 8, 2, wire::Parity::None};
    pacer.reset();
    pacer.submitted(500, 1000);
    CHECK(pacer.sending(1000 + 500 * fast.nanosecondsPerByte() - 1));
    pacer.configure(half, 1000);
    CHECK(pacer.reported(2000) && pacer.sending(1000 + 499 * half.nanosecondsPerByte()));
    CHECK(!pacer.sending(3000 + wire::Pacer::kClockMargin + 500 * half.nanosecondsPerByte()));
    pacer.configure({1200, 8, 2, wire::Parity::None}, 1u << 30);
    CHECK(pacer.packetSize() == 128);
}

static void neverOverwritesUnsentPackets() {
    for (uint32_t baud : {9600u, 115200u, 921600u, 6000000u}) {
        for (uint64_t overhead : {0u, 65000u}) {
            wire::Pacer pacer;
            const wire::LineSettings settings{baud, 8, 2, wire::Parity::None};
            pacer.configure(settings, 0);
            const uint64_t byteTime = settings.nanosecondsPerByte();
            uint64_t ends[2] = {}, reportAt = UINT64_MAX, lastEnd = 0, now = 1000;
            uint32_t random = baud;
            for (unsigned packet = 0; packet < 5000; ++packet) {
                random = random * 1664525 + 1013904223;
                const uint32_t size = (random >> 20) % 4 == 0 ? 1 + (random >> 8) % 509 : 509;
                CHECK(ends[packet % wire::Pacer::kChipSlots] <= now);
                pacer.submitted(size, now);
                const uint64_t starts = (lastEnd > now ? lastEnd : now) + overhead;
                lastEnd = ends[packet % 2] = starts + size * byteTime;
                reportAt = starts + 20000;
                CHECK(pacer.sending(lastEnd - 1));
                const uint64_t loadedAt = lastEnd - (size < 448 ? size : 448) * byteTime;
                const uint64_t early = loadedAt > now ? loadedAt : now;
                now = reportAt;
                if (early < starts && !pacer.reported(early)) {
                    now = pacer.previousDoneAt();
                    CHECK(pacer.previousDone(now));
                } else if (pacer.busy()) {
                    CHECK(pacer.reported(reportAt));
                }
                now += 30000;
            }
        }
    }
}

struct SimulatedChip {
    uint32_t asked[8] = {};
    uint32_t actual[8] = {};
    bool fast = false;

    bool operator()(unsigned port, const wire::LineSettings &settings) {
        asked[port] = settings.baud;
        unsigned above = 0;
        for (unsigned i = 1; i < 8; ++i) above += asked[i] >= 4500000;
        const bool next = fast ? above != 0 : above == 7;
        if (next != fast)
            for (unsigned i = 1; i < 8; ++i) actual[i] = next ? actual[i] * 2 : actual[i] / 2;
        fast = next;
        actual[port] = !fast && settings.baud > 4500000 ? 4500000 : settings.baud;
        return true;
    }
};

static void keepsSharedClockCorrect() {
    const uint32_t bauds[] = {9600, 115200, 921600, 3000000, 4499999, 4500000, 5000000, 6000000};
    uint32_t random = 1;
    for (bool startFast : {false, true}) {
        SimulatedChip chip;
        chip.fast = startFast;
        for (auto &baud : chip.asked) baud = startFast ? 6000000 : 9600;
        wire::SharedClock clock;
        CHECK(clock.initialize(chip) && !clock.fast() && !chip.fast);
        uint32_t wanted[8];
        for (auto &baud : wanted) baud = 0;
        unsigned timesAllClosed = 0;
        for (int i = 0; i < 20000; ++i) {
            random = random * 1664525 + 1013904223;
            const unsigned port = 1 + (random >> 8) % 7;
            const bool close = (random >> 24) % 3 == 0;
            wanted[port] = close ? 0 : bauds[(random >> 16) % 8];
            CHECK(close ? clock.park(port, chip) : clock.apply(port, {wanted[port], 8, 2, wire::Parity::None}, chip));
            for (unsigned check = 1; check < 8; ++check) CHECK(wanted[check] == 0 || chip.actual[check] == wanted[check]);
            CHECK(chip.fast == clock.fast());
            if (std::all_of(wanted + 1, wanted + 8, [](uint32_t baud) { return baud == 0; })) {
                CHECK(!clock.fast());
                ++timesAllClosed;
            }
        }
        CHECK(timesAllClosed > 0);
    }
}

static void leavesNeighboursAlone() {
    for (const uint32_t highest : {3000000u, 6000000u}) {
        SimulatedChip chip;
        wire::SharedClock clock;
        CHECK(clock.initialize(chip));
        if (highest == 6000000) CHECK(clock.apply(1, {highest, 8, 2, wire::Parity::None}, chip));
        for (unsigned round = 0; round < 50; ++round) {
            const unsigned port = 2 + round % 6;
            unsigned touched = 0;
            const auto watch = [&](unsigned target, const wire::LineSettings &settings) {
                touched |= 1u << target;
                return chip(target, settings);
            };
            CHECK(clock.apply(port, {round % 2 ? 9600u : highest, 8, 2, wire::Parity::None}, watch));
            if (round % 3 == 0) CHECK(clock.park(port, watch));
            CHECK(touched == 1u << port);
        }
    }
}

static void wrapsRing() {
    uint8_t storage[8] = {};
    const wire::Ring ring{storage, 8};
    const uint8_t in[6] = {1, 2, 3, 4, 5, 6};
    uint8_t out[6] = {};
    ring.write(UINT32_MAX - 2, in, 6);
    ring.read(UINT32_MAX - 2, out, 6);
    CHECK(!memcmp(in, out, 6));
}

static void setsReceiveLatency() {
    CHECK(wire::idleTimeoutFor(1) == 1 && wire::idleTimeoutFor(250) == 2 && wire::idleTimeoutFor(1000000) == 255);
    wire::LineSettings settings{115200, 8, 2, wire::Parity::None};
    CHECK(wire::programLine(ch348, 0, settings).items[0].bytes[10] == 2);
    settings.idleTimeout = 1;
    CHECK(wire::programLine(ch348, 0, settings).items[0].bytes[10] == 1);
}

struct SimulatedCh344 {
    cdc::Model model;
    struct Port {
        uint32_t baud;
        unsigned dataBits, stopBits, parity;
        bool dtr, rts, automaticFlow, breaking;
    } ports[4] = {};

    static int portFrom(uint8_t code, uint8_t base) {
        if (code == base || code == base + 1) return code - base;
        if (code == base + 0x10 || code == base + 0x11) return code - base - 0x10 + 2;
        return -1;
    }

    bool apply(const cdc::Request &request) {
        if (request.code == 0xa8) {
            ports[request.value & 0xff].breaking = (request.value >> 8) != 0;
            return (request.value & 0xff) < 4;
        }
        if (const int port = portFrom(request.code, 0xa4); port >= 0) {
            const uint16_t outputs = uint16_t(~request.value);
            ports[port].dtr = outputs & 0x20;
            ports[port].rts = outputs & 0x40;
            ports[port].automaticFlow = outputs & 0x80;
            return true;
        }
        const int port = portFrom(request.code, 0xa1);
        if (port < 0 || (request.value & 0xff) != 0x8c || (request.value & 0xc000) != 0xc000) return false;
        const uint8_t line = request.value >> 8, low = request.index & 0xff, high = request.index >> 8;
        ports[port].dataBits = 5 + (line & 3);
        ports[port].stopBits = line & 4 ? 2 : 1;
        ports[port].parity = line & 8 ? 1 + ((line >> 4) & 3) : 0;
        const uint32_t clocks[] = {11719, 93750, 750000, 6000000, 0, 0, 0, 12000000};
        if (low < 8 && clocks[low] != 0 && !(model == cdc::Model::Q && expectFine)) ports[port].baud = clocks[low] / (256 - high);
        else ports[port].baud = (uint32_t(low) << 8 | high) * 200;
        return true;
    }

    bool expectFine = false;
};

static void programsCh344() {
    for (const auto model : {cdc::Model::L1, cdc::Model::L2, cdc::Model::Q}) {
        SimulatedCh344 chip{model};
        for (unsigned port = 0; port < cdc::kPortCount; ++port) {
            for (uint32_t baud : {50u, 300u, 1200u, 9600u, 57600u, 115200u, 256000u, 460800u, 921600u, 1000000u, 2000000u, 3000000u, 6000000u}) {
                for (unsigned parity = 0; parity <= 4; ++parity) {
                    const wire::LineSettings settings{baud, uint8_t(5 + parity % 4), uint8_t(parity % 2 ? 4 : 2), wire::Parity(parity)};
                    CHECK(cdc::supports(model, settings));
                    chip.expectFine = baud > 358400;
                    CHECK(chip.apply(cdc::programLine(model, port, settings)));
                    const auto &set = chip.ports[port];
                    CHECK(set.baud > baud - baud / 33 && set.baud < baud + baud / 33);
                    CHECK(set.dataBits == settings.dataBits && set.stopBits == settings.halfStopBits / 2u && set.parity == parity);
                }
            }
            CHECK(chip.apply(cdc::programOutputs(port, true, false, false)));
            CHECK(chip.ports[port].dtr && !chip.ports[port].rts && !chip.ports[port].automaticFlow);
            CHECK(chip.apply(cdc::programOutputs(port, false, false, true)));
            CHECK(!chip.ports[port].dtr && chip.ports[port].rts && chip.ports[port].automaticFlow);
            CHECK(chip.apply(cdc::sendBreak(port, true)) && chip.ports[port].breaking);
            CHECK(chip.apply(cdc::sendBreak(port, false)) && !chip.ports[port].breaking);
        }
    }
    CHECK(!cdc::supports(cdc::Model::L1, {5000000, 8, 2, wire::Parity::None}));
    CHECK(cdc::supports(cdc::Model::Q, {5000000, 8, 2, wire::Parity::None}));
    CHECK(!cdc::supports(cdc::Model::Q, {0, 8, 2, wire::Parity::None}));
}

static void readsCh344Status() {
    CHECK(cdc::identify({0x43, 0xc0, 0, 0, 0, 0, 0, 0}) == cdc::Model::L1);
    CHECK(cdc::identify({0x50, 0xc0, 0, 0, 0, 0, 0, 0}) == cdc::Model::L2);
    CHECK(cdc::identify({0x43, 0x48, 0, 0, 0, 0, 0, 0}) == cdc::Model::Q);
    const uint8_t modem[] = {0, 0x08, 0, 0xf6};
    CHECK(cdc::decodeStatus(cdc::Model::Q, modem, 4).modem == (wire::modem::kCts | wire::modem::kCarrier));
    CHECK(cdc::decodeStatus(cdc::Model::L1, modem, 4).modem == wire::modem::kCts);
    const uint8_t framing[] = {0, 0x44, 0, 0};
    CHECK(cdc::decodeStatus(cdc::Model::Q, framing, 4).framing && !cdc::decodeStatus(cdc::Model::Q, framing, 4).parity);
    CHECK(!cdc::decodeStatus(cdc::Model::Q, framing, 3).hasError());
    const uint8_t other[] = {1, 0x08, 0, 0};
    CHECK(!cdc::decodeStatus(cdc::Model::L1, other, 4).hasModem);
}

static void movesQueuedData() {
    alignas(4) uint32_t indexes[4] = {0xfffffff0, 0xfffffff0, 0xfffffff0, 0xfffffff0};
    uint8_t received[64], transmitted[64], out[64];
    wire::SerialQueue queue;
    queue.connect({&indexes[0], &indexes[1], &indexes[2], &indexes[3]}, {received, 64}, {transmitted, 64});
    uint8_t in[80];
    for (unsigned i = 0; i < sizeof(in); ++i) in[i] = uint8_t(i);
    CHECK(queue.receive(in, 80) == 63 && indexes[0] == 0xfffffff0);
    queue.publishReceived();
    CHECK(indexes[0] == 0x2f && received[0x30] == 0 && received[0] == 16);
    indexes[1] = indexes[0];
    CHECK(queue.receive(in, 10) == 10);
    wire::Ring{transmitted, 64}.write(indexes[2], in, 40);
    indexes[2] += 40;
    CHECK(queue.waiting() == 40 && queue.take(out, 25) == 25 && queue.take(out + 25, 64) == 15 && memcmp(out, in, 40) == 0);
    wire::CompletionLedger ledger;
    ledger.restart(0xfffffff0, 0);
    CHECK(ledger.complete(25));
    queue.release(ledger.completed());
    CHECK(indexes[3] == 0xfffffff0 + 25);
    ledger.advance(5);
    CHECK(ledger.completed() == 0xfffffff0 + 30);
    queue.discardTransmit();
    ledger.restart(queue.taken(), 1);
    CHECK(indexes[3] == indexes[2] && !ledger.complete(15) && ledger.completed() == indexes[2]);
}

static void releasesSpaceInBlocks() {
    static uint8_t received[4096], transmitted[4096], out[509];
    uint32_t indexes[4] = {0, 0, 0xffffff00, 0xffffff00};
    wire::SerialQueue queue;
    queue.connect({&indexes[0], &indexes[1], &indexes[2], &indexes[3]}, {received, 4096}, {transmitted, 4096});
    indexes[2] += 1600;
    for (const uint32_t freed : {0u, 0u, 1024u, 1600u}) {
        queue.take(out, sizeof(out));
        queue.releaseBlocks();
        CHECK(indexes[3] == 0xffffff00 + freed);
    }
}

int main() {
    decodesStatusCapturedFromBoard();
    encodesLineSettings();
    pacesPackets();
    neverOverwritesUnsentPackets();
    keepsSharedClockCorrect();
    leavesNeighboursAlone();
    wrapsRing();
    setsReceiveLatency();
    programsCh344();
    readsCh344Status();
    movesQueuedData();
    releasesSpaceInBlocks();
    identifiesChips();
    routesReceiveRecords();
    rejectsMalformedReceive();
    puts("wire tests passed");
}
