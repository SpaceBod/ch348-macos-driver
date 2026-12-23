#pragma once

#include "queue.hpp"

#include <DriverKit/DriverKit.h>
#include <SerialDriverKit/SerialPortInterface.h>
#include <stdio.h>
#include <time.h>

namespace driver {

constexpr uint32_t kRestartRequest = 0xffffffff;
constexpr uint32_t kSleepRequest = 0xfffffffe;
constexpr uint32_t kWakeRequest = 0xfffffffd;

inline uint64_t uptime() { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }

struct NamedNumber {
    const char *name;
    uint64_t value;
};

template <size_t Count>
void publishNumbers(IOService *service, const NamedNumber (&entries)[Count]) {
    const auto values = OSDictionary::withCapacity(Count);
    if (values == nullptr) return;
    for (const auto &entry : entries) {
        auto number = OSNumber::withNumber(entry.value, 64);
        if (number != nullptr) values->setObject(entry.name, number);
        OSSafeReleaseNULL(number);
    }
    service->SetProperties(values);
    values->release();
}

inline kern_return_t copyNumber(IOService *service, const char *name, uint32_t *value) {
    OSDictionary *properties = nullptr;
    const kern_return_t result = service->CopyProperties(&properties);
    if (result != kIOReturnSuccess) return result;
    const auto number = OSDynamicCast(OSNumber, properties->getObject(name));
    if (number != nullptr) *value = number->unsigned32BitValue();
    const bool found = number != nullptr;
    OSSafeReleaseNULL(properties);
    return found ? kIOReturnSuccess : kIOReturnNotFound;
}

inline kern_return_t nameTerminal(IOService *service, const char *chip, uint32_t location, unsigned port) {
    char place[9], prefix[24], suffix[16];
    snprintf(place, sizeof(place), "%08x", location);
    for (int end = 7; end > 0 && place[end] == '0'; --end) place[end] = 0;
    snprintf(prefix, sizeof(prefix), "usbserial-%s-", chip);
    snprintf(suffix, sizeof(suffix), "%s-U%u", place, port);
    auto names = OSDictionary::withCapacity(2);
    auto base = OSString::withCString(prefix);
    auto ending = OSString::withCString(suffix);
    kern_return_t result = kIOReturnNoMemory;
    if (names != nullptr && base != nullptr && ending != nullptr) {
        names->setObject("IOTTYBaseName", base);
        names->setObject("IOTTYSuffix", ending);
        result = service->SetProperties(names);
    }
    OSSafeReleaseNULL(names);
    OSSafeReleaseNULL(base);
    OSSafeReleaseNULL(ending);
    return result;
}

inline kern_return_t shareQueue(IOService *service, IOService *device) {
    IODispatchQueue *queue = nullptr;
    kern_return_t result = device->CopyDispatchQueue(kIOServiceDefaultQueueName, &queue);
    if (result == kIOReturnSuccess) result = service->SetDispatchQueue(kIOServiceDefaultQueueName, queue);
    OSSafeReleaseNULL(queue);
    return result;
}

class PortQueues : public wire::SerialQueue {
public:
    kern_return_t map(IOMemoryDescriptor *interface, IOMemoryDescriptor *receive, IOMemoryDescriptor *transmit) {
        IOMemoryDescriptor *const memories[] = {interface, receive, transmit};
        for (unsigned i = 0; i < 3; ++i) {
            const kern_return_t result = memories[i]->CreateMapping(0, 0, 0, 0, 0, &maps_[i]);
            if (result != kIOReturnSuccess) {
                unmap();
                return result;
            }
        }
        const auto shared = reinterpret_cast<driverkit::serial::SerialPortInterface *>(maps_[0]->GetAddress());
        uint32_t *const indexes[] = {&shared->rxPI, &shared->rxCI, &shared->txPI, &shared->txCI};
        for (uint32_t *index : indexes) __atomic_store_n(index, 0, __ATOMIC_RELEASE);
        connect({&shared->rxPI, &shared->rxCI, &shared->txPI, &shared->txCI},
                {reinterpret_cast<uint8_t *>(maps_[1]->GetAddress()) + shared->rxqoffset, 1u << shared->rxqlogsz},
                {reinterpret_cast<uint8_t *>(maps_[2]->GetAddress()) + shared->txqoffset, 1u << shared->txqlogsz});
        return kIOReturnSuccess;
    }

    void unmap() {
        disconnect();
        for (auto &map : maps_) OSSafeReleaseNULL(map);
    }

private:
    IOMemoryMap *maps_[3] = {};
};

}
