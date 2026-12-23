#pragma once

#include <DriverKit/DriverKit.h>
#include <USBDriverKit/USBDriverKit.h>

namespace driver {

constexpr uint64_t kRetryNanoseconds = 500000;

struct UsbBuffer {
    IOBufferMemoryDescriptor *memory;
    uint8_t *bytes;

    kern_return_t allocate(IOUSBHostDevice *device, IOOptionBits direction, uint32_t size) {
        kern_return_t result = device->CreateIOBuffer(direction, size, &memory);
        if (result != kIOReturnSuccess) return result;
        result = memory->SetLength(size);
        IOAddressSegment segment{};
        if (result == kIOReturnSuccess) result = memory->GetAddressRange(&segment);
        bytes = reinterpret_cast<uint8_t *>(segment.address);
        return result;
    }
};

template <uint32_t Slots, uint32_t Size>
struct QueuedPipe {
    static_assert((Slots & (Slots - 1)) == 0);
    IOUSBHostPipe *pipe;
    OSAction *actions[Slots];
    UsbBuffer buffers[Slots];
    uint32_t lengths[Slots];
    uint32_t next;
    uint32_t queued;
    uint32_t inFlight;
    uint32_t expected;
    uint32_t refusals;
    uint32_t failures;
    uint32_t outOfOrder;
    bool stalled;
    bool paused;

    static uint32_t slot(uint32_t index) { return index & (Slots - 1); }

    template <typename CreateAction>
    kern_return_t prepare(IOUSBHostDevice *device, IOOptionBits direction, CreateAction &&createAction) {
        kern_return_t result = kIOReturnSuccess;
        for (uint32_t index = 0; index < Slots && result == kIOReturnSuccess; ++index) {
            result = buffers[index].allocate(device, direction, Size);
            if (result == kIOReturnSuccess) result = createAction(sizeof(uint32_t), &actions[index]);
            if (result == kIOReturnSuccess) *static_cast<uint32_t *>(actions[index]->GetReference()) = index;
        }
        return result;
    }

    uint32_t available() const { return Slots - inFlight - queued; }
    uint8_t *nextBuffer() { return buffers[slot(next + queued)].bytes; }

    void push(uint32_t length) {
        lengths[slot(next + queued)] = length;
        ++queued;
    }

    const uint8_t *complete(OSAction *action, bool failed, uint32_t *length = nullptr) {
        const uint32_t index = *static_cast<const uint32_t *>(action->GetReference());
        if (length != nullptr) *length = lengths[index];
        outOfOrder += slot(expected) != index ? 1 : 0;
        expected = index + 1;
        --inFlight;
        if (failed && paused) {
            --next;
            ++queued;
            return buffers[index].bytes;
        }
        failures += failed ? 1 : 0;
        stalled |= failed;
        return buffers[index].bytes;
    }

    void removeSent(OSAction *action, uint32_t count) {
        const uint32_t index = *static_cast<const uint32_t *>(action->GetReference());
        lengths[index] -= count;
        memmove(buffers[index].bytes, buffers[index].bytes + count, lengths[index]);
    }

    bool submit() {
        if (paused) return true;
        if (stalled) {
            if (inFlight != 0) return true;
            if (pipe->ClearStall(true) != kIOReturnSuccess) return false;
            stalled = false;
        }
        while (queued != 0) {
            const uint32_t index = slot(next);
            if (pipe->AsyncIO(buffers[index].memory, lengths[index], actions[index], 0) != kIOReturnSuccess) {
                ++refusals;
                return false;
            }
            ++next;
            --queued;
            ++inFlight;
        }
        return true;
    }

    void listen(uint32_t length = Size) {
        while (available() != 0) push(length);
    }

    void discardQueued() { queued = 0; }

    void abort() {
        if (pipe != nullptr) pipe->Abort(kIOUSBAbortSynchronous, kIOReturnAborted, nullptr);
    }

    void pause() {
        paused = true;
        abort();
    }

    void resume() {
        paused = false;
        if (inFlight == 0) expected = next;
    }

    void release() {
        for (auto &action : actions) OSSafeReleaseNULL(action);
        for (auto &buffer : buffers) OSSafeReleaseNULL(buffer.memory);
        OSSafeReleaseNULL(pipe);
    }
};

}
