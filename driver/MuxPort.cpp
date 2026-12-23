#include "MuxPort.h"
#include "MuxDevice.h"
#include "pacer.hpp"
#include "port_support.hpp"
#include "wire.hpp"

#include <DriverKit/DriverKit.h>
#include <SerialDriverKit/SerialDriverKit.h>

namespace {

constexpr uint64_t kLongestSetupNanoseconds = 200000000;
constexpr uint64_t kAskAgainNanoseconds = 5000000;
constexpr wire::LineSettings kDefaultSettings{115200, 8, 2, wire::Parity::None};

struct Counters {
    uint64_t received;
    uint64_t transmitted;
    uint64_t overrunBytes;
    uint64_t lineErrors;
    uint64_t lateReports;
    uint64_t packets;
    uint64_t packetNanoseconds;
    uint64_t earlyReports;
};

}

struct MuxPort_IVars {
    MuxDevice *device;
    uint32_t index;
    wire::LineSettings settings;
    wire::Pacer pacer;
    driver::PortQueues queue;
    Counters counters;
    uint64_t packetStart;
    uint64_t parkAt;
    uint64_t setupDeadline;
    uint64_t askAgainAt;
    uint32_t uartArguments;
    uint8_t modem;
    bool hardwareFlow;
    bool dtr;
    bool rts;
    bool breaking;
    bool overrun;
    bool started;
    bool active;

    const wire::Chip &chip() const { return *static_cast<const wire::Chip *>(device->chipDescription()); }
    kern_return_t send(const wire::Command &command) const {
        return device == nullptr || !device->online() ? kIOReturnNotReady : device->command(&command);
    }
    kern_return_t setBit(uint8_t registerIndex, uint8_t bit, bool on) const {
        return device == nullptr ? kIOReturnNotReady : send(wire::writeBit(chip(), index, registerIndex, bit, on));
    }
    kern_return_t setRegister(uint8_t registerIndex, uint8_t value) const {
        return device == nullptr ? kIOReturnNotReady : send(wire::writeRegister(chip(), index, registerIndex, value));
    }
};

bool MuxPort::init() {
    if (!super::init()) return false;
    ivars = IONewZero(MuxPort_IVars, 1);
    if (ivars == nullptr) return false;
    ivars->settings = kDefaultSettings;
    ivars->pacer.configure(ivars->settings, driver::uptime());
    return true;
}

void MuxPort::free() {
    if (ivars != nullptr) ivars->queue.unmap();
    IOSafeDeleteNULL(ivars, MuxPort_IVars, 1);
    super::free();
}

bool MuxPort::started() { return ivars->started; }
bool MuxPort::active() { return ivars->active; }

bool MuxPort::sending() {
    return ivars->active && (ivars->pacer.busy() || ivars->queue.waiting() != 0);
}

kern_return_t IMPL(MuxPort, Start) {
    kern_return_t result = Start(provider, SUPERDISPATCH);
    if (result != kIOReturnSuccess) return result;
    ivars->device = OSDynamicCast(MuxDevice, provider);
    if (ivars->device == nullptr) return kIOReturnBadArgument;

    result = driver::copyNumber(this, "PortIndex", &ivars->index);
    if (result != kIOReturnSuccess) return result;
    if (ivars->index >= ivars->chip().portCount) return kIOReturnBadArgument;
    result = driver::shareQueue(this, ivars->device);
    if (result != kIOReturnSuccess) return result;
    const char *chip = ivars->chip().family == wire::Family::Ch348 ? "CH348" : "CH9344";
    result = driver::nameTerminal(this, chip, ivars->device->location(), ivars->index);
    if (result != kIOReturnSuccess) return result;
    ivars->started = true;
    return RegisterService();
}

kern_return_t IMPL(MuxPort, Stop) {
    ivars->active = false;
    ivars->started = false;
    ivars->parkAt = 0;
    ivars->queue.unmap();
    ivars->device = nullptr;
    return Stop(provider, SUPERDISPATCH);
}

kern_return_t IMPL(MuxPort, ConnectQueues) {
    ivars->queue.unmap();
    kern_return_t result = ConnectQueues(ifmd, rxqmd, txqmd, in_rxqmd, in_txqmd, in_rxqoffset, in_txqoffset, in_rxqlogsz,
                                         in_txqlogsz, SUPERDISPATCH);
    if (result != kIOReturnSuccess) return result;
    return ivars->queue.map(*ifmd, *rxqmd, *txqmd);
}

kern_return_t IMPL(MuxPort, DisconnectQueues) {
    ivars->active = false;
    ivars->queue.unmap();
    return DisconnectQueues(SUPERDISPATCH);
}

uint64_t MuxPort::finishedAt(uint64_t now) { return ivars->pacer.sending(now) ? ivars->pacer.certainlyIdleAt(now) : now; }

kern_return_t MuxPort::restore() {
    ivars->parkAt = 0;
    if (!ivars->active) {
        ivars->pacer.reset();
        return ivars->setRegister(wire::reg::kInterruptEnable, 0);
    }
    ivars->active = false;
    kern_return_t result = configure();
    if (result == kIOReturnSuccess) result = HwProgramMCR_Impl(ivars->dtr, ivars->rts);
    if (result == kIOReturnSuccess && ivars->breaking) result = HwSendBreak_Impl(true);
    ivars->active = result == kIOReturnSuccess;
    return result;
}

kern_return_t IMPL(MuxPort, HwActivate) {
    if (ivars->device == nullptr || !ivars->queue.connected()) return kIOReturnNotReady;
    const kern_return_t result = configure();
    ivars->active = result == kIOReturnSuccess;
    if (ivars->active) ivars->device->pump();
    return result;
}

kern_return_t MuxPort::configure() {
    ivars->parkAt = 0;
    if (!ivars->pacer.sending(driver::uptime())) ivars->pacer.reset();
    kern_return_t result = HwProgramUART_Impl(ivars->settings.baud, ivars->settings.dataBits, ivars->settings.halfStopBits,
                                              uint8_t(ivars->settings.parity) + PD_RS232_PARITY_NONE);
    if (result == kIOReturnSuccess) result = HwResetFIFO_Impl(true, true);
    if (result == kIOReturnSuccess) result = ivars->setRegister(wire::reg::kInterruptEnable, wire::kAllInterrupts);
    if (result == kIOReturnSuccess) result = ivars->setBit(wire::reg::kModemControl, wire::modem::kInterruptGateBit, true);
    if (result == kIOReturnSuccess) result = ivars->device->setHardwareFlow(ivars->index, ivars->hardwareFlow);
    if (result == kIOReturnSuccess) result = waitForChip();
    return result;
}

kern_return_t MuxPort::waitForChip() {
    const uint64_t now = driver::uptime();
    ivars->setupDeadline = now + kLongestSetupNanoseconds;
    ivars->askAgainAt = now + kAskAgainNanoseconds;
    ivars->device->wakeBy(ivars->askAgainAt);
    return ivars->send(wire::queryModem(ivars->chip(), ivars->index));
}

kern_return_t IMPL(MuxPort, HwDeactivate) {
    ivars->active = false;
    const uint64_t now = driver::uptime();
    const bool sending = ivars->pacer.sending(now);
    ivars->hardwareFlow = false;
    ivars->breaking = false;
    publishCounters();
    ivars->settings = kDefaultSettings;
    if (ivars->device == nullptr || !ivars->device->online()) return kIOReturnSuccess;
    if (sending) {
        ivars->parkAt = ivars->pacer.certainlyIdleAt(now);
        ivars->device->wakeBy(ivars->parkAt);
    } else {
        park();
    }
    return kIOReturnSuccess;
}

void MuxPort::park() {
    ivars->parkAt = 0;
    ivars->pacer.reset();
    ivars->setRegister(wire::reg::kInterruptEnable, 0);
    ivars->device->park(ivars->index);
}

kern_return_t IMPL(MuxPort, HwResetFIFO) {
    const bool finishing = ivars->pacer.sending(driver::uptime()) && !ivars->hardwareFlow;
    const uint8_t value = wire::kFifoEnable | (tx && !finishing ? wire::kFifoClearTransmit : 0) | (rx ? wire::kFifoClearReceive : 0);
    const kern_return_t result = ivars->setRegister(wire::reg::kFifoControl, value);
    if (tx && ivars->queue.connected()) {
        if (!finishing) ivars->pacer.reset();
        if (ivars->active) {
            ivars->queue.discardTransmit();
            TxFreeSpaceAvailable();
        }
    }
    return result;
}

kern_return_t IMPL(MuxPort, HwSendBreak) {
    ivars->breaking = sendBreak;
    return ivars->setBit(wire::reg::kLineControl, wire::line::kBreakBit, sendBreak);
}

kern_return_t IMPL(MuxPort, HwProgramUART) {
    if (ivars->device == nullptr) return kIOReturnNotReady;
    ivars->uartArguments = uint32_t(nDataBits) << 16 | uint32_t(nHalfStopBits) << 8 | parity;
    const uint8_t wireParity = parity == PD_RS232_PARITY_DEFAULT ? 0 : uint8_t(parity - PD_RS232_PARITY_NONE);
    const wire::LineSettings settings{baudRate, nDataBits, nHalfStopBits, wire::Parity(wireParity), ivars->settings.idleTimeout};
    if (!wire::supports(ivars->chip(), settings)) return kIOReturnUnsupported;
    if (!ivars->device->online()) return kIOReturnNotReady;
    const bool wasFast = ivars->device->clockIsFast();
    const kern_return_t result = ivars->device->programLine(ivars->index, &settings);
    if (result != kIOReturnSuccess) return result;
    ivars->settings = settings;
    ivars->pacer.configure(settings, driver::uptime());
    return ivars->active && ivars->device->clockIsFast() != wasFast ? waitForChip() : kIOReturnSuccess;
}

kern_return_t IMPL(MuxPort, HwProgramBaudRate) {
    return HwProgramUART_Impl(baudRate, ivars->settings.dataBits, ivars->settings.halfStopBits,
                              uint8_t(ivars->settings.parity) + PD_RS232_PARITY_NONE);
}

kern_return_t IMPL(MuxPort, HwProgramMCR) {
    if (ivars->device == nullptr) return kIOReturnNotReady;
    ivars->dtr = dtr;
    ivars->rts = rts;
    if (!ivars->chip().hasModemOutputs(ivars->index)) return kIOReturnSuccess;
    const kern_return_t result = ivars->setBit(wire::reg::kModemControl, wire::modem::kDtrBit, dtr);
    return result == kIOReturnSuccess ? ivars->setBit(wire::reg::kModemControl, wire::modem::kRtsBit, rts) : result;
}

kern_return_t IMPL(MuxPort, HwGetModemStatus) {
    *cts = (ivars->modem & wire::modem::kCts) != 0;
    *dsr = (ivars->modem & wire::modem::kDsr) != 0;
    *ri = (ivars->modem & wire::modem::kRing) != 0;
    *dcd = (ivars->modem & wire::modem::kCarrier) != 0;
    return kIOReturnSuccess;
}

kern_return_t IMPL(MuxPort, HwProgramLatencyTimer) {
    if (ivars->device == nullptr) return kIOReturnNotReady;
    if (latency == driver::kRestartRequest) return ivars->device->restart();
    if (latency == driver::kSleepRequest || latency == driver::kWakeRequest) {
        latency == driver::kSleepRequest ? ivars->device->suspend() : ivars->device->resume();
        return kIOReturnSuccess;
    }
    ivars->settings.idleTimeout = latency == 0 ? 0 : wire::idleTimeoutFor(latency);
    return ivars->active ? ivars->device->programLine(ivars->index, &ivars->settings) : kIOReturnSuccess;
}

kern_return_t IMPL(MuxPort, HwProgramFlowControl) {
    if (ivars->device == nullptr) return kIOReturnNotReady;
    const bool enable = (arg & (PD_RS232_S_RTS | PD_RS232_S_CTS)) != 0;
    if (enable && !ivars->chip().hasModemOutputs(ivars->index)) return kIOReturnUnsupported;
    if (enable == ivars->hardwareFlow) return kIOReturnSuccess;
    const kern_return_t result = ivars->device->setHardwareFlow(ivars->index, enable);
    if (result != kIOReturnSuccess) return result;
    ivars->hardwareFlow = enable;
    if (!enable) ivars->device->wakeBy(driver::uptime() + wire::Pacer::kReportGrace);
    return kIOReturnSuccess;
}

void IMPL(MuxPort, RxFreeSpaceAvailable) {}

void MuxPort::receive(const uint8_t *data, uint32_t count) {
    if (!ivars->active) return;
    const uint32_t accepted = ivars->queue.receive(data, count);
    ivars->counters.received += accepted;
    ivars->counters.overrunBytes += count - accepted;
    ivars->overrun |= accepted != count;
}

void MuxPort::publishReceived() {
    if (!ivars->active) return;
    ivars->queue.publishReceived();
    RxDataAvailable();
    if (ivars->overrun) RxError(true, false, false, false);
    ivars->overrun = false;
}

void MuxPort::modemAnswered(uint8_t report) {
    ivars->setupDeadline = 0;
    modemChanged(report);
}

void MuxPort::modemChanged(uint8_t report) {
    const uint8_t updated = wire::mergeModem(ivars->modem, report);
    if (updated == ivars->modem) return;
    ivars->modem = updated;
    SetModemStatus((updated & wire::modem::kCts) != 0, (updated & wire::modem::kDsr) != 0, (updated & wire::modem::kRing) != 0,
                   (updated & wire::modem::kCarrier) != 0);
}

void MuxPort::lineError(uint8_t flags) {
    if (!ivars->active) return;
    ++ivars->counters.lineErrors;
    RxError((flags & wire::line::kOverrun) != 0, (flags & wire::line::kBreak) != 0, (flags & wire::line::kFraming) != 0,
            (flags & wire::line::kParity) != 0);
}

void IMPL(MuxPort, TxDataAvailable) {
    if (ivars->active && !ivars->pacer.busy()) ivars->device->pump();
}

bool MuxPort::readyToSend() {
    return ivars->active && !ivars->pacer.busy() && ivars->queue.waiting() != 0 && driver::uptime() >= ivars->setupDeadline;
}

uint32_t MuxPort::takePacket(uint8_t *out, uint64_t now) {
    const uint32_t size = ivars->queue.take(out, ivars->pacer.packetSize());
    ivars->counters.transmitted += size;
    ++ivars->counters.packets;
    ivars->packetStart = now;
    ivars->pacer.submitted(size, now);
    ivars->device->wakeBy(ivars->pacer.overdueAt());
    return size;
}

void MuxPort::transmitReported(uint64_t now) {
    if (!ivars->pacer.busy()) return;
    if (!ivars->pacer.reported(now)) {
        ++ivars->counters.earlyReports;
        ivars->device->wakeBy(ivars->pacer.previousDoneAt());
        return;
    }
    ivars->counters.packetNanoseconds += now - ivars->packetStart;
    releaseTransmitted();
}

void MuxPort::releaseTransmitted() {
    if (!ivars->active) return;
    ivars->queue.releaseBlocks();
    TxFreeSpaceAvailable();
}

void MuxPort::tick(uint64_t now) {
    if (ivars->parkAt != 0) {
        if (now >= ivars->parkAt) park();
        else ivars->device->wakeBy(ivars->parkAt);
    }
    if (now < ivars->setupDeadline) {
        if (now >= ivars->askAgainAt) {
            ivars->askAgainAt = now + kAskAgainNanoseconds;
            ivars->send(wire::queryModem(ivars->chip(), ivars->index));
        }
        ivars->device->wakeBy(ivars->askAgainAt);
    }
    if (!ivars->pacer.busy() || ivars->hardwareFlow) return;
    if (ivars->pacer.loadedEarly()) {
        if (ivars->pacer.previousDone(now)) releaseTransmitted();
        else ivars->device->wakeBy(ivars->pacer.previousDoneAt());
        return;
    }
    if (now < ivars->pacer.overdueAt()) {
        ivars->device->wakeBy(ivars->pacer.overdueAt());
        return;
    }
    ++ivars->counters.lateReports;
    ivars->pacer.reset();
    releaseTransmitted();
}

void MuxPort::publishCounters() {
    uint64_t refusals = 0, failures = 0, outOfOrder = 0;
    if (ivars->device != nullptr) ivars->device->copyUsbCounters(&refusals, &failures, &outOfOrder);
    const driver::NamedNumber entries[] = {
        {"ReceivedBytes", ivars->counters.received},       {"TransmittedBytes", ivars->counters.transmitted},
        {"OverrunBytes", ivars->counters.overrunBytes},    {"LineErrors", ivars->counters.lineErrors},
        {"LateReports", ivars->counters.lateReports},      {"DriverBuild", DRIVER_BUILD},
        {"UsbRefusals", refusals}, {"UsbFailures", failures}, {"UsbOutOfOrder", outOfOrder},
        {"Packets", ivars->counters.packets},              {"PacketNanoseconds", ivars->counters.packetNanoseconds},
        {"EarlyReports", ivars->counters.earlyReports},
        {"UartArguments", ivars->uartArguments},           {"BaudRate", ivars->settings.baud},
        {"TransmitRing", ivars->queue.transmitSize()},        {"ReceiveRing", ivars->queue.receiveSize()},
    };
    driver::publishNumbers(this, entries);
}
