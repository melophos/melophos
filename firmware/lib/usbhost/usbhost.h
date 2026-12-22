#pragma once

#include <stddef.h>
#include <stdint.h>

#include "hal.h"

namespace melophos {

// the two things the state machine asks of the USB host stack and the power
// switch. The real ones sit on the ESP32-S3 USB host driver and the VBUS
// load switch. Fakes stand in on the host.
class UsbPower {
   public:
    virtual ~UsbPower() {}
    virtual void setVbus(bool on) = 0;
};

class UsbHostPort {
   public:
    virtual ~UsbHostPort() {}
    virtual void beginEnumeration() = 0;
    // drop the device, free its transfers and endpoints
    virtual void release() = 0;
};

enum class UsbState : uint8_t {
    Off,          // VBUS off, nothing asked of the port
    Waiting,      // VBUS on, no device yet
    Enumerating,  // a device is there, reading its descriptors
    Ready,        // a MIDI keyboard is streaming
    PowerCycle,   // VBUS off on purpose so a wedged device resets
    Rejected,     // not a MIDI keyboard or five failures in a row: VBUS stays on and the next device is opened
    Overcurrent,  // VBUS cut after an overcurrent flag, cooling down
    Latched       // too many faults in a row: off until clearFault(), which nothing calls yet, so until a restart
};

// recovery without a reset: an unplug, a failure or a time-out ends in a VBUS cycle and a fresh wait for a
// device, until five failures in a row. Bounded everywhere.
//   enumeration time-out   3 s
//   VBUS off time          500 ms after an unplug. 1, 2, 4 then 8 s for each failure in a row
//   failure                a failed open, a time-out or a device that drops off before it has streamed for 10 s
//   failures in a row      5, then Rejected with VBUS on. The count and the off time start again only once a
//                          device has streamed for 10 s, so a device that keeps dropping off rests instead of
//                          cycling
//   refused device         ESP-IDF 4.4.7 sends nothing when a device the glue has closed is unplugged, so an
//                          attach while Rejected is the next device and is opened. The failure count carries over
//   overcurrent            VBUS off, 10 s cool-down, latched after 3 in a row. One event counts once. The DC
//                          inlet going and coming back ends neither the cool-down nor the latch
// how opening a newly attached device ended:
//   Midi     it has a class-compliant MIDI streaming interface with a bulk IN data endpoint of 8, 16, 32 or 64 bytes
//   NotMidi  its descriptors were read and there is no such interface (a mouse, a drive, a USB hub)
//   Failed   the host could not open it, read its descriptors, claim the interface or allocate or submit the
//            transfer. Damaged descriptors count here too. A bad read is worth a retry, so this one is not a
//            refusal
enum class UsbOpen : uint8_t { Midi, NotMidi, Failed };

struct UsbMidiEndpoint {
    uint8_t interfaceNumber = 0;
    uint8_t address = 0;
    uint16_t maxPacket = 0;
};

// walks a configuration descriptor, as the device sent it, for a MIDI streaming interface (audio class 1,
// subclass 3, alternate setting 0) and its first bulk IN data endpoint: one followed at once by its
// class-specific MS_GENERAL descriptor (USB-MIDI 1.0, 6.2.2). A Transfer endpoint has none (6.2.4) and is passed
UsbOpen scanMidiEndpoint(const uint8_t *config, size_t length, UsbMidiEndpoint &out);

class UsbHostFsm {
   public:
    static const uint32_t kEnumerateTimeoutMs = 3000;
    static const uint32_t kPowerCycleMs = 500;
    static const uint32_t kPowerCycleMaxMs = 8000;
    static const uint8_t kMaxEnumFailures = 5;
    static const uint32_t kOvercurrentCoolMs = 10000;
    static const uint8_t kMaxOvercurrent = 3;
    // a device that has streamed this long has settled: its unplug is not a failure and the count starts again
    static const uint32_t kSettleMs = 10000;

    UsbHostFsm(Clock &clock, UsbPower &power, UsbHostPort &port) : clock_(clock), power_(power), port_(port) {}

    void begin();
    void tick();
    void onDeviceAttached();
    void onDeviceDetached();
    // the note stream stopped while the device is still there (a STALL, a transfer error, a refused resubmit).
    // Handled as an unplug: a settled stream gets a 500 ms cycle, an earlier loss counts as a failure
    void onStreamLost();
    // the descriptors were read: midi is true for a class-compliant MIDI streaming interface
    void onEnumerated(bool ok, bool midi);
    void onOpened(UsbOpen result);
    // one overcurrent event. Further reports while VBUS is already off for it are the same event
    void onOvercurrent();
    // the switch's fault line, read every loop pass (true while it reports a fault). The first pass that sees it
    // turns VBUS off, which releases the line (TPS2553, SLVS841G 9.2.2), so a fault counts once. VBUS turned back
    // on into a fault that is still there asserts it again 3 to 11 ms later, which counts once more
    void onFaultLine(bool asserted);
    void clearFault();
    // false while the DC inlet is absent: the keyboard port stays off and nothing is tried. True starts it again.
    // An overcurrent cool-down still runs to its own deadline and a latch stays latched
    void setPowerAllowed(bool allowed);

    UsbState state() const { return state_; }
    bool powerAllowed() const { return allowed_; }
    bool streaming() const { return state_ == UsbState::Ready; }
    uint32_t cycles() const { return cycles_; }
    // the VBUS off time of the current power cycle
    uint32_t offMs() const { return cycleMs_; }
    uint8_t failures() const { return failures_; }
    uint8_t overcurrents() const { return overcurrent_; }

   private:
    Clock &clock_;
    UsbPower &power_;
    UsbHostPort &port_;
    UsbState state_ = UsbState::Off;
    uint32_t since_ = 0;
    uint32_t cycleMs_ = kPowerCycleMs;
    uint8_t failures_ = 0;
    uint8_t overcurrent_ = 0;
    bool allowed_ = true;
    uint32_t cycles_ = 0;

    void cycle();
    void fail();
    void settle();
};

}  // namespace melophos
