#include "CdcPort.h"
#include "CdcDevice.h"
#include "cdc.hpp"
#include "cdc_endpoints.hpp"
#include "port_support.hpp"
#include "usb_pipe.hpp"

#include <DriverKit/DriverKit.h>
#include <SerialDriverKit/SerialDriverKit.h>

namespace {

constexpr uint32_t kReceiveSlots = 16;
constexpr uint32_t kReceiveSize = 512;
constexpr uint32_t kTransmitSlots = 4;
constexpr uint32_t kTransmitSize = 2048;
constexpr uint32_t kStatusSlots = 2;
constexpr uint32_t kStatusSize = 64;

struct Counters {
    uint64_t received;
    uint64_t transmitted;
    uint64_t overrunBytes;
    uint64_t lineErrors;
};

}

struct CdcPort_IVars {
    CdcDevice *device;
    uint32_t index;
    wire::LineSettings settings;
    driver::PortQueues queue;
    wire::CompletionLedger ledger;
    driver::QueuedPipe<kReceiveSlots, kReceiveSize> receive;
    driver::QueuedPipe<kTransmitSlots, kTransmitSize> transmit;
    driver::QueuedPipe<kStatusSlots, kStatusSize> status;
    uint32_t receiveSize;
    uint32_t statusSize;
    IOTimerDispatchSource *timer;
    OSAction *timerAction;
    Counters counters;
    uint8_t modem;
    bool dtr;
    bool rts;
    bool hardwareFlow;
    bool breaking;
    bool started;
    bool active;

    cdc::Model model() const { return cdc::Model(device->model()); }
    bool online() const { return device != nullptr && device->online(); }
    kern_return_t request(const cdc::Request &request) const { return online() ? device->request(&request) : kIOReturnNotReady; }
};

bool CdcPort::init() {
    if (!super::init()) return false;
    ivars = IONewZero(CdcPort_IVars, 1);
    if (ivars == nullptr) return false;
    ivars->settings = {115200, 8, 2, wire::Parity::None};
    return true;
}

void CdcPort::free() {
    if (ivars != nullptr) {
        releaseTransfers();
        ivars->queue.unmap();
    }
    IOSafeDeleteNULL(ivars, CdcPort_IVars, 1);
    super::free();
}

bool CdcPort::started() { return ivars->started; }
bool CdcPort::sending() { return ivars->active && (ivars->transmit.inFlight != 0 || ivars->queue.waiting() != 0); }

kern_return_t IMPL(CdcPort, Start) {
    kern_return_t result = Start(provider, SUPERDISPATCH);
    if (result != kIOReturnSuccess) return result;
    ivars->device = OSDynamicCast(CdcDevice, provider);
    if (ivars->device == nullptr) return kIOReturnBadArgument;
    result = driver::copyNumber(this, "PortIndex", &ivars->index);
    if (result != kIOReturnSuccess) return result;
    if (ivars->index >= cdc::kPortCount) return kIOReturnBadArgument;
    result = driver::shareQueue(this, ivars->device);
    if (result == kIOReturnSuccess) result = prepareTransfers();
    if (result == kIOReturnSuccess) result = driver::nameTerminal(this, "CH344", ivars->device->location(), ivars->index);
    if (result != kIOReturnSuccess) return result;
    ivars->started = true;
    return RegisterService();
}

kern_return_t IMPL(CdcPort, Stop) {
    ivars->active = false;
    ivars->started = false;
    releaseTransfers();
    ivars->queue.unmap();
    ivars->device = nullptr;
    return Stop(provider, SUPERDISPATCH);
}

kern_return_t CdcPort::prepareTransfers() {
    const auto &endpoints = *static_cast<const driver::CdcEndpoints *>(ivars->device->endpoints(ivars->index));
    const auto device = static_cast<IOUSBHostDevice *>(ivars->device->usbDevice());
    ivars->receiveSize = endpoints.receiveSize;
    ivars->statusSize = endpoints.statusSize;
    if (ivars->receiveSize == 0 || ivars->receiveSize > kReceiveSize || ivars->statusSize == 0 || ivars->statusSize > kStatusSize)
        return kIOReturnUnsupported;
    ivars->receive.pipe = endpoints.receive;
    ivars->transmit.pipe = endpoints.transmit;
    ivars->status.pipe = endpoints.status;
    ivars->receive.pipe->retain();
    ivars->transmit.pipe->retain();
    ivars->status.pipe->retain();
    kern_return_t result = ivars->receive.prepare(device, kIOMemoryDirectionIn, [this](size_t size, OSAction **action) { return CreateActionReceiveComplete(size, action); });
    if (result == kIOReturnSuccess) result = ivars->status.prepare(device, kIOMemoryDirectionIn, [this](size_t size, OSAction **action) { return CreateActionStatusComplete(size, action); });
    if (result == kIOReturnSuccess) result = ivars->transmit.prepare(device, kIOMemoryDirectionInOut, [this](size_t size, OSAction **action) { return CreateActionTransmitComplete(size, action); });
    IODispatchQueue *queue = nullptr;
    if (result == kIOReturnSuccess) result = CopyDispatchQueue(kIOServiceDefaultQueueName, &queue);
    if (result == kIOReturnSuccess) result = IOTimerDispatchSource::Create(queue, &ivars->timer);
    OSSafeReleaseNULL(queue);
    if (result == kIOReturnSuccess) result = CreateActionTimerFired(0, &ivars->timerAction);
    if (result == kIOReturnSuccess) result = ivars->timer->SetHandler(ivars->timerAction);
    if (result == kIOReturnSuccess) result = ivars->timer->SetEnable(true);
    if (result != kIOReturnSuccess) return result;
    ivars->receive.listen(ivars->receiveSize);
    ivars->status.listen(ivars->statusSize);
    return ivars->receive.submit() && ivars->status.submit() ? kIOReturnSuccess : kIOReturnIOError;
}

void CdcPort::stopTransfers() {
    ivars->active = false;
    ivars->transmit.abort();
    ivars->receive.abort();
    ivars->status.abort();
}

void CdcPort::pauseTransfers() {
    ivars->transmit.pause();
    ivars->receive.pause();
    ivars->status.pause();
}

kern_return_t CdcPort::resumeTransfers() {
    ivars->transmit.resume();
    ivars->receive.resume();
    ivars->status.resume();
    ivars->receive.listen(ivars->receiveSize);
    ivars->status.listen(ivars->statusSize);
    if (!ivars->receive.submit() || !ivars->status.submit()) return kIOReturnIOError;
    if (!ivars->active) return kIOReturnSuccess;
    kern_return_t result = ivars->request(cdc::programLine(ivars->model(), ivars->index, ivars->settings));
    if (result == kIOReturnSuccess) result = programOutputs();
    if (result == kIOReturnSuccess && ivars->breaking) result = HwSendBreak_Impl(true);
    if (result == kIOReturnSuccess) send();
    return result;
}

void CdcPort::releaseTransfers() {
    stopTransfers();
    if (ivars->timer != nullptr) {
        IOTimerDispatchSource *timer = ivars->timer;
        ivars->timer = nullptr;
        if (timer->Cancel(^{ timer->release(); }) != kIOReturnSuccess) timer->release();
    }
    OSSafeReleaseNULL(ivars->timerAction);
    ivars->receive.release();
    ivars->transmit.release();
    ivars->status.release();
}

kern_return_t IMPL(CdcPort, ConnectQueues) {
    ivars->queue.unmap();
    const kern_return_t result = ConnectQueues(ifmd, rxqmd, txqmd, in_rxqmd, in_txqmd, in_rxqoffset, in_txqoffset, in_rxqlogsz,
                                               in_txqlogsz, SUPERDISPATCH);
    return result == kIOReturnSuccess ? ivars->queue.map(*ifmd, *rxqmd, *txqmd) : result;
}

kern_return_t IMPL(CdcPort, DisconnectQueues) {
    ivars->active = false;
    ivars->queue.unmap();
    return DisconnectQueues(SUPERDISPATCH);
}

kern_return_t IMPL(CdcPort, HwActivate) {
    if (!ivars->online() || !ivars->queue.connected()) return kIOReturnNotReady;
    kern_return_t result = ivars->request(cdc::programLine(ivars->model(), ivars->index, ivars->settings));
    if (result == kIOReturnSuccess) result = programOutputs();
    if (result != kIOReturnSuccess) return result;
    ivars->ledger.restart(ivars->queue.taken(), ivars->transmit.inFlight);
    ivars->active = true;
    send();
    return kIOReturnSuccess;
}

kern_return_t IMPL(CdcPort, HwDeactivate) {
    if (ivars->active && ivars->transmit.inFlight != 0) discardTransmit();
    ivars->active = false;
    ivars->hardwareFlow = false;
    ivars->breaking = false;
    publishCounters();
    return kIOReturnSuccess;
}

kern_return_t IMPL(CdcPort, HwResetFIFO) {
    if (tx && ivars->active) {
        discardTransmit();
        TxFreeSpaceAvailable();
    }
    return kIOReturnSuccess;
}

kern_return_t IMPL(CdcPort, HwSendBreak) {
    ivars->breaking = sendBreak;
    return ivars->request(cdc::sendBreak(ivars->index, sendBreak));
}

kern_return_t IMPL(CdcPort, HwProgramUART) {
    if (!ivars->online()) return kIOReturnNotReady;
    const uint8_t wireParity = parity == PD_RS232_PARITY_DEFAULT ? 0 : uint8_t(parity - PD_RS232_PARITY_NONE);
    const wire::LineSettings settings{baudRate, nDataBits, nHalfStopBits, wire::Parity(wireParity)};
    if (!cdc::supports(ivars->model(), settings)) return kIOReturnUnsupported;
    const kern_return_t result = ivars->request(cdc::programLine(ivars->model(), ivars->index, settings));
    if (result == kIOReturnSuccess) ivars->settings = settings;
    return result;
}

kern_return_t IMPL(CdcPort, HwProgramBaudRate) {
    return HwProgramUART_Impl(baudRate, ivars->settings.dataBits, ivars->settings.halfStopBits,
                              uint8_t(ivars->settings.parity) + PD_RS232_PARITY_NONE);
}

kern_return_t CdcPort::programOutputs() {
    return ivars->request(cdc::programOutputs(ivars->index, ivars->dtr, ivars->rts, ivars->hardwareFlow));
}

kern_return_t IMPL(CdcPort, HwProgramMCR) {
    ivars->dtr = dtr;
    ivars->rts = rts;
    return programOutputs();
}

kern_return_t IMPL(CdcPort, HwGetModemStatus) {
    *cts = (ivars->modem & wire::modem::kCts) != 0;
    *dsr = (ivars->modem & wire::modem::kDsr) != 0;
    *ri = (ivars->modem & wire::modem::kRing) != 0;
    *dcd = (ivars->modem & wire::modem::kCarrier) != 0;
    return kIOReturnSuccess;
}

kern_return_t IMPL(CdcPort, HwProgramLatencyTimer) {
    if (latency != driver::kRestartRequest) return kIOReturnSuccess;
    return ivars->online() ? ivars->device->restart() : kIOReturnNotReady;
}

kern_return_t IMPL(CdcPort, HwProgramFlowControl) {
    ivars->hardwareFlow = (arg & (PD_RS232_S_RTS | PD_RS232_S_CTS)) != 0;
    return programOutputs();
}

void IMPL(CdcPort, RxFreeSpaceAvailable) {}

void IMPL(CdcPort, TxDataAvailable) { send(); }

void CdcPort::send() {
    if (!ivars->active) return;
    while (ivars->transmit.available() != 0 && ivars->queue.waiting() != 0) {
        const uint32_t size = ivars->queue.take(ivars->transmit.nextBuffer(), kTransmitSize);
        ivars->counters.transmitted += size;
        ivars->transmit.push(size);
    }
    if (!ivars->transmit.submit()) retryLater();
}

void CdcPort::discardTransmit() {
    ivars->transmit.discardQueued();
    ivars->queue.discardTransmit();
    ivars->ledger.restart(ivars->queue.taken(), ivars->transmit.inFlight);
    if (ivars->transmit.inFlight != 0) ivars->transmit.abort();
}

void CdcPort::retryLater() {
    if (ivars->timer != nullptr) ivars->timer->WakeAtTime(kIOTimerClockUptimeRaw, driver::uptime() + driver::kRetryNanoseconds, 0);
}

void IMPL(CdcPort, TimerFired) {
    if (!ivars->online()) return;
    const bool received = ivars->receive.submit();
    const bool reported = ivars->status.submit();
    const bool sent = ivars->transmit.submit();
    if (!received || !reported || !sent) retryLater();
}

void IMPL(CdcPort, TransmitComplete) {
    if (!ivars->online()) return;
    if (ivars->transmit.paused && status != kIOReturnSuccess) {
        ivars->transmit.complete(action, true);
        ivars->transmit.removeSent(action, actualByteCount);
        ivars->ledger.advance(actualByteCount);
        return;
    }
    uint32_t length = 0;
    ivars->transmit.complete(action, status != kIOReturnSuccess, &length);
    if (ivars->ledger.complete(length) && ivars->active) {
        ivars->queue.release(ivars->ledger.completed());
        TxFreeSpaceAvailable();
    }
    if (ivars->active) send();
    else if (!ivars->transmit.submit()) retryLater();
}

void IMPL(CdcPort, ReceiveComplete) {
    if (!ivars->online()) return;
    const uint8_t *data = ivars->receive.complete(action, status != kIOReturnSuccess);
    const uint32_t count = status == kIOReturnSuccess && ivars->active ? actualByteCount : 0;
    const uint32_t accepted = count == 0 ? 0 : ivars->queue.receive(data, count);
    ivars->counters.received += accepted;
    ivars->counters.overrunBytes += count - accepted;
    ivars->receive.listen(ivars->receiveSize);
    if (!ivars->receive.submit()) retryLater();
    if (count == 0) return;
    ivars->queue.publishReceived();
    RxDataAvailable();
    if (accepted != count) RxError(true, false, false, false);
}

void IMPL(CdcPort, StatusComplete) {
    if (!ivars->online()) return;
    const uint8_t *data = ivars->status.complete(action, status != kIOReturnSuccess);
    const cdc::Status report = status == kIOReturnSuccess ? cdc::decodeStatus(ivars->model(), data, actualByteCount) : cdc::Status{};
    ivars->status.listen(ivars->statusSize);
    if (!ivars->status.submit()) retryLater();
    if (report.hasModem && report.modem != ivars->modem) {
        ivars->modem = report.modem;
        SetModemStatus((report.modem & wire::modem::kCts) != 0, (report.modem & wire::modem::kDsr) != 0,
                       (report.modem & wire::modem::kRing) != 0, (report.modem & wire::modem::kCarrier) != 0);
    }
    if (!report.hasError() || !ivars->active) return;
    ++ivars->counters.lineErrors;
    RxError(report.overrun, report.breakReceived, report.framing, report.parity);
}

void CdcPort::publishCounters() {
    const driver::NamedNumber entries[] = {
        {"ReceivedBytes", ivars->counters.received},
        {"TransmittedBytes", ivars->counters.transmitted},
        {"OverrunBytes", ivars->counters.overrunBytes},
        {"LineErrors", ivars->counters.lineErrors},
        {"BaudRate", ivars->settings.baud},
        {"DriverBuild", DRIVER_BUILD},
        {"UsbRefusals", uint64_t(ivars->receive.refusals) + ivars->transmit.refusals + ivars->status.refusals},
        {"UsbFailures", uint64_t(ivars->receive.failures) + ivars->transmit.failures + ivars->status.failures},
    };
    driver::publishNumbers(this, entries);
}
