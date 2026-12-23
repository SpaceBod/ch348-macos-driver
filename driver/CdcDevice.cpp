#include "CdcDevice.h"
#include "CdcPort.h"
#include "cdc.hpp"
#include "cdc_endpoints.hpp"
#include "port_support.hpp"
#include "usb_pipe.hpp"

#include <DriverKit/DriverKit.h>
#include <USBDriverKit/USBDriverKit.h>
#include <stdio.h>

namespace {

constexpr uint32_t kRequestTimeoutMs = 1000;
constexpr unsigned kMaxInterfaces = 2 * cdc::kPortCount;
constexpr uint8_t kVendorDeviceOut = 0x40;
constexpr uint8_t kVendorDeviceIn = 0xc0;
constexpr uint8_t kTransferTypeMask = 0x03;
constexpr uint8_t kTransferBulk = 0x02;
constexpr uint8_t kTransferInterrupt = 0x03;

}

struct CdcDevice_IVars {
    IOUSBHostDevice *device;
    IOUSBHostInterface *interfaces[kMaxInterfaces];
    unsigned interfaceCount;
    driver::CdcEndpoints endpoints[cdc::kPortCount];
    CdcPort *ports[cdc::kPortCount];
    cdc::Model model;
    uint32_t location;
    bool deviceOpen;
    bool online;
    bool suspended;
};

bool CdcDevice::init() {
    if (!super::init()) return false;
    ivars = IONewZero(CdcDevice_IVars, 1);
    return ivars != nullptr;
}

void CdcDevice::free() {
    if (ivars != nullptr) closeDevice();
    IOSafeDeleteNULL(ivars, CdcDevice_IVars, 1);
    super::free();
}

bool CdcDevice::online() { return ivars->online; }
uint8_t CdcDevice::model() { return uint8_t(ivars->model); }
uint32_t CdcDevice::location() { return ivars->location; }
void *CdcDevice::usbDevice() { return ivars->device; }
void *CdcDevice::endpoints(uint32_t port) { return &ivars->endpoints[port]; }

kern_return_t IMPL(CdcDevice, Start) {
    kern_return_t result = Start(provider, SUPERDISPATCH);
    if (result != kIOReturnSuccess) return result;
    result = openDevice(provider);
    if (result == kIOReturnSuccess) result = openInterfaces();
    if (result == kIOReturnSuccess) result = identifyChip();
    if (result == kIOReturnSuccess) {
        ivars->online = true;
        result = createPorts();
    }
    if (result == kIOReturnSuccess) result = RegisterService();
    if (result != kIOReturnSuccess) closeDevice();
    return result;
}

kern_return_t IMPL(CdcDevice, Stop) {
    closeDevice();
    return Stop(provider, SUPERDISPATCH);
}

kern_return_t CdcDevice::restart() {
    if (!ivars->online) return kIOReturnNotReady;
    for (const auto port : ivars->ports)
        if (port->sending()) return kIOReturnBusy;
    return reenumerate();
}

kern_return_t IMPL(CdcDevice, SetPowerState) {
    if (powerFlags == kIOServicePowerCapabilityOff) suspend();
    if (powerFlags == kIOServicePowerCapabilityOn) resume();
    return SetPowerState(powerFlags, SUPERDISPATCH);
}

void CdcDevice::suspend() {
    if (!ivars->online || ivars->suspended) return;
    ivars->suspended = true;
    for (const auto port : ivars->ports) port->pauseTransfers();
}

void CdcDevice::resume() {
    if (!ivars->online || !ivars->suspended) return;
    ivars->suspended = false;
    kern_return_t result = identifyChip();
    for (const auto port : ivars->ports)
        if (result == kIOReturnSuccess) result = port->resumeTransfers();
    if (result != kIOReturnSuccess) reenumerate();
}

kern_return_t CdcDevice::reenumerate() {
    ivars->online = false;
    for (const auto port : ivars->ports) port->stopTransfers();
    return ivars->device->Reset();
}

kern_return_t CdcDevice::openDevice(IOService *provider) {
    ivars->device = OSDynamicCast(IOUSBHostDevice, provider);
    if (ivars->device == nullptr) return kIOReturnBadArgument;
    ivars->device->retain();
    kern_return_t result = ivars->device->Open(this, 0, 0);
    if (result != kIOReturnSuccess) return result;
    ivars->deviceOpen = true;
    driver::copyNumber(ivars->device, "locationID", &ivars->location);
    return ivars->device->SetConfiguration(1, false);
}

kern_return_t CdcDevice::openInterfaces() {
    uintptr_t iterator = 0;
    kern_return_t result = ivars->device->CreateInterfaceIterator(&iterator);
    if (result != kIOReturnSuccess) return result;
    while (result == kIOReturnSuccess && ivars->interfaceCount < kMaxInterfaces) {
        IOUSBHostInterface *interface = nullptr;
        result = ivars->device->CopyInterface(iterator, &interface);
        if (result != kIOReturnSuccess || interface == nullptr) break;
        result = interface->Open(this, 0, 0);
        if (result != kIOReturnSuccess) {
            OSSafeReleaseNULL(interface);
            break;
        }
        ivars->interfaces[ivars->interfaceCount++] = interface;
        result = openEndpoints(interface);
    }
    ivars->device->DestroyInterfaceIterator(iterator);
    for (const auto &endpoints : ivars->endpoints)
        if (result == kIOReturnSuccess && !endpoints.complete()) result = kIOReturnUnsupported;
    return result;
}

kern_return_t CdcDevice::openEndpoints(void *raw) {
    const auto interface = static_cast<IOUSBHostInterface *>(raw);
    const auto configuration = interface->CopyConfigurationDescriptor();
    if (configuration == nullptr) return kIOReturnNoMemory;
    const auto description = interface->GetInterfaceDescriptor(configuration);
    const unsigned port = description == nullptr ? cdc::kPortCount : description->bInterfaceNumber / 2;
    kern_return_t result = port < cdc::kPortCount ? kIOReturnSuccess : kIOReturnUnsupported;
    const IOUSBDescriptorHeader *previous = nullptr;
    while (result == kIOReturnSuccess) {
        const auto endpoint = IOUSBGetNextEndpointDescriptor(configuration, description, previous);
        if (endpoint == nullptr) break;
        previous = reinterpret_cast<const IOUSBDescriptorHeader *>(endpoint);
        auto &endpoints = ivars->endpoints[port];
        const bool isInput = (endpoint->bEndpointAddress & 0x80) != 0;
        const uint8_t type = endpoint->bmAttributes & kTransferTypeMask;
        const uint32_t size = endpoint->wMaxPacketSize & 0x7ff;
        IOUSBHostPipe **pipe = nullptr;
        if (type == kTransferInterrupt && isInput) {
            pipe = &endpoints.status;
            endpoints.statusSize = size;
        } else if (type == kTransferBulk && isInput) {
            pipe = &endpoints.receive;
            endpoints.receiveSize = size;
        } else if (type == kTransferBulk) {
            pipe = &endpoints.transmit;
        }
        if (pipe != nullptr && *pipe == nullptr) result = interface->CopyPipe(endpoint->bEndpointAddress, pipe);
    }
    IOUSBHostFreeDescriptor(configuration);
    return result;
}

kern_return_t CdcDevice::identifyChip() {
    driver::UsbBuffer buffer{};
    kern_return_t result = buffer.allocate(ivars->device, kIOMemoryDirectionIn, cdc::kIdentifySize);
    uint16_t length = 0;
    if (result == kIOReturnSuccess)
        result = ivars->device->DeviceRequest(this, kVendorDeviceIn, cdc::kRequestIdentify, 0, 0, cdc::kIdentifySize,
                                              buffer.memory, &length, kRequestTimeoutMs);
    if (result == kIOReturnSuccess && length < 2) result = kIOReturnUnderrun;
    if (result == kIOReturnSuccess) {
        uint8_t reply[cdc::kIdentifySize] = {};
        memcpy(reply, buffer.bytes, length < sizeof(reply) ? length : sizeof(reply));
        ivars->model = cdc::identify(reply);
    }
    OSSafeReleaseNULL(buffer.memory);
    return result;
}

kern_return_t CdcDevice::createPorts() {
    for (unsigned index = 0; index < cdc::kPortCount; ++index) {
        char key[8];
        snprintf(key, sizeof(key), "Port%u", index);
        IOService *service = nullptr;
        kern_return_t result = Create(this, key, &service);
        if (result != kIOReturnSuccess) return result;
        ivars->ports[index] = OSDynamicCast(CdcPort, service);
        if (ivars->ports[index] == nullptr) {
            OSSafeReleaseNULL(service);
            return kIOReturnUnsupported;
        }
        if (!ivars->ports[index]->started()) result = ivars->ports[index]->Start(this);
        if (result != kIOReturnSuccess) return result;
    }
    return kIOReturnSuccess;
}

void CdcDevice::closeDevice() {
    ivars->online = false;
    for (auto &port : ivars->ports) {
        if (port != nullptr) {
            port->releaseTransfers();
            port->Terminate(0);
        }
        OSSafeReleaseNULL(port);
    }
    for (auto &endpoints : ivars->endpoints) {
        OSSafeReleaseNULL(endpoints.receive);
        OSSafeReleaseNULL(endpoints.transmit);
        OSSafeReleaseNULL(endpoints.status);
    }
    for (unsigned i = 0; i < ivars->interfaceCount; ++i) {
        ivars->interfaces[i]->Close(this, 0);
        OSSafeReleaseNULL(ivars->interfaces[i]);
    }
    ivars->interfaceCount = 0;
    if (ivars->deviceOpen) ivars->device->Close(this, 0);
    ivars->deviceOpen = false;
    OSSafeReleaseNULL(ivars->device);
}

kern_return_t CdcDevice::request(const void *raw) {
    if (!ivars->online || ivars->suspended) return kIOReturnNotReady;
    const auto &request = *static_cast<const cdc::Request *>(raw);
    uint16_t length = 0;
    return ivars->device->DeviceRequest(this, kVendorDeviceOut, request.code, request.value, request.index, 0, nullptr, &length,
                                        kRequestTimeoutMs);
}
