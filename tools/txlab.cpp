#include "wire.hpp"

#include <libusb.h>
#include <atomic>
#include <chrono>
#include <mutex>
#include <stdio.h>
#include <stdlib.h>
#include <thread>
#include <vector>

using Clock = std::chrono::steady_clock;
static libusb_device_handle *device;
static wire::Chip chip;
static std::atomic<bool> running{true};
static std::mutex guard;
struct Empty { unsigned port; double at; };
static std::vector<Empty> empties;
static Clock::time_point origin;
static std::atomic<uint64_t> received{0};

static double now() { return std::chrono::duration<double, std::micro>(Clock::now() - origin).count(); }

static void readStatus() {
    uint8_t packet[512];
    int moved = 0;
    while (running) {
        if (libusb_bulk_transfer(device, 0x81, packet, 512, &moved, 50) || moved < 3) continue;
        const double at = now();
        std::lock_guard lock(guard);
        for (int i = 0; i + 2 < moved;) {
            const uint8_t reg = packet[i + 1];
            if (reg == 0xa1) { i += 12; continue; }
            if (reg == 0x85 || (reg >= 0x97 && reg <= 0x9d)) { i += 4; continue; }
            if ((reg & 0x0f) == 2) empties.push_back({unsigned(packet[i] & 0x0f), at});
            i += 3;
        }
    }
}

static void readData() {
    uint8_t packet[512];
    int moved = 0;
    while (running)
        if (!libusb_bulk_transfer(device, 0x82, packet, 512, &moved, 50)) received += uint64_t(moved);
}

static void command(std::vector<uint8_t> bytes) {
    int moved = 0;
    const int result = libusb_bulk_transfer(device, 0x01, bytes.data(), int(bytes.size()), &moved, 1000);
    if (result) printf("command failed %s\n", libusb_error_name(result));
}

static void configure(uint8_t port, uint32_t baud) {
    const uint32_t timeout = 150000 / baud + 1;
    command({uint8_t(0x90 | port), 0xa1, port, uint8_t(baud >> 24), uint8_t(baud >> 16), uint8_t(baud >> 8), uint8_t(baud),
             0, 0, 8, uint8_t(timeout < 5 ? 5 : timeout), 0});
    command({0xc0, uint8_t(chip.registerBase(port) + 1), 0x0f});
    command({0xc0, uint8_t(chip.registerBase(port) + 2), 0x87});
    command({0x80, uint8_t(chip.registerBase(port) + 4), 0x50});
}

static std::vector<uint8_t> record(uint8_t port, uint32_t size) {
    std::vector<uint8_t> bytes{port, uint8_t(size), uint8_t(size >> 8)};
    bytes.resize(size + 3, 0x55);
    return bytes;
}

static int send(uint8_t port, uint32_t size, unsigned timeoutMs) {
    auto bytes = record(port, size);
    int moved = 0;
    return libusb_bulk_transfer(device, 0x02, bytes.data(), int(bytes.size()), &moved, timeoutMs);
}

static double lastEmpty(unsigned port) {
    std::lock_guard lock(guard);
    double at = -1;
    for (const auto &empty : empties) if (empty.port == port) at = empty.at;
    return at;
}

static void restart() {
    std::lock_guard lock(guard);
    empties.clear();
    origin = Clock::now();
}

static void pause(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

[[maybe_unused]] static void measureDepth(uint8_t slow, uint32_t size) {
    configure(slow, 9600);
    configure(uint8_t(slow ^ 1), 6000000);
    pause(20);
    restart();
    int accepted = 0;
    while (accepted < 200 && send(slow, size, 100) == 0) ++accepted;
    const double blockedAt = now();
    printf("slow port %u took %d packets of %u (%u bytes) before blocking, %.0f ms\n", slow, accepted, size,
           accepted * size, blockedAt / 1000);
    const double before = now();
    const int other = send(uint8_t(slow ^ 1), 100, 3000);
    printf("  other port %s after %.1f ms\n", libusb_error_name(other), (now() - before) / 1000);
    command({0xc0, uint8_t(chip.registerBase(slow) + 2), 0x87});
    pause(200);
    const double after = now();
    const int again = send(uint8_t(slow ^ 1), 100, 3000);
    printf("  after buffer reset %s in %.1f ms\n", libusb_error_name(again), (now() - after) / 1000);
    configure(slow, 6000000);
    pause(1500);
}

[[maybe_unused]] static void measureInterference(int queued) {
    configure(1, 9600);
    configure(0, 6000000);
    pause(20);
    restart();
    for (int i = 0; i < queued; ++i) send(1, 509, 2000);
    double worst = 0, total = 0;
    for (int i = 0; i < 40; ++i) {
        const double before = now();
        send(0, 509, 3000);
        const double took = now() - before;
        worst = took > worst ? took : worst;
        total += took;
    }
    printf("slow port holds %d packets, fast port packet mean %.0f us worst %.0f us\n", queued, total / 40, worst);
    command({0xc0, uint8_t(chip.registerBase(1) + 2), 0x87});
    configure(1, 6000000);
    pause(1200);
}

[[maybe_unused]] static void measureDrain(uint32_t baud, int packets) {
    configure(0, baud);
    pause(20);
    restart();
    for (int i = 0; i < packets; ++i) send(0, 509, 5000);
    const double expected = packets * 509 * 10e6 / baud;
    pause(int(expected / 1000) + 100);
    printf("%u baud %d packets last report %.1f ms, line time %.1f ms\n", baud, packets, lastEmpty(0) / 1000, expected / 1000);
}

struct Flood { std::atomic<uint64_t> bytes{0}; std::atomic<int> active{0}; std::atomic<bool> stop{false}; int next = 0; int ports = 8; };

static void LIBUSB_CALL flooded(libusb_transfer *transfer) {
    auto &flood = *static_cast<Flood *>(transfer->user_data);
    if (transfer->status == LIBUSB_TRANSFER_COMPLETED) flood.bytes += uint64_t(transfer->actual_length - 3);
    if (flood.stop || transfer->status != LIBUSB_TRANSFER_COMPLETED) { --flood.active; return; }
    transfer->buffer[0] = uint8_t(flood.next++ % flood.ports);
    if (libusb_submit_transfer(transfer)) --flood.active;
}

[[maybe_unused]] static void measureFlood(int ports, int inFlight) {
    for (uint8_t port = 0; port < 8; ++port) configure(port, 6000000);
    pause(100);
    static uint8_t buffers[64][512];
    Flood flood;
    flood.ports = ports;
    std::vector<libusb_transfer *> transfers;
    for (int i = 0; i < inFlight; ++i) {
        const auto bytes = record(uint8_t(flood.next++ % ports), 509);
        memcpy(buffers[i], bytes.data(), 512);
        auto *transfer = libusb_alloc_transfer(0);
        libusb_fill_bulk_transfer(transfer, device, 0x02, buffers[i], 512, flooded, &flood, 5000);
        transfers.push_back(transfer);
        ++flood.active;
        libusb_submit_transfer(transfer);
    }
    pause(300);
    const uint64_t first = flood.bytes;
    const auto begin = Clock::now();
    pause(1000);
    const double seconds = std::chrono::duration<double>(Clock::now() - begin).count();
    const double rate = double(flood.bytes - first) / seconds;
    flood.stop = true;
    while (flood.active) pause(5);
    printf("%d ports, %d writes in flight: %.2f MB/s total, %.0f KB/s per port, %.1f%% of 6 Mbaud\n", ports, inFlight, rate / 1e6,
           rate / ports / 1e3, rate / ports / 6000.0);
    for (auto *transfer : transfers) libusb_free_transfer(transfer);
    pause(200);
}

static void measureCapacity(int ports, int packets, uint32_t baud) {
    for (uint8_t port = 0; port < 8; ++port) configure(port, baud);
    pause(20);
    restart();
    static uint8_t buffers[1024][512];
    std::vector<libusb_transfer *> transfers;
    static std::atomic<int> pending;
    static std::atomic<double> acceptedAt;
    pending = ports * packets;
    for (int i = 0; i < ports * packets; ++i) {
        const auto bytes = record(uint8_t(i % ports), 509);
        memcpy(buffers[i], bytes.data(), 512);
        auto *transfer = libusb_alloc_transfer(0);
        libusb_fill_bulk_transfer(transfer, device, 0x02, buffers[i], 512, [](libusb_transfer *) { if (--pending == 0) acceptedAt = now(); }, nullptr, 5000);
        libusb_submit_transfer(transfer);
        transfers.push_back(transfer);
    }
    const double line = packets * 509 * 10e6 / baud;
    const auto waitUntil = Clock::now() + std::chrono::milliseconds(int(line / 1000) + 60);
    while (pending || Clock::now() < waitUntil) {
        timeval slice{0, 1000};
        libusb_handle_events_timeout(nullptr, &slice);
    }
    const double expected = line - 445 * 10e6 / baud;
    printf("%d ports x %2d packets (%6d bytes each) accepted in %.1f ms, line time %.1f ms, last report %%:", ports, packets, packets * 509,
           acceptedAt.load() / 1000, line / 1000);
    for (int port = 0; port < ports; ++port) printf(" %4.0f", 100 * lastEmpty(unsigned(port)) / expected);
    printf("\n");
    for (auto *transfer : transfers) libusb_free_transfer(transfer);
}

int main() {
    libusb_init(nullptr);
    device = libusb_open_device_with_vid_pid(nullptr, wire::kVendorWch, wire::kProductCh348);
    if (!device) return puts("no CH348"), 1;
    libusb_reset_device(device);
    libusb_set_configuration(device, 1);
    if (libusb_claim_interface(device, 0)) return puts("claim failed"), 1;
    uint8_t reply[4] = {};
    libusb_control_transfer(device, 0xc0, wire::kRequestVersion, 0, 0, reply, 4, 1000);
    chip = wire::Chip::identify(wire::kProductCh348, reply);
    origin = Clock::now();
    std::thread status(readStatus), data(readData);
    if (chip.version >= 0x8a) command({0x90, 0x9d, 1, 0, 0, 0, 0, 0});
    for (int packets : {8, 32, 120, 250, 500, 1000}) measureCapacity(1, packets, 6000000);
    for (int packets : {8, 32, 64, 128}) measureCapacity(8, packets, 6000000);
    for (int packets : {8, 32, 64}) measureCapacity(1, packets, 460800);
    running = false;
    status.join();
    data.join();
    libusb_release_interface(device, 0);
    libusb_close(device);
}
