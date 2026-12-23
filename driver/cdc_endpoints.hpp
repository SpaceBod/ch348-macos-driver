#pragma once

#include <USBDriverKit/USBDriverKit.h>

namespace driver {

struct CdcEndpoints {
    IOUSBHostPipe *receive;
    IOUSBHostPipe *transmit;
    IOUSBHostPipe *status;
    uint32_t receiveSize;
    uint32_t statusSize;

    bool complete() const { return receive != nullptr && transmit != nullptr && status != nullptr; }
};

}
