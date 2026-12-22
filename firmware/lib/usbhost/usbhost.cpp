#include "usbhost.h"

namespace melophos {

namespace {

// descriptor types and the offsets used, from the USB 2.0 specification (9.6) and USB-MIDI 1.0
const uint8_t kTypeConfiguration = 2;
const uint8_t kTypeInterface = 4;
const uint8_t kTypeEndpoint = 5;
const uint8_t kTypeCsEndpoint = 0x25;
const uint8_t kInterfaceBytes = 9;
const uint8_t kEndpointBytes = 7;    // audio class endpoints add two bytes
const uint8_t kCsEndpointBytes = 4;  // MS_GENERAL: four bytes and one per embedded jack
const uint8_t kClassAudio = 1;
const uint8_t kSubclassMidiStreaming = 3;
const uint8_t kMsGeneral = 1;

// a MIDI data endpoint is followed at once by its class-specific MS_GENERAL descriptor (USB-MIDI 1.0, 6.2.2) and a
// Transfer endpoint has none (6.2.4). at is where the next descriptor starts. Nothing past total is read
bool msGeneralAt(const uint8_t *config, size_t at, size_t total) {
    return total - at >= kCsEndpointBytes && config[at] >= kCsEndpointBytes && config[at] <= total - at &&
           config[at + 1] == kTypeCsEndpoint && config[at + 2] == kMsGeneral;
}

// a full speed bulk endpoint's packet size is 8, 16, 32 or 64 (USB 2.0, 5.8.3). Anything else, 0 above all, would
// reach the host library's size check as a divisor and must never be submitted
bool fullSpeedBulk(uint16_t maxPacket) {
    return maxPacket == 8 || maxPacket == 16 || maxPacket == 32 || maxPacket == 64;
}

}  // namespace

UsbOpen scanMidiEndpoint(const uint8_t *config, size_t length, UsbMidiEndpoint &out) {
    if (config == nullptr || length < kInterfaceBytes || config[1] != kTypeConfiguration) {
        return UsbOpen::Failed;
    }
    size_t total = (size_t)config[2] | ((size_t)config[3] << 8);
    if (total > length || total < kInterfaceBytes) {
        return UsbOpen::Failed;  // the device promised more than arrived
    }
    size_t at = 0;
    bool inMidi = false;
    while (at < total) {
        if (at + 2 > total) {
            return UsbOpen::Failed;
        }
        uint8_t len = config[at];
        uint8_t type = config[at + 1];
        if (len < 2 || at + len > total) {
            return UsbOpen::Failed;  // a walk that cannot go on: the read went wrong
        }
        const uint8_t *d = config + at;
        if (type == kTypeInterface) {
            if (len < kInterfaceBytes) {
                return UsbOpen::Failed;  // too short to say which interface starts, so its endpoints cannot be placed
            }
            inMidi = d[5] == kClassAudio && d[6] == kSubclassMidiStreaming && d[3] == 0;
            if (inMidi) {
                out.interfaceNumber = d[2];
            }
        } else if (type == kTypeEndpoint && inMidi && len >= kEndpointBytes) {
            uint16_t maxPacket = (uint16_t)((d[4] | (d[5] << 8)) & 0x7FF);
            if ((d[2] & 0x80) && (d[3] & 0x03) == 0x02 && fullSpeedBulk(maxPacket) &&
                msGeneralAt(config, at + len, total)) {
                out.address = d[2];
                out.maxPacket = maxPacket;
                return UsbOpen::Midi;
            }
        }
        at += len;
    }
    return UsbOpen::NotMidi;
}

void UsbHostFsm::setPowerAllowed(bool allowed) {
    if (allowed == allowed_) {
        return;
    }
    allowed_ = allowed;
    if (!allowed) {
        port_.release();
        power_.setVbus(false);  // the port is off and stays off
        // a cool-down keeps its deadline and a latch stays latched, so the inlet coming back cannot power a fault
        // that may still be there any sooner than without it
        if (state_ != UsbState::Overcurrent && state_ != UsbState::Latched) {
            state_ = UsbState::Off;
        }
    } else if (state_ == UsbState::Off) {
        begin();
    }
}

void UsbHostFsm::begin() {
    if (!allowed_) {
        return;
    }
    power_.setVbus(true);
    state_ = UsbState::Waiting;
    since_ = clock_.nowMs();
}

void UsbHostFsm::cycle() {
    port_.release();
    power_.setVbus(false);
    state_ = UsbState::PowerCycle;
    since_ = clock_.nowMs();
    cycles_++;
}

// a failed open, a time-out or a device gone before it settled. Under the limit it is a power cycle with the off
// time doubled. At the limit the port rests with VBUS on, so a device that keeps failing is not cycled again
void UsbHostFsm::fail() {
    if (failures_ < kMaxEnumFailures) {
        failures_++;
    }
    if (failures_ >= kMaxEnumFailures) {
        port_.release();
        state_ = UsbState::Rejected;
        since_ = clock_.nowMs();
        return;
    }
    cycleMs_ = cycleMs_ * 2 > kPowerCycleMaxMs ? kPowerCycleMaxMs : cycleMs_ * 2;
    cycle();
}

void UsbHostFsm::settle() {
    failures_ = 0;
    cycleMs_ = kPowerCycleMs;
}

void UsbHostFsm::onDeviceAttached() {
    if (!allowed_) {
        return;
    }
    // the glue closes a device it refuses and ESP-IDF 4.4.7 sends no detach for a device the client has closed, so
    // an attach while Rejected means that one has gone and another is there. The failure count carries over
    if (state_ != UsbState::Waiting && state_ != UsbState::Rejected) {
        return;  // an attach in any other state is stale
    }
    state_ = UsbState::Enumerating;
    since_ = clock_.nowMs();
    port_.beginEnumeration();
}

void UsbHostFsm::onDeviceDetached() {
    if (state_ == UsbState::Ready && clock_.nowMs() - since_ >= kSettleMs) {
        settle();
        cycle();  // an unplug after it has streamed is not a fault: the next keyboard starts clean
    } else if (state_ == UsbState::Ready || state_ == UsbState::Enumerating) {
        fail();  // gone before it settled, so a device that keeps dropping off meets the back-off and the limit
    }
    // stale in any other state. Rejected too: the next attach is opened anyway
}

void UsbHostFsm::onStreamLost() {
    if (state_ != UsbState::Ready) {
        return;  // only a stream that was running can be lost
    }
    if (clock_.nowMs() - since_ >= kSettleMs) {
        settle();
        cycle();  // a settled stream that stops is handled as an unplug: a 500 ms cycle and a fresh start
    } else {
        fail();
    }
}

void UsbHostFsm::onEnumerated(bool ok, bool midi) {
    if (state_ != UsbState::Enumerating) {
        return;
    }
    if (!ok) {
        fail();
        return;
    }
    if (!midi) {
        port_.release();
        state_ = UsbState::Rejected;
        since_ = clock_.nowMs();
        return;
    }
    overcurrent_ = 0;
    state_ = UsbState::Ready;
    since_ = clock_.nowMs();
}

void UsbHostFsm::onOpened(UsbOpen result) {
    onEnumerated(result != UsbOpen::Failed, result == UsbOpen::Midi);
}

void UsbHostFsm::onFaultLine(bool asserted) {
    // the first pass that sees the line asserted cuts VBUS and moves to Overcurrent, where onOvercurrent
    // ignores repeats. So a held line is one event. The next one can only come once VBUS is back on
    if (asserted) {
        onOvercurrent();
    }
}

void UsbHostFsm::onOvercurrent() {
    // in Overcurrent VBUS is already off for this fault: a repeat report is the same event, not a new one
    if (state_ == UsbState::Off || state_ == UsbState::Latched || state_ == UsbState::Overcurrent) {
        return;
    }
    port_.release();
    power_.setVbus(false);  // first, before anything else can fail
    overcurrent_++;
    state_ = overcurrent_ >= kMaxOvercurrent ? UsbState::Latched : UsbState::Overcurrent;
    since_ = clock_.nowMs();
}

void UsbHostFsm::clearFault() {
    if (!allowed_) {
        return;
    }
    if (state_ == UsbState::Latched || state_ == UsbState::Rejected) {
        overcurrent_ = 0;
        settle();
        begin();
    }
}

void UsbHostFsm::tick() {
    if (!allowed_) {
        return;
    }
    uint32_t elapsed = clock_.nowMs() - since_;
    switch (state_) {
        case UsbState::Enumerating:
            if (elapsed >= kEnumerateTimeoutMs) {
                fail();
            }
            break;
        case UsbState::Ready:
            if (elapsed >= kSettleMs) {
                settle();  // it has streamed long enough to count as a good device
            }
            break;
        case UsbState::PowerCycle:
            if (elapsed >= cycleMs_) {
                power_.setVbus(true);
                state_ = UsbState::Waiting;
                since_ = clock_.nowMs();
            }
            break;
        case UsbState::Overcurrent:
            if (elapsed >= kOvercurrentCoolMs) {
                power_.setVbus(true);
                state_ = UsbState::Waiting;
                since_ = clock_.nowMs();
            }
            break;
        default:
            break;
    }
}

}  // namespace melophos
