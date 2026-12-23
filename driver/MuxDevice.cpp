#include "MuxDevice.h"
#include "MuxPort.h"
#include "clock.hpp"
#include "port_support.hpp"
#include "usb_pipe.hpp"
#include "wire.hpp"

#include <DriverKit/DriverKit.h>
#include <USBDriverKit/USBDriverKit.h>
#include <stdio.h>

namespace {

constexpr uint32_t kReceiveSlots = 64;
constexpr uint32_t kStatusSlots = 8;
constexpr uint32_t kTransmitSlots = 16;
constexpr uint32_t kCommandTimeoutMs = 1000;
constexpr uint64_t kLongestDrainMs = 2500;
constexpr uint64_t kLongestRestoreNanoseconds = 300000000;

using driver::kRetryNanoseconds;
using driver::QueuedPipe;
using driver::uptime;

}

struct MuxDevice_IVars {
    IOUSBHostDevice *device;
    IOUSBHostInterface *interface;
    QueuedPipe<kReceiveSlots, wire::kPacketSize> receive;
    QueuedPipe<kStatusSlots, wire::kPacketSize> status;
    QueuedPipe<kTransmitSlots, wire::kPacketSize> transmit;
    IOUSBHostPipe *commandPipe;
    driver::UsbBuffer commandBuffer;
    IOTimerDispatchSource *timer;
    OSAction *timerAction;
    MuxPort *ports[wire::kMaxPorts];
    wire::Chip chip;
    wire::SharedClock clock;
    kern_return_t lineResult;
    uint64_t wakeAt;
    uint32_t location;
    uint32_t sleeps;
    uint64_t restoreDeadline;
    uint32_t unansweredPorts;
    uint8_t flowPorts;
    uint32_t nextPort;
    bool deviceOpen;
    bool interfaceOpen;
    bool transmitStarved;
    bool online;
    bool suspended;
};

bool MuxDevice::init() {
    if (!super::init()) return false;
    ivars = IONewZero(MuxDevice_IVars, 1);
    return ivars != nullptr;
}

void MuxDevice::free() {
    if (ivars != nullptr) closeTransport();
    IOSafeDeleteNULL(ivars, MuxDevice_IVars, 1);
    super::free();
}

const void *MuxDevice::chipDescription() { return &ivars->chip; }
uint32_t MuxDevice::location() { return ivars->location; }
bool MuxDevice::online() { return ivars->online; }

kern_return_t IMPL(MuxDevice, Start) {
    kern_return_t result = Start(provider, SUPERDISPATCH);
    if (result != kIOReturnSuccess) return result;
    const char *stage = "open";
    result = openTransport(provider);
    if (result == kIOReturnSuccess) { stage = "pipes"; result = openPipes(); }
    if (result == kIOReturnSuccess) { stage = "identify"; result = identifyChip(); }
    if (result == kIOReturnSuccess) { stage = "handlers"; result = createHandlers(); }
    if (result == kIOReturnSuccess) { stage = "listen"; result = startListening(); }
    if (result == kIOReturnSuccess) { stage = "clock"; result = initializeClock(); }
    if (result == kIOReturnSuccess) { stage = "ports"; ivars->online = true; result = createPorts(); }
    if (result == kIOReturnSuccess) { stage = "register"; result = RegisterService(); }
    os_log(OS_LOG_DEFAULT, "CH34X build %d %{public}s 0x%x, %u ports, silicon 0x%x", DRIVER_BUILD, stage, result,
           ivars->chip.portCount, ivars->chip.version);
    if (result != kIOReturnSuccess) closeTransport();
    return result;
}

kern_return_t IMPL(MuxDevice, Stop) {
    closeTransport();
    return Stop(provider, SUPERDISPATCH);
}

kern_return_t MuxDevice::restart() {
    if (!ivars->online) return kIOReturnNotReady;
    for (unsigned port = 0; port < ivars->chip.portCount; ++port)
        if (ivars->ports[port]->sending()) return kIOReturnBusy;
    return reenumerate();
}

kern_return_t IMPL(MuxDevice, SetPowerState) {
    if (powerFlags == kIOServicePowerCapabilityOff) suspend();
    if (powerFlags == kIOServicePowerCapabilityOn) resume();
    return SetPowerState(powerFlags, SUPERDISPATCH);
}

void MuxDevice::suspend() {
    if (!ivars->online || ivars->suspended) return;
    ivars->suspended = true;
    const uint64_t now = uptime();
    uint64_t finished = now;
    for (unsigned port = 0; port < ivars->chip.portCount; ++port) {
        const uint64_t portFinished = ivars->ports[port]->finishedAt(now);
        if (portFinished > finished) finished = portFinished;
    }
    const uint64_t milliseconds = (finished - now + 999999) / 1000000;
    if (milliseconds != 0) IOSleep(milliseconds < kLongestDrainMs ? milliseconds : kLongestDrainMs);
    ivars->transmit.pause();
    ivars->receive.pause();
    ivars->status.pause();
    os_log(OS_LOG_DEFAULT, "CH34X sleeping after %llu ms", milliseconds);
}

void MuxDevice::resume() {
    if (!ivars->online || !ivars->suspended) return;
    ivars->suspended = false;
    ivars->transmit.resume();
    ivars->receive.resume();
    ivars->status.resume();
    const kern_return_t result = restoreChip();
    os_log(OS_LOG_DEFAULT, "CH34X awake 0x%x", result);
    const driver::NamedNumber entries[] = {{"Sleeps", ++ivars->sleeps}, {"WakeResult", uint32_t(result)}};
    driver::publishNumbers(this, entries);
    if (result != kIOReturnSuccess) {
        reenumerate();
        return;
    }
    wakeBy(uptime());
}

kern_return_t MuxDevice::restoreChip() {
    kern_return_t result = identifyChip();
    if (result == kIOReturnSuccess) result = startListening();
    ivars->flowPorts = 0;
    if (result == kIOReturnSuccess) result = initializeClock();
    ivars->unansweredPorts = 0;
    constexpr bool kClosedPortsFirst[] = {false, true};
    for (const bool active : kClosedPortsFirst)
        for (unsigned port = 0; port < ivars->chip.portCount && result == kIOReturnSuccess; ++port) {
            if (ivars->ports[port]->active() != active) continue;
            result = ivars->ports[port]->restore();
            if (active) ivars->unansweredPorts |= 1u << port;
        }
    ivars->restoreDeadline = uptime() + kLongestRestoreNanoseconds;
    return result;
}

kern_return_t MuxDevice::reenumerate() {
    ivars->online = false;
    ivars->transmit.abort();
    ivars->receive.abort();
    ivars->status.abort();
    return ivars->device->Reset();
}

kern_return_t MuxDevice::openTransport(IOService *provider) {
    ivars->device = OSDynamicCast(IOUSBHostDevice, provider);
    if (ivars->device == nullptr) return kIOReturnBadArgument;
    ivars->device->retain();
    kern_return_t result = ivars->device->Open(this, 0, 0);
    if (result != kIOReturnSuccess) return result;
    ivars->deviceOpen = true;

    driver::copyNumber(ivars->device, "locationID", &ivars->location);

    result = ivars->device->SetConfiguration(1, false);
    if (result != kIOReturnSuccess) return result;
    uintptr_t iterator = 0;
    result = ivars->device->CreateInterfaceIterator(&iterator);
    if (result != kIOReturnSuccess) return result;
    result = ivars->device->CopyInterface(iterator, &ivars->interface);
    ivars->device->DestroyInterfaceIterator(iterator);
    if (result != kIOReturnSuccess) return result;
    if (ivars->interface == nullptr) return kIOReturnNotFound;
    result = ivars->interface->Open(this, 0, 0);
    ivars->interfaceOpen = result == kIOReturnSuccess;
    return result;
}

kern_return_t MuxDevice::openPipes() {
    const auto configuration = ivars->interface->CopyConfigurationDescriptor();
    if (configuration == nullptr) return kIOReturnNoMemory;
    const auto interface = ivars->interface->GetInterfaceDescriptor(configuration);
    IOUSBHostPipe **inputs[] = {&ivars->receive.pipe, &ivars->status.pipe};
    IOUSBHostPipe **outputs[] = {&ivars->transmit.pipe, &ivars->commandPipe};
    unsigned inputCount = 0, outputCount = 0;
    kern_return_t result = interface == nullptr ? kIOReturnUnsupported : kIOReturnSuccess;
    const IOUSBDescriptorHeader *previous = nullptr;
    while (result == kIOReturnSuccess) {
        const auto endpoint = IOUSBGetNextEndpointDescriptor(configuration, interface, previous);
        if (endpoint == nullptr) break;
        previous = reinterpret_cast<const IOUSBDescriptorHeader *>(endpoint);
        const bool isInput = (endpoint->bEndpointAddress & 0x80) != 0;
        unsigned &count = isInput ? inputCount : outputCount;
        if (count == 2 || endpoint->wMaxPacketSize != wire::kPacketSize) result = kIOReturnUnsupported;
        else result = ivars->interface->CopyPipe(endpoint->bEndpointAddress, (isInput ? inputs : outputs)[count++]);
    }
    IOUSBHostFreeDescriptor(configuration);
    if (result == kIOReturnSuccess && (inputCount != 2 || outputCount != 2)) result = kIOReturnUnsupported;
    if (result == kIOReturnSuccess) result = ivars->receive.prepare(ivars->device, kIOMemoryDirectionIn, [this](size_t size, OSAction **action) { return CreateActionReceiveComplete(size, action); });
    if (result == kIOReturnSuccess) result = ivars->status.prepare(ivars->device, kIOMemoryDirectionIn, [this](size_t size, OSAction **action) { return CreateActionStatusComplete(size, action); });
    if (result == kIOReturnSuccess) result = ivars->transmit.prepare(ivars->device, kIOMemoryDirectionInOut, [this](size_t size, OSAction **action) { return CreateActionTransmitComplete(size, action); });
    if (result == kIOReturnSuccess) result = ivars->commandBuffer.allocate(ivars->device, kIOMemoryDirectionInOut, wire::kPacketSize);
    return result;
}

kern_return_t MuxDevice::identifyChip() {
    uint32_t product = 0;
    kern_return_t result = driver::copyNumber(ivars->device, "idProduct", &product);
    if (result != kIOReturnSuccess) return result;

    constexpr uint8_t kVendorDeviceIn = 0xc0;
    uint16_t length = 0;
    result = ivars->device->DeviceRequest(this, kVendorDeviceIn, wire::kRequestVersion, 0, 0, 4,
                                          ivars->commandBuffer.memory, &length, kCommandTimeoutMs);
    if (result != kIOReturnSuccess) return result;
    if (length != 4) return kIOReturnUnderrun;
    uint8_t reply[4];
    memcpy(reply, ivars->commandBuffer.bytes, sizeof(reply));
    ivars->chip = wire::Chip::identify(uint16_t(product), reply);
    if (!wire::supportsIndependentUpload(ivars->chip)) return kIOReturnSuccess;
    const auto upload = wire::enableIndependentUpload(ivars->chip);
    return command(&upload);
}

kern_return_t MuxDevice::createHandlers() {
    kern_return_t result = CreateActionTimerFired(0, &ivars->timerAction);
    IODispatchQueue *queue = nullptr;
    if (result == kIOReturnSuccess) result = CopyDispatchQueue(kIOServiceDefaultQueueName, &queue);
    if (result == kIOReturnSuccess) result = IOTimerDispatchSource::Create(queue, &ivars->timer);
    OSSafeReleaseNULL(queue);
    if (result == kIOReturnSuccess) result = ivars->timer->SetHandler(ivars->timerAction);
    if (result == kIOReturnSuccess) result = ivars->timer->SetEnable(true);
    return result;
}

kern_return_t MuxDevice::createPorts() {
    for (unsigned index = 0; index < ivars->chip.portCount; ++index) {
        char key[8];
        snprintf(key, sizeof(key), "Port%u", index);
        IOService *service = nullptr;
        kern_return_t result = Create(this, key, &service);
        if (result != kIOReturnSuccess) return result;
        ivars->ports[index] = OSDynamicCast(MuxPort, service);
        if (ivars->ports[index] == nullptr) {
            OSSafeReleaseNULL(service);
            return kIOReturnUnsupported;
        }
        if (!ivars->ports[index]->started()) result = ivars->ports[index]->Start(this);
        if (result != kIOReturnSuccess) return result;
    }
    return kIOReturnSuccess;
}

void MuxDevice::closeTransport() {
    ivars->online = false;
    if (ivars->timer != nullptr) {
        IOTimerDispatchSource *timer = ivars->timer;
        ivars->timer = nullptr;
        if (timer->Cancel(^{ timer->release(); }) != kIOReturnSuccess) timer->release();
    }
    ivars->receive.abort();
    ivars->status.abort();
    ivars->transmit.abort();
    if (ivars->commandPipe != nullptr) ivars->commandPipe->Abort(kIOUSBAbortSynchronous, kIOReturnAborted, nullptr);
    for (auto &port : ivars->ports) {
        if (port != nullptr) port->Terminate(0);
        OSSafeReleaseNULL(port);
    }
    ivars->receive.release();
    ivars->status.release();
    ivars->transmit.release();
    OSSafeReleaseNULL(ivars->timerAction);
    OSSafeReleaseNULL(ivars->commandBuffer.memory);
    OSSafeReleaseNULL(ivars->commandPipe);
    if (ivars->interfaceOpen) ivars->interface->Close(this, 0);
    ivars->interfaceOpen = false;
    OSSafeReleaseNULL(ivars->interface);
    if (ivars->deviceOpen) ivars->device->Close(this, 0);
    ivars->deviceOpen = false;
    OSSafeReleaseNULL(ivars->device);
}

kern_return_t MuxDevice::command(const void *raw) {
    const auto &command = *static_cast<const wire::Command *>(raw);
    if (ivars->commandPipe == nullptr || ivars->suspended) return kIOReturnNotReady;
    memcpy(ivars->commandBuffer.bytes, command.bytes, command.size);
    uint32_t written = 0;
    const kern_return_t result = ivars->commandPipe->IO(ivars->commandBuffer.memory, command.size, &written, kCommandTimeoutMs);
    if (result == kIOReturnSuccess) return written == command.size ? kIOReturnSuccess : kIOReturnUnderrun;
    ivars->commandPipe->ClearStall(true);
    return result;
}

kern_return_t MuxDevice::startListening() {
    ivars->status.listen();
    ivars->receive.listen();
    return ivars->status.submit() && ivars->receive.submit() ? kIOReturnSuccess : kIOReturnIOError;
}

void MuxDevice::copyUsbCounters(uint64_t *refusals, uint64_t *failures, uint64_t *outOfOrder) {
    *refusals = uint64_t(ivars->receive.refusals) + ivars->status.refusals + ivars->transmit.refusals;
    *failures = uint64_t(ivars->receive.failures) + ivars->status.failures + ivars->transmit.failures;
    *outOfOrder = uint64_t(ivars->receive.outOfOrder) + ivars->status.outOfOrder + ivars->transmit.outOfOrder;
}

bool MuxDevice::sendLine(uint32_t port, const void *raw) {
    const auto commands = wire::programLine(ivars->chip, port, *static_cast<const wire::LineSettings *>(raw));
    for (unsigned i = 0; i < commands.count; ++i) {
        ivars->lineResult = command(&commands.items[i]);
        if (ivars->lineResult != kIOReturnSuccess) return false;
    }
    return true;
}

kern_return_t MuxDevice::initializeClock() {
    if (!wire::SharedClock::covers(ivars->chip, wire::SharedClock::kFirst)) return kIOReturnSuccess;
    return ivars->clock.initialize([&](unsigned port, const wire::LineSettings &line) { return sendLine(port, &line); }) ? kIOReturnSuccess
                                                                                                                       : ivars->lineResult;
}

kern_return_t MuxDevice::programLine(uint32_t port, const void *raw) {
    const auto &settings = *static_cast<const wire::LineSettings *>(raw);
    const auto send = [&](unsigned target, const wire::LineSettings &line) { return sendLine(target, &line); };
    const bool sent = wire::SharedClock::covers(ivars->chip, port) ? ivars->clock.apply(port, settings, send) : send(port, settings);
    return sent ? kIOReturnSuccess : ivars->lineResult;
}

kern_return_t MuxDevice::setHardwareFlow(uint32_t port, bool enable) {
    const uint8_t bit = uint8_t(1u << port);
    const uint8_t ports = enable ? ivars->flowPorts | bit : ivars->flowPorts & ~bit;
    const auto commands = wire::programFlow(ivars->chip, port, enable, ports);
    for (unsigned i = 0; i < commands.count; ++i) {
        const kern_return_t result = command(&commands.items[i]);
        if (result != kIOReturnSuccess) return result;
    }
    ivars->flowPorts = ports;
    return kIOReturnSuccess;
}

bool MuxDevice::clockIsFast() { return ivars->clock.fast(); }

kern_return_t MuxDevice::park(uint32_t port) {
    if (!wire::SharedClock::covers(ivars->chip, port)) return kIOReturnSuccess;
    const auto send = [&](unsigned target, const wire::LineSettings &line) { return sendLine(target, &line); };
    return ivars->clock.park(port, send) ? kIOReturnSuccess : ivars->lineResult;
}

void IMPL(MuxDevice, ReceiveComplete) {
    if (!ivars->online) return;
    const uint8_t *packet = ivars->receive.complete(action, status != kIOReturnSuccess);
    unsigned touched = 0;
    if (status == kIOReturnSuccess)
        wire::decodeReceive(ivars->chip, packet, actualByteCount, [&](unsigned port, const uint8_t *data, uint32_t count) {
            ivars->ports[port]->receive(data, count);
            touched |= 1u << port;
        });
    ivars->receive.listen();
    if (!ivars->receive.submit()) wakeBy(uptime() + kRetryNanoseconds);
    for (; touched != 0; touched &= touched - 1) ivars->ports[__builtin_ctz(touched)]->publishReceived();
}

void IMPL(MuxDevice, StatusComplete) {
    if (!ivars->online) return;
    struct Router {
        MuxDevice_IVars *device;
        uint64_t now;
        void modemChanged(unsigned port, uint8_t report) { device->ports[port]->modemChanged(report); }
        void modemAnswered(unsigned port, uint8_t report) {
            device->unansweredPorts &= ~(1u << port);
            device->ports[port]->modemAnswered(report);
        }
        void transmitReported(unsigned port) { device->ports[port]->transmitReported(now); }
        void lineError(unsigned port, uint8_t flags) { device->ports[port]->lineError(flags); }
    } router{ivars, uptime()};
    const uint8_t *packet = ivars->status.complete(action, status != kIOReturnSuccess);
    if (status == kIOReturnSuccess) wire::decodeStatus(ivars->chip, packet, actualByteCount, router);
    ivars->status.listen();
    if (!ivars->status.submit()) wakeBy(uptime() + kRetryNanoseconds);
    pump();
}

void MuxDevice::pump() {
    if (!ivars->online || ivars->suspended) return;
    const unsigned portCount = ivars->chip.portCount;
    const uint64_t now = uptime();
    if (ivars->unansweredPorts != 0 && now < ivars->restoreDeadline) {
        wakeBy(ivars->restoreDeadline);
        return;
    }
    ivars->transmitStarved = false;
    for (unsigned step = 0; step < portCount; ++step) {
        const unsigned port = (ivars->nextPort + step) % portCount;
        if (ivars->ports[port] == nullptr || !ivars->ports[port]->readyToSend()) continue;
        if (ivars->transmit.available() == 0) {
            ivars->transmitStarved = true;
            break;
        }
        uint8_t *packet = ivars->transmit.nextBuffer();
        const uint32_t size = ivars->ports[port]->takePacket(packet + wire::kTransmitHeaderSize, now);
        wire::writeTransmitHeader(ivars->chip, packet, port, size);
        ivars->transmit.push(size + wire::kTransmitHeaderSize);
    }
    ivars->nextPort = (ivars->nextPort + 1) % portCount;
    if (!ivars->transmit.submit()) wakeBy(now + kRetryNanoseconds);
}

void IMPL(MuxDevice, TransmitComplete) {
    if (!ivars->online) return;
    ivars->transmit.complete(action, status != kIOReturnSuccess);
    if (!ivars->transmit.submit()) wakeBy(uptime() + kRetryNanoseconds);
    if (ivars->transmitStarved) pump();
}

void MuxDevice::wakeBy(uint64_t deadline) {
    if (ivars->timer == nullptr || (ivars->wakeAt != 0 && ivars->wakeAt <= deadline)) return;
    ivars->wakeAt = deadline;
    ivars->timer->WakeAtTime(kIOTimerClockUptimeRaw, deadline, 0);
}

void IMPL(MuxDevice, TimerFired) {
    ivars->wakeAt = 0;
    if (!ivars->online || ivars->suspended) return;
    const uint64_t now = uptime();
    const bool received = ivars->receive.submit();
    const bool reported = ivars->status.submit();
    if (!received || !reported || !ivars->transmit.submit()) wakeBy(now + kRetryNanoseconds);
    for (unsigned port = 0; port < ivars->chip.portCount; ++port)
        if (ivars->ports[port] != nullptr) ivars->ports[port]->tick(now);
    pump();
}
