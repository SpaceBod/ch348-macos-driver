#include "wire.hpp"

#include <libusb.h>
#include <stdio.h>
#include <stdlib.h>
#include <chrono>

int main(int argc, char **argv) {
    const int seconds = argc > 1 ? atoi(argv[1]) : 3;
    const uint32_t baud = argc > 2 ? uint32_t(atoi(argv[2])) : 115200;
    libusb_context *context;
    libusb_init(&context);
    uint16_t product = wire::kProductCh348;
    libusb_device_handle *device = libusb_open_device_with_vid_pid(context, wire::kVendorWch, product);
    if (!device) {
        product = wire::kProductCh9344;
        device = libusb_open_device_with_vid_pid(context, wire::kVendorWch, product);
    }
    if (!device) return puts("no supported device"), 1;

    int configuration = -1;
    libusb_get_configuration(device, &configuration);
    printf("current configuration %d\n", configuration);
    if (configuration != 1) printf("set configuration %s\n", libusb_error_name(libusb_set_configuration(device, 1)));
    printf("claim %s\n", libusb_error_name(libusb_claim_interface(device, 0)));

    libusb_config_descriptor *descriptor;
    libusb_get_active_config_descriptor(libusb_get_device(device), &descriptor);
    uint8_t in[2] = {}, out[2] = {};
    int inputs = 0, outputs = 0;
    for (int i = 0; i < descriptor->bNumInterfaces; ++i) {
        const auto &interface = descriptor->interface[i].altsetting[0];
        for (int e = 0; e < interface.bNumEndpoints; ++e) {
            const auto &endpoint = interface.endpoint[e];
            printf("interface %d endpoint 0x%02x attributes %d packet %d interval %d\n", i,
                   endpoint.bEndpointAddress, endpoint.bmAttributes, endpoint.wMaxPacketSize, endpoint.bInterval);
            if (endpoint.bEndpointAddress & 0x80) { if (inputs < 2) in[inputs++] = endpoint.bEndpointAddress; }
            else if (outputs < 2) out[outputs++] = endpoint.bEndpointAddress;
        }
    }

    uint8_t reply[4] = {};
    const int length = libusb_control_transfer(device, 0xc0, wire::kRequestVersion, 0, 0, reply, 4, 1000);
    const auto chip = wire::Chip::identify(product, reply);
    printf("version %d bytes %02x %02x %02x %02x ports %u small %d\n", length, reply[0], reply[1], reply[2], reply[3],
           chip.portCount, chip.smallPackage);

    int moved = 0;
    if (chip.family == wire::Family::Ch348) {
        for (uint8_t port = 0; port < chip.portCount; ++port) {
            const uint32_t timeout = 150000 / baud + 1;
            uint8_t line[12] = {uint8_t(0x90 | port), 0xa1, port, uint8_t(baud >> 24), uint8_t(baud >> 16),
                                uint8_t(baud >> 8), uint8_t(baud), 0, 0, 8, uint8_t(timeout < 5 ? 5 : timeout), 0};
            libusb_bulk_transfer(device, out[1], line, sizeof(line), &moved, 1000);
            uint8_t interrupts[3] = {0xc0, uint8_t(chip.registerBase(port) + 1), 0x0f};
            libusb_bulk_transfer(device, out[1], interrupts, sizeof(interrupts), &moved, 1000);
            uint8_t query[3] = {uint8_t(0x90 | port), 0x85, uint8_t(chip.registerBase(port) + 6)};
            libusb_bulk_transfer(device, out[1], query, sizeof(query), &moved, 1000);
        }
    }

    uint64_t received[wire::kMaxPorts] = {};
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
    while (std::chrono::steady_clock::now() < deadline) {
        uint8_t packet[512];
        if (libusb_bulk_transfer(device, in[0], packet, sizeof(packet), &moved, 20) == 0 && moved > 0) {
            wire::decodeReceive(chip, packet, uint32_t(moved), [&](unsigned port, const uint8_t *, uint32_t count) {
                received[port] += count;
            });
        }
        if (libusb_bulk_transfer(device, in[1], packet, sizeof(packet), &moved, 5) == 0 && moved > 0) {
            printf("status");
            for (int i = 0; i < moved; ++i) printf(" %02x", packet[i]);
            printf("\n");
        }
    }
    for (unsigned port = 0; port < chip.portCount; ++port)
        printf("port %u received %llu bytes\n", port, received[port]);
    libusb_release_interface(device, 0);
    libusb_close(device);
}
