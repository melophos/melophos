#include <string.h>
#include <unity.h>

#include <memory>
#include <vector>

#include "../support/fakes.h"
#include "usbhost.h"

using namespace melophos;

void setUp() {}
void tearDown() {}

struct Rig {
    FakeClock clock;
    FakePower power;
    FakeUsbPort port;
    UsbHostFsm fsm{clock, power, port};
    void run(uint32_t ms) {
        for (uint32_t i = 0; i < ms; i++) {
            clock.advance(1);
            fsm.tick();
        }
    }
};

// ---- the board glue on ESP-IDF 4.4.7, as the state machine sees it
//
// from the host library at v4.4.7 (usb_host.c, usbh.c, hub.c and usb_host.h: "A device opened by the client is
// now gone"): NEW_DEV goes to every client once the library has enumerated a device on a powered port, about 150 ms
// here. DEV_GONE goes only to a client that still has the device open. The glue closes every device it does not
// keep before it reports how the open ended, so a refused device leaves the bus without a word

// VBUS with the time of each change, so every off time can be checked against the back-off
struct TimedPower : UsbPower {
    FakeClock &clock;
    bool on = false;
    bool everOn = false;
    uint32_t offAt = 0;
    std::vector<uint32_t> offTimes;  // how long VBUS was off before each time it came back on
    explicit TimedPower(FakeClock &c) : clock(c) {}
    void setVbus(bool v) override {
        if (v && !on) {
            if (everOn) {
                offTimes.push_back(clock.now - offAt);
            }
            everOn = true;
        } else if (!v && on) {
            offAt = clock.now;
        }
        on = v;
    }
};

struct IdfHost : UsbHostPort {
    static const uint32_t kEnumerateMs = 150;
    FakeClock &clock;
    TimedPower &power;
    UsbHostFsm *fsm = nullptr;
    // the device in the socket
    bool plugged = false;
    UsbOpen opens = UsbOpen::Midi;  // how opening it ends
    uint32_t dropAfterMs = 0;       // a flaky device falls off the bus this long after it is listed. 0 never
    uint32_t backAfterMs = 100;     // and is back on the bus this long later, while VBUS is on
    // what the library and the glue hold
    bool listed = false;  // enumerated by the library: NEW_DEV went out
    bool open = false;    // the glue has it open
    bool wantOpen = false;
    bool wantRelease = false;
    bool wasOnBus = false;
    uint32_t onBusAt = 0;
    uint32_t listedAt = 0;
    uint32_t awayUntil = 0;
    int newDevs = 0;
    int gones = 0;
    int opensAsked = 0;

    IdfHost(FakeClock &c, TimedPower &p) : clock(c), power(p) {}
    void beginEnumeration() override { wantOpen = true; }
    void release() override { wantRelease = true; }

    // one loop pass in the order the glue sees it: a device leaves the bus, the client task releases and opens, the
    // library lists a device, then the state machine's own timers
    void pass() {
        uint32_t now = clock.now;
        if (listed && dropAfterMs != 0 && now - listedAt >= dropAfterMs) {
            awayUntil = now + backAfterMs;
        }
        bool onBus = plugged && power.on && (int32_t)(now - awayUntil) >= 0;
        if (listed && !onBus) {
            listed = false;
            if (open) {
                open = false;
                gones++;
                fsm->onDeviceDetached();  // DEV_GONE, posted by the glue as a detach
            }
        }
        if (wantRelease) {
            wantRelease = false;
            open = false;
        }
        if (wantOpen) {
            wantOpen = false;
            opensAsked++;
            UsbOpen result = listed ? opens : UsbOpen::Failed;  // a device that has gone cannot be opened
            open = result == UsbOpen::Midi;                     // anything else is closed before it is reported
            fsm->onOpened(result);
        }
        if (!onBus) {
            wasOnBus = false;
        } else if (!wasOnBus) {
            wasOnBus = true;
            onBusAt = now;
        }
        if (onBus && !listed && now - onBusAt >= kEnumerateMs) {
            listed = true;
            listedAt = now;
            newDevs++;
            fsm->onDeviceAttached();  // NEW_DEV
        }
        fsm->tick();
    }
};

struct Board {
    FakeClock clock;
    TimedPower power{clock};
    IdfHost host{clock, power};
    UsbHostFsm fsm{clock, power, host};
    Board() {
        host.fsm = &fsm;
        fsm.begin();
    }
    void run(uint32_t ms) {
        for (uint32_t i = 0; i < ms; i++) {
            clock.advance(1);
            host.pass();
        }
    }
};

void test_power_on_then_a_keyboard_enumerates() {
    Rig r;
    r.fsm.begin();
    TEST_ASSERT_TRUE(r.power.on);  // the hub powers the keyboard
    TEST_ASSERT_TRUE(r.fsm.state() == UsbState::Waiting);
    r.fsm.onDeviceAttached();
    TEST_ASSERT_TRUE(r.fsm.state() == UsbState::Enumerating);
    TEST_ASSERT_EQUAL(1, r.port.enumerations);
    r.fsm.onEnumerated(true, true);
    TEST_ASSERT_TRUE(r.fsm.streaming());
    r.run(60000);  // nothing times out while it streams
    TEST_ASSERT_TRUE(r.fsm.streaming());
}

// a keyboard that has been played for a while and is then unplugged: each unplug is a 500 ms power cycle
void test_unplug_and_replug_recovers_without_a_reset() {
    Rig r;
    r.fsm.begin();
    for (int round = 0; round < 20; round++) {
        r.fsm.onDeviceAttached();
        r.fsm.onEnumerated(true, true);
        TEST_ASSERT_TRUE(r.fsm.streaming());
        r.run(UsbHostFsm::kSettleMs);
        r.fsm.onDeviceDetached();
        TEST_ASSERT_TRUE(r.fsm.state() == UsbState::PowerCycle);
        TEST_ASSERT_FALSE(r.power.on);
        TEST_ASSERT_EQUAL(UsbHostFsm::kPowerCycleMs, r.fsm.offMs());
        r.run(UsbHostFsm::kPowerCycleMs);
        TEST_ASSERT_TRUE(r.fsm.state() == UsbState::Waiting);
        TEST_ASSERT_TRUE(r.power.on);
    }
    TEST_ASSERT_EQUAL(20, (int)r.fsm.cycles());
    TEST_ASSERT_EQUAL(20, r.port.releases);
}

void test_a_device_that_never_answers_times_out_and_gets_a_power_cycle() {
    Rig r;
    r.fsm.begin();
    r.fsm.onDeviceAttached();
    r.run(UsbHostFsm::kEnumerateTimeoutMs - 1);
    TEST_ASSERT_TRUE(r.fsm.state() == UsbState::Enumerating);
    r.run(1);
    TEST_ASSERT_TRUE(r.fsm.state() == UsbState::PowerCycle);
    TEST_ASSERT_FALSE(r.power.on);
    // the off time doubles after a failure: 1000 ms this time
    r.run(999);
    TEST_ASSERT_TRUE(r.fsm.state() == UsbState::PowerCycle);
    r.run(1);
    TEST_ASSERT_TRUE(r.fsm.state() == UsbState::Waiting);
}

void test_repeated_failures_stop_at_five_and_rest_with_vbus_on() {
    Rig r;
    r.fsm.begin();
    int guard = 0;
    while (r.fsm.state() != UsbState::Rejected && guard++ < 100) {
        r.fsm.onDeviceAttached();
        r.fsm.onEnumerated(false, false);
        r.run(9000);
    }
    TEST_ASSERT_TRUE(r.fsm.state() == UsbState::Rejected);
    TEST_ASSERT_TRUE(guard <= 6);
    TEST_ASSERT_TRUE(r.power.on);  // it rests with VBUS on
    int cyclesBefore = r.fsm.cycles();
    r.run(120000);  // it does not hammer the port
    TEST_ASSERT_EQUAL(cyclesBefore, (int)r.fsm.cycles());
    // ESP-IDF 4.4.7 sends no detach for it, since the glue closed it. The next attach is opened as a new device
    r.fsm.onDeviceAttached();
    TEST_ASSERT_TRUE(r.fsm.state() == UsbState::Enumerating);
    // one that fails again goes straight back to rest: the count carries over, so no power cycle
    r.fsm.onEnumerated(false, false);
    TEST_ASSERT_TRUE(r.fsm.state() == UsbState::Rejected);
    TEST_ASSERT_TRUE(r.power.on);
    TEST_ASSERT_EQUAL(cyclesBefore, (int)r.fsm.cycles());
}

void test_a_non_midi_device_is_refused_and_keeps_its_power() {
    Rig r;
    r.fsm.begin();
    r.fsm.onDeviceAttached();
    r.fsm.onEnumerated(true, false);  // a mouse
    TEST_ASSERT_TRUE(r.fsm.state() == UsbState::Rejected);
    TEST_ASSERT_FALSE(r.fsm.streaming());
    TEST_ASSERT_TRUE(r.power.on);
    r.run(60000);
    TEST_ASSERT_TRUE(r.fsm.state() == UsbState::Rejected);
    TEST_ASSERT_EQUAL(0, (int)r.fsm.cycles());
    // a detach while refused changes nothing: the next attach is opened anyway
    r.fsm.onDeviceDetached();
    TEST_ASSERT_TRUE(r.fsm.state() == UsbState::Rejected);
    TEST_ASSERT_TRUE(r.power.on);
    r.fsm.onDeviceAttached();
    r.fsm.onEnumerated(true, true);
    TEST_ASSERT_TRUE(r.fsm.streaming());
}

// the glue closes a mouse it refuses and ESP-IDF 4.4.7 then says nothing when it is unplugged. The keyboard that
// takes its place is heard only as a new device. It must still be opened and streamed without a reboot
void test_a_mouse_then_a_keyboard_reaches_ready() {
    Board b;
    b.host.plugged = true;
    b.host.opens = UsbOpen::NotMidi;
    b.run(1000);
    TEST_ASSERT_TRUE(b.fsm.state() == UsbState::Rejected);
    TEST_ASSERT_TRUE(b.power.on);
    b.host.plugged = false;  // unplugged: no event at all
    b.run(3000);
    TEST_ASSERT_EQUAL(0, b.host.gones);
    b.host.plugged = true;
    b.host.opens = UsbOpen::Midi;
    b.run(1000);
    TEST_ASSERT_TRUE(b.fsm.streaming());
    TEST_ASSERT_EQUAL(2, b.host.newDevs);
    TEST_ASSERT_EQUAL(0, (int)b.power.offTimes.size());  // and VBUS was never cycled
}

void test_five_failed_opens_then_a_keyboard_reaches_ready() {
    Board b;
    b.host.plugged = true;
    b.host.opens = UsbOpen::Failed;
    b.run(60000);
    TEST_ASSERT_TRUE(b.fsm.state() == UsbState::Rejected);
    TEST_ASSERT_EQUAL(5, b.host.opensAsked);
    // four power cycles with the off time doubling, then it rests with VBUS on
    TEST_ASSERT_EQUAL(4, (int)b.power.offTimes.size());
    TEST_ASSERT_EQUAL(1000, b.power.offTimes[0]);
    TEST_ASSERT_EQUAL(2000, b.power.offTimes[1]);
    TEST_ASSERT_EQUAL(4000, b.power.offTimes[2]);
    TEST_ASSERT_EQUAL(8000, b.power.offTimes[3]);
    TEST_ASSERT_TRUE(b.power.on);
    b.host.plugged = false;  // the glue closed it, so its unplug sends nothing
    b.run(3000);
    TEST_ASSERT_EQUAL(0, b.host.gones);
    TEST_ASSERT_TRUE(b.fsm.state() == UsbState::Rejected);
    b.host.plugged = true;
    b.host.opens = UsbOpen::Midi;
    b.run(1000);
    TEST_ASSERT_TRUE(b.fsm.streaming());
    TEST_ASSERT_EQUAL(4, (int)b.power.offTimes.size());
}

// a device that falls off the bus 50 ms after every attach (a flaky cable, a keyboard that browns out): each drop
// is a failure, so it gets the same four power cycles as a failed open and then rests with VBUS on. While it rests
// it is opened once each time the library lists it again, at its own pace. VBUS is never cycled for it again
void test_a_device_that_drops_off_soon_after_each_attach_rests_with_vbus_on() {
    Board b;
    b.host.plugged = true;
    b.host.dropAfterMs = 50;
    b.run(600000);
    TEST_ASSERT_EQUAL(4, (int)b.power.offTimes.size());
    TEST_ASSERT_EQUAL(1000, b.power.offTimes[0]);
    TEST_ASSERT_EQUAL(2000, b.power.offTimes[1]);
    TEST_ASSERT_EQUAL(4000, b.power.offTimes[2]);
    TEST_ASSERT_EQUAL(8000, b.power.offTimes[3]);
    TEST_ASSERT_EQUAL(4, (int)b.fsm.cycles());
    TEST_ASSERT_TRUE(b.power.on);
    TEST_ASSERT_TRUE(b.host.gones > 100);           // it really kept dropping off
    TEST_ASSERT_TRUE(b.host.opensAsked <= b.host.newDevs);  // one open per attach, no more
    // a good keyboard takes its place, streams for 10 s and the count starts again: its unplug is a 500 ms cycle
    b.host.dropAfterMs = 0;
    b.host.plugged = false;
    b.run(500);
    b.host.plugged = true;
    b.run(1000);
    TEST_ASSERT_TRUE(b.fsm.streaming());
    b.run(UsbHostFsm::kSettleMs);
    b.host.plugged = false;
    b.run(1);
    TEST_ASSERT_TRUE(b.fsm.state() == UsbState::PowerCycle);
    TEST_ASSERT_EQUAL(UsbHostFsm::kPowerCycleMs, b.fsm.offMs());
}

// a keyboard pulled out within 10 s of going in counts as a failure, so quick replugs meet the back-off. Each
// replug still streams and once one has played for 10 s the next unplug is an ordinary 500 ms cycle
void test_a_quick_unplug_counts_as_a_failure_but_every_replug_streams() {
    Rig r;
    r.fsm.begin();
    const uint32_t off[] = {1000, 2000, 4000, 8000};
    for (int i = 0; i < 4; i++) {
        r.fsm.onDeviceAttached();
        r.fsm.onEnumerated(true, true);
        TEST_ASSERT_TRUE(r.fsm.streaming());
        r.run(2000);
        r.fsm.onDeviceDetached();
        TEST_ASSERT_TRUE(r.fsm.state() == UsbState::PowerCycle);
        TEST_ASSERT_EQUAL(off[i], r.fsm.offMs());
        r.run(off[i]);
        TEST_ASSERT_TRUE(r.fsm.state() == UsbState::Waiting);
    }
    r.fsm.onDeviceAttached();
    r.fsm.onEnumerated(true, true);
    r.run(2000);
    r.fsm.onDeviceDetached();  // the fifth: it rests with VBUS on
    TEST_ASSERT_TRUE(r.fsm.state() == UsbState::Rejected);
    TEST_ASSERT_TRUE(r.power.on);
    r.fsm.onDeviceAttached();
    r.fsm.onEnumerated(true, true);
    TEST_ASSERT_TRUE(r.fsm.streaming());
    r.run(UsbHostFsm::kSettleMs);
    r.fsm.onDeviceDetached();
    TEST_ASSERT_TRUE(r.fsm.state() == UsbState::PowerCycle);
    TEST_ASSERT_EQUAL(UsbHostFsm::kPowerCycleMs, r.fsm.offMs());
    TEST_ASSERT_EQUAL(5, (int)r.fsm.cycles());
}

// 10 s of streaming clears the failure count however the stream then ends, here with an overcurrent. A failure
// after the cool-down starts the back-off again from 1 s instead of resting the port
void test_ten_seconds_of_streaming_clears_the_failure_count() {
    Rig r;
    r.fsm.begin();
    for (int i = 0; i < 4; i++) {
        r.fsm.onDeviceAttached();
        r.fsm.onOpened(UsbOpen::Failed);
        r.run(r.fsm.offMs());
    }
    TEST_ASSERT_EQUAL(4, (int)r.fsm.failures());
    r.fsm.onDeviceAttached();
    r.fsm.onOpened(UsbOpen::Midi);
    r.run(UsbHostFsm::kSettleMs - 1);
    TEST_ASSERT_EQUAL(4, (int)r.fsm.failures());  // not yet
    r.run(1);
    TEST_ASSERT_EQUAL(0, (int)r.fsm.failures());
    r.fsm.onOvercurrent();
    r.run(UsbHostFsm::kOvercurrentCoolMs);
    TEST_ASSERT_TRUE(r.fsm.state() == UsbState::Waiting);
    r.fsm.onDeviceAttached();
    r.fsm.onOpened(UsbOpen::Failed);
    TEST_ASSERT_TRUE(r.fsm.state() == UsbState::PowerCycle);
    TEST_ASSERT_EQUAL(1000, r.fsm.offMs());
}

// a STALL or a transfer error stops the notes with the keyboard still there. It is handled as an unplug: a
// settled stream gets a 500 ms cycle, an earlier loss is a failure. Outside Ready it means nothing
void test_a_lost_stream_is_handled_as_an_unplug() {
    Rig r;
    r.fsm.begin();
    r.fsm.onStreamLost();
    TEST_ASSERT_TRUE(r.fsm.state() == UsbState::Waiting);
    r.fsm.onDeviceAttached();
    r.fsm.onStreamLost();
    TEST_ASSERT_TRUE(r.fsm.state() == UsbState::Enumerating);
    r.fsm.onOpened(UsbOpen::Midi);
    r.run(UsbHostFsm::kSettleMs);
    r.fsm.onStreamLost();
    TEST_ASSERT_TRUE(r.fsm.state() == UsbState::PowerCycle);
    TEST_ASSERT_FALSE(r.power.on);
    TEST_ASSERT_EQUAL(UsbHostFsm::kPowerCycleMs, r.fsm.offMs());
    TEST_ASSERT_EQUAL(1, r.port.releases);
    r.run(UsbHostFsm::kPowerCycleMs);
    r.fsm.onDeviceAttached();
    r.fsm.onOpened(UsbOpen::Midi);
    r.run(2000);
    r.fsm.onStreamLost();  // lost before it settled: a failure, with the longer off time
    TEST_ASSERT_TRUE(r.fsm.state() == UsbState::PowerCycle);
    TEST_ASSERT_EQUAL(1000, r.fsm.offMs());
    TEST_ASSERT_EQUAL(1, (int)r.fsm.failures());
    // a stream that keeps failing meets the same limit as a device that keeps dropping off
    for (int i = 0; i < 4; i++) {
        r.run(r.fsm.offMs());
        r.fsm.onDeviceAttached();
        r.fsm.onOpened(UsbOpen::Midi);
        r.fsm.onStreamLost();
    }
    TEST_ASSERT_TRUE(r.fsm.state() == UsbState::Rejected);
    TEST_ASSERT_TRUE(r.power.on);
}

void test_overcurrent_cuts_power_at_once_and_latches_after_three() {
    Rig r;
    r.fsm.begin();
    r.fsm.onDeviceAttached();
    r.fsm.onEnumerated(true, true);
    r.fsm.onOvercurrent();
    TEST_ASSERT_FALSE(r.power.on);
    TEST_ASSERT_TRUE(r.fsm.state() == UsbState::Overcurrent);
    r.run(UsbHostFsm::kOvercurrentCoolMs - 1);
    TEST_ASSERT_FALSE(r.power.on);
    r.run(1);
    TEST_ASSERT_TRUE(r.power.on);
    r.fsm.onOvercurrent();
    r.run(UsbHostFsm::kOvercurrentCoolMs);
    r.fsm.onOvercurrent();  // the third in a row, no good enumeration between
    TEST_ASSERT_TRUE(r.fsm.state() == UsbState::Latched);
    r.run(600000);
    TEST_ASSERT_FALSE(r.power.on);  // stays off however long we wait
    r.fsm.clearFault();
    TEST_ASSERT_TRUE(r.power.on);
}

void test_a_good_enumeration_clears_the_overcurrent_count() {
    Rig r;
    r.fsm.begin();
    for (int i = 0; i < 10; i++) {
        r.fsm.onDeviceAttached();
        r.fsm.onEnumerated(true, true);
        r.fsm.onOvercurrent();
        r.run(UsbHostFsm::kOvercurrentCoolMs);
    }
    TEST_ASSERT_TRUE(r.fsm.state() == UsbState::Waiting);
}

// the DC inlet goes 2 s into a cool-down and comes back 1.5 s later: VBUS stays off until the cool-down's own
// deadline, so a fault that may still be there is not powered into early
void test_the_inlet_going_and_coming_back_keeps_the_cool_down_deadline() {
    Rig r;
    r.fsm.begin();
    r.fsm.onDeviceAttached();
    r.fsm.onEnumerated(true, true);
    r.fsm.onOvercurrent();
    r.run(2000);
    r.fsm.setPowerAllowed(false);
    TEST_ASSERT_FALSE(r.power.on);
    r.run(1500);
    r.fsm.setPowerAllowed(true);
    TEST_ASSERT_FALSE(r.power.on);
    TEST_ASSERT_TRUE(r.fsm.state() == UsbState::Overcurrent);
    r.run(UsbHostFsm::kOvercurrentCoolMs - 3500 - 1);
    TEST_ASSERT_FALSE(r.power.on);
    r.run(1);
    TEST_ASSERT_TRUE(r.power.on);
    TEST_ASSERT_TRUE(r.fsm.state() == UsbState::Waiting);
    // an inlet away for longer than the cool-down: VBUS stays off while it is away and comes on once it is back
    r.fsm.onOvercurrent();
    r.fsm.setPowerAllowed(false);
    r.run(UsbHostFsm::kOvercurrentCoolMs + 5000);
    TEST_ASSERT_FALSE(r.power.on);
    r.fsm.setPowerAllowed(true);
    r.run(1);
    TEST_ASSERT_TRUE(r.power.on);
}

// a latched port stays latched when the inlet goes and comes back. Only clearFault() or a restart ends it
void test_a_latch_survives_the_inlet_going_and_coming_back() {
    Rig r;
    r.fsm.begin();
    for (int i = 0; i < 3; i++) {
        r.fsm.onOvercurrent();
        r.run(UsbHostFsm::kOvercurrentCoolMs);
    }
    TEST_ASSERT_TRUE(r.fsm.state() == UsbState::Latched);
    r.fsm.setPowerAllowed(false);
    r.run(2000);
    r.fsm.setPowerAllowed(true);
    r.run(600000);
    TEST_ASSERT_TRUE(r.fsm.state() == UsbState::Latched);
    TEST_ASSERT_FALSE(r.power.on);
    r.fsm.clearFault();
    TEST_ASSERT_TRUE(r.power.on);
}

void test_stale_events_are_ignored() {
    Rig r;
    r.fsm.onDeviceAttached();  // before begin
    r.fsm.onEnumerated(true, true);
    r.fsm.onDeviceDetached();
    TEST_ASSERT_TRUE(r.fsm.state() == UsbState::Off);
    r.fsm.begin();
    r.fsm.onEnumerated(true, true);  // no attach first
    TEST_ASSERT_TRUE(r.fsm.state() == UsbState::Waiting);
    r.fsm.onOvercurrent();
    r.fsm.onOvercurrent();
    TEST_ASSERT_FALSE(r.power.on);
}

void test_millisecond_counter_wrap() {
    Rig r;
    r.clock.now = 0xFFFFFFFFu - 1000;
    r.fsm.begin();
    r.fsm.onDeviceAttached();
    r.run(UsbHostFsm::kEnumerateTimeoutMs);
    TEST_ASSERT_TRUE(r.fsm.state() == UsbState::PowerCycle);
}

// one overcurrent is one event. The glue reads the fault pin every loop pass and the pin stays low while the
// switch holds the fault, so a level read over and over must not count again and latch the port off
void test_one_overcurrent_is_counted_once_however_often_it_is_reported() {
    Rig r;
    r.fsm.begin();
    r.fsm.onDeviceAttached();
    r.fsm.onEnumerated(true, true);
    for (int i = 0; i < 100; i++) {
        r.fsm.onOvercurrent();
    }
    TEST_ASSERT_TRUE(r.fsm.state() == UsbState::Overcurrent);  // not Latched after one event
    TEST_ASSERT_EQUAL(1, r.port.releases);
    r.run(UsbHostFsm::kOvercurrentCoolMs);
    TEST_ASSERT_TRUE(r.power.on);
    r.fsm.onOvercurrent();
    r.fsm.onOvercurrent();
    TEST_ASSERT_TRUE(r.fsm.state() == UsbState::Overcurrent);
    r.run(UsbHostFsm::kOvercurrentCoolMs);
    r.fsm.onOvercurrent();  // the third separate event
    TEST_ASSERT_TRUE(r.fsm.state() == UsbState::Latched);
}

// the fault pin as the glue sees it, read every pass: a low line is one event when it goes low. It is one more
// each time VBUS is turned back on into a fault that is still there
void test_the_fault_line_counts_on_its_edge_and_again_when_power_returns_into_it() {
    Rig r;
    r.fsm.begin();
    r.fsm.onDeviceAttached();
    r.fsm.onEnumerated(true, true);
    for (int i = 0; i < 200; i++) {
        r.fsm.onFaultLine(false);
        r.clock.advance(1);
        r.fsm.tick();
    }
    TEST_ASSERT_TRUE(r.fsm.streaming());
    // the switch flags a fault and the line stays low for a second, read every millisecond
    for (int i = 0; i < 1000; i++) {
        r.fsm.onFaultLine(true);
        r.clock.advance(1);
        r.fsm.tick();
    }
    TEST_ASSERT_TRUE(r.fsm.state() == UsbState::Overcurrent);
    TEST_ASSERT_FALSE(r.power.on);
    // it clears while VBUS is off and stays clear: after the cool-down the port is back
    for (uint32_t i = 0; i < UsbHostFsm::kOvercurrentCoolMs; i++) {
        r.fsm.onFaultLine(false);
        r.clock.advance(1);
        r.fsm.tick();
    }
    TEST_ASSERT_TRUE(r.fsm.state() == UsbState::Waiting);
    TEST_ASSERT_TRUE(r.power.on);
    // a short that is still there when VBUS comes back is counted again, once per power-up, until it latches
    int powerUps = 0;
    bool wasOn = r.power.on;
    for (int i = 0; i < 100000 && r.fsm.state() != UsbState::Latched; i++) {
        r.fsm.onFaultLine(true);
        r.clock.advance(1);
        r.fsm.tick();
        if (r.power.on && !wasOn) {
            powerUps++;
        }
        wasOn = r.power.on;
    }
    TEST_ASSERT_TRUE(r.fsm.state() == UsbState::Latched);
    TEST_ASSERT_EQUAL(1, powerUps);  // events two and three: the first now, the second when power came back once
    TEST_ASSERT_FALSE(r.power.on);
    // the owner clears the latch with the short still there: VBUS comes on, the fault is seen and VBUS goes off
    r.fsm.clearFault();
    TEST_ASSERT_TRUE(r.power.on);
    r.fsm.onFaultLine(true);
    TEST_ASSERT_FALSE(r.power.on);
    TEST_ASSERT_TRUE(r.fsm.state() == UsbState::Overcurrent);
}

// a failed enumeration (the device did not answer or the host could not open it) takes the retry path with a
// power cycle. Only a device that answered and has no MIDI streaming interface is refused
void test_a_failed_open_retries_and_only_a_device_without_midi_is_rejected() {
    Rig r;
    r.fsm.begin();
    r.fsm.onDeviceAttached();
    r.fsm.onOpened(UsbOpen::Failed);
    TEST_ASSERT_TRUE(r.fsm.state() == UsbState::PowerCycle);
    TEST_ASSERT_FALSE(r.power.on);
    r.run(2 * UsbHostFsm::kPowerCycleMs);
    TEST_ASSERT_TRUE(r.fsm.state() == UsbState::Waiting);
    r.fsm.onDeviceAttached();
    r.fsm.onOpened(UsbOpen::Midi);
    TEST_ASSERT_TRUE(r.fsm.streaming());
    r.run(UsbHostFsm::kSettleMs);
    r.fsm.onDeviceDetached();
    r.run(UsbHostFsm::kPowerCycleMs);
    r.fsm.onDeviceAttached();
    r.fsm.onOpened(UsbOpen::NotMidi);
    TEST_ASSERT_TRUE(r.fsm.state() == UsbState::Rejected);
    TEST_ASSERT_TRUE(r.power.on);  // a mouse keeps its power: nothing is cycled for it
}

// ---- configuration descriptors, byte for byte as a device sends them

// a class-compliant keyboard: audio control on interface 0, MIDI streaming on interface 1 with a bulk OUT and
// a bulk IN endpoint (a typical class-compliant layout, the shape of the USB-MIDI 1.0 example in appendix B)
static const uint8_t kKeyboard[] = {
    9, 2, 101, 0, 2, 1, 0, 0x80, 50,           // configuration, wTotalLength 101
    9, 4, 0, 0, 0, 1, 1, 0, 0,                 // interface 0: audio control
    9, 0x24, 1, 0, 1, 9, 0, 1, 1,              // class-specific AC header
    9, 4, 1, 0, 2, 1, 3, 0, 0,                 // interface 1: MIDI streaming, two endpoints
    7, 0x24, 1, 0, 1, 65, 0,                   // class-specific MS header
    6, 0x24, 2, 1, 1, 0,                       // MIDI IN jack embedded
    6, 0x24, 2, 2, 2, 0,                       // MIDI IN jack external
    9, 0x24, 3, 1, 3, 1, 2, 1, 0,              // MIDI OUT jack embedded
    9, 0x24, 3, 2, 4, 1, 1, 1, 0,              // MIDI OUT jack external
    9, 5, 0x01, 2, 64, 0, 0, 0, 0,             // bulk OUT endpoint 1 (audio style, 9 bytes)
    5, 0x25, 1, 1, 1,                          // class-specific MS endpoint
    9, 5, 0x82, 2, 64, 0, 0, 0, 0,             // bulk IN endpoint 2
    5, 0x25, 1, 1, 3,                          // class-specific MS endpoint
};

static const uint8_t kMouse[] = {
    9, 2, 34, 0, 1, 1, 0, 0xA0, 50,
    9, 4, 0, 0, 1, 3, 1, 2, 0,                 // HID boot mouse
    9, 0x21, 0x11, 1, 0, 1, 0x22, 52, 0,
    7, 5, 0x81, 3, 4, 0, 10,                   // interrupt IN
};

// the walk on a heap block of exactly the bytes given (none for an empty read), so a read one byte past the end
// trips the address sanitiser in the native-sanitize run
static UsbOpen scanExact(const uint8_t *bytes, size_t n, UsbMidiEndpoint &ep) {
    std::unique_ptr<uint8_t[]> exact(n ? new uint8_t[n] : nullptr);
    if (n) {
        memcpy(exact.get(), bytes, n);
    }
    return scanMidiEndpoint(exact.get(), n, ep);
}

void test_the_descriptor_scan_finds_the_midi_in_endpoint() {
    TEST_ASSERT_EQUAL(101, (int)sizeof kKeyboard);
    UsbMidiEndpoint ep;
    TEST_ASSERT_TRUE(scanExact(kKeyboard, sizeof kKeyboard, ep) == UsbOpen::Midi);
    TEST_ASSERT_EQUAL(1, ep.interfaceNumber);
    TEST_ASSERT_EQUAL(0x82, ep.address);
    TEST_ASSERT_EQUAL(64, ep.maxPacket);
    TEST_ASSERT_TRUE(scanExact(kMouse, sizeof kMouse, ep) == UsbOpen::NotMidi);
}

void test_a_damaged_descriptor_is_a_failed_read_not_a_refusal() {
    UsbMidiEndpoint ep;
    uint8_t copy[sizeof kKeyboard];
    // a zero length field partway through: the walk cannot go on, which is a bad read worth a retry
    memcpy(copy, kKeyboard, sizeof copy);
    copy[18] = 0;
    TEST_ASSERT_TRUE(scanExact(copy, sizeof copy, ep) == UsbOpen::Failed);
    // a one byte length field is as bad: stepping over it would walk on out of step with the descriptors
    memcpy(copy, kKeyboard, sizeof copy);
    copy[18] = 1;
    TEST_ASSERT_TRUE(scanExact(copy, sizeof copy, ep) == UsbOpen::Failed);
    // a field that runs past the end, before the IN endpoint is reached
    memcpy(copy, kKeyboard, sizeof copy);
    copy[82] = 30;
    TEST_ASSERT_TRUE(scanExact(copy, sizeof copy, ep) == UsbOpen::Failed);
    // wTotalLength claims more than arrived
    TEST_ASSERT_TRUE(scanExact(kKeyboard, 60, ep) == UsbOpen::Failed);
    TEST_ASSERT_TRUE(scanMidiEndpoint(nullptr, 0, ep) == UsbOpen::Failed);
    TEST_ASSERT_TRUE(scanExact(kKeyboard, 4, ep) == UsbOpen::Failed);
    // a MIDI streaming interface with only an OUT endpoint is not a keyboard. Nor is one on an alternate setting
    memcpy(copy, kKeyboard, sizeof copy);
    copy[sizeof copy - 14 + 2] = 0x02;  // the IN endpoint becomes OUT 2
    TEST_ASSERT_TRUE(scanExact(copy, sizeof copy, ep) == UsbOpen::NotMidi);
    memcpy(copy, kKeyboard, sizeof copy);
    copy[27 + 3] = 1;  // interface 1 is alternate setting 1
    TEST_ASSERT_TRUE(scanExact(copy, sizeof copy, ep) == UsbOpen::NotMidi);
    // an interrupt IN endpoint is not the note stream, even with a class-specific endpoint descriptor after it
    memcpy(copy, kKeyboard, sizeof copy);
    copy[sizeof copy - 14 + 3] = 3;  // the IN endpoint's bmAttributes: interrupt
    TEST_ASSERT_TRUE(scanExact(copy, sizeof copy, ep) == UsbOpen::NotMidi);
    // the configuration ends one byte into a descriptor header: the walk stops before reading a type byte that
    // never arrived. The block holds exactly those bytes, so a read past them trips the address sanitiser
    uint8_t stray[28];
    memcpy(stray, kKeyboard, 27);
    stray[2] = 28;
    stray[3] = 0;
    stray[27] = 9;
    TEST_ASSERT_TRUE(scanExact(stray, sizeof stray, ep) == UsbOpen::Failed);
    // the IN endpoint's MS_GENERAL says 5 bytes with only 4 left: it is not taken as one and the walk then finds
    // a descriptor that runs past the end
    memcpy(copy, kKeyboard, sizeof copy);
    copy[2] = (uint8_t)(sizeof copy - 1);
    TEST_ASSERT_TRUE(scanExact(copy, sizeof copy - 1, ep) == UsbOpen::Failed);
    // a 6 byte endpoint descriptor is too short to hold a packet size, so it is never the note stream
    uint8_t six[sizeof kKeyboard - 3];
    memcpy(six, kKeyboard, 87);
    const uint8_t shortIn[] = {6, 5, 0x82, 2, 64, 0, 5, 0x25, 1, 1, 3};
    memcpy(six + 87, shortIn, sizeof shortIn);
    six[2] = (uint8_t)sizeof six;
    TEST_ASSERT_TRUE(scanExact(six, sizeof six, ep) == UsbOpen::NotMidi);
}

// a full speed bulk endpoint's packet size is 8, 16, 32 or 64 (USB 2.0, 5.8.3). A size of 0 would divide by zero
// in the host library's transfer check, so only those four are taken. The top five bits are not part of the size
void test_a_bulk_in_with_a_bad_packet_size_is_not_taken() {
    UsbMidiEndpoint ep;
    uint8_t copy[sizeof kKeyboard];
    const uint16_t refused[] = {0, 1, 4, 63, 65, 128, 512, 0x7FF};
    for (uint16_t size : refused) {
        memcpy(copy, kKeyboard, sizeof copy);
        copy[91] = (uint8_t)(size & 0xFF);
        copy[92] = (uint8_t)(size >> 8);
        TEST_ASSERT_TRUE_MESSAGE(scanExact(copy, sizeof copy, ep) == UsbOpen::NotMidi, "packet size refused");
    }
    const uint16_t taken[] = {8, 16, 32, 64};
    for (uint16_t size : taken) {
        memcpy(copy, kKeyboard, sizeof copy);
        copy[91] = (uint8_t)size;
        copy[92] = 0;
        TEST_ASSERT_TRUE(scanExact(copy, sizeof copy, ep) == UsbOpen::Midi);
        TEST_ASSERT_EQUAL(size, ep.maxPacket);
    }
    memcpy(copy, kKeyboard, sizeof copy);
    copy[92] = 0x18;  // 64 with the top bits set
    TEST_ASSERT_TRUE(scanExact(copy, sizeof copy, ep) == UsbOpen::Midi);
    TEST_ASSERT_EQUAL(64, ep.maxPacket);
}

// USB-MIDI 1.0 allows Transfer bulk endpoints in the MIDI streaming interface (section 5). They have no
// class-specific endpoint descriptor (6.2.4), while a MIDI data endpoint is followed by CS_ENDPOINT MS_GENERAL
// (6.2.2). So a bulk IN counts only with that descriptor straight after it
void test_a_transfer_endpoint_is_not_taken_for_the_note_stream() {
    static const uint8_t kWithTransfer[] = {
        9, 2, 110, 0, 2, 1, 0, 0x80, 50,       // configuration, wTotalLength 110
        9, 4, 0, 0, 0, 1, 1, 0, 0,             // interface 0: audio control
        9, 0x24, 1, 0, 1, 9, 0, 1, 1,          // class-specific AC header
        9, 4, 1, 0, 3, 1, 3, 0, 0,             // interface 1: MIDI streaming, three endpoints
        7, 0x24, 1, 0, 1, 65, 0,               // class-specific MS header
        6, 0x24, 2, 1, 1, 0,                   // MIDI IN jack embedded
        6, 0x24, 2, 2, 2, 0,                   // MIDI IN jack external
        9, 0x24, 3, 1, 3, 1, 2, 1, 0,          // MIDI OUT jack embedded
        9, 0x24, 3, 2, 4, 1, 1, 1, 0,          // MIDI OUT jack external
        9, 5, 0x84, 2, 64, 0, 0, 0, 0,         // Transfer bulk IN endpoint 4, listed first
        9, 5, 0x01, 2, 64, 0, 0, 0, 0,         // bulk OUT endpoint 1
        5, 0x25, 1, 1, 1,                      // class-specific MS endpoint
        9, 5, 0x82, 2, 32, 0, 0, 0, 0,         // bulk IN endpoint 2: the note stream
        5, 0x25, 1, 1, 3,                      // class-specific MS endpoint
    };
    TEST_ASSERT_EQUAL(110, (int)sizeof kWithTransfer);
    UsbMidiEndpoint ep;
    TEST_ASSERT_TRUE(scanExact(kWithTransfer, sizeof kWithTransfer, ep) == UsbOpen::Midi);
    TEST_ASSERT_EQUAL(0x82, ep.address);
    TEST_ASSERT_EQUAL(32, ep.maxPacket);
    // the keyboard with its IN endpoint's class-specific descriptor cut off: the configuration ends on the
    // endpoint, so there is no data IN endpoint
    uint8_t cut[sizeof kKeyboard - 5];
    memcpy(cut, kKeyboard, sizeof cut);
    cut[2] = (uint8_t)sizeof cut;
    TEST_ASSERT_TRUE(scanExact(cut, sizeof cut, ep) == UsbOpen::NotMidi);
    // a class-specific descriptor of another subtype after it does not count either
    uint8_t other[sizeof kKeyboard];
    memcpy(other, kKeyboard, sizeof other);
    other[sizeof other - 3] = 2;
    TEST_ASSERT_TRUE(scanExact(other, sizeof other, ep) == UsbOpen::NotMidi);
}

// an interface descriptor too short to say which interface it starts: what follows cannot be placed, so the
// read is damaged. Kept as it was, the MIDI interface would claim the next interface's endpoint
void test_a_short_interface_descriptor_is_a_failed_read() {
    static const uint8_t kShortInterface[] = {
        9, 2, 76, 0, 3, 1, 0, 0x80, 50,        // configuration, wTotalLength 76
        9, 4, 0, 0, 0, 1, 1, 0, 0,             // interface 0: audio control
        9, 0x24, 1, 0, 1, 9, 0, 1, 1,          // class-specific AC header
        9, 4, 1, 0, 1, 1, 3, 0, 0,             // interface 1: MIDI streaming, OUT only
        7, 0x24, 1, 0, 1, 65, 0,               // class-specific MS header
        9, 5, 0x01, 2, 64, 0, 0, 0, 0,         // bulk OUT endpoint 1
        5, 0x25, 1, 1, 1,                      // class-specific MS endpoint
        5, 4, 2, 0, 1,                         // interface 2, five bytes long
        9, 5, 0x83, 2, 64, 0, 0, 0, 0,         // interface 2's bulk IN
        5, 0x25, 1, 1, 3,                      // a class-specific MS endpoint after it
    };
    TEST_ASSERT_EQUAL(76, (int)sizeof kShortInterface);
    UsbMidiEndpoint ep;
    TEST_ASSERT_TRUE(scanExact(kShortInterface, sizeof kShortInterface, ep) == UsbOpen::Failed);
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_power_on_then_a_keyboard_enumerates);
    RUN_TEST(test_unplug_and_replug_recovers_without_a_reset);
    RUN_TEST(test_a_device_that_never_answers_times_out_and_gets_a_power_cycle);
    RUN_TEST(test_repeated_failures_stop_at_five_and_rest_with_vbus_on);
    RUN_TEST(test_a_non_midi_device_is_refused_and_keeps_its_power);
    RUN_TEST(test_a_mouse_then_a_keyboard_reaches_ready);
    RUN_TEST(test_five_failed_opens_then_a_keyboard_reaches_ready);
    RUN_TEST(test_a_device_that_drops_off_soon_after_each_attach_rests_with_vbus_on);
    RUN_TEST(test_a_quick_unplug_counts_as_a_failure_but_every_replug_streams);
    RUN_TEST(test_ten_seconds_of_streaming_clears_the_failure_count);
    RUN_TEST(test_a_lost_stream_is_handled_as_an_unplug);
    RUN_TEST(test_overcurrent_cuts_power_at_once_and_latches_after_three);
    RUN_TEST(test_a_good_enumeration_clears_the_overcurrent_count);
    RUN_TEST(test_the_inlet_going_and_coming_back_keeps_the_cool_down_deadline);
    RUN_TEST(test_a_latch_survives_the_inlet_going_and_coming_back);
    RUN_TEST(test_stale_events_are_ignored);
    RUN_TEST(test_millisecond_counter_wrap);
    RUN_TEST(test_one_overcurrent_is_counted_once_however_often_it_is_reported);
    RUN_TEST(test_the_fault_line_counts_on_its_edge_and_again_when_power_returns_into_it);
    RUN_TEST(test_a_failed_open_retries_and_only_a_device_without_midi_is_rejected);
    RUN_TEST(test_the_descriptor_scan_finds_the_midi_in_endpoint);
    RUN_TEST(test_a_damaged_descriptor_is_a_failed_read_not_a_refusal);
    RUN_TEST(test_a_transfer_endpoint_is_not_taken_for_the_note_stream);
    RUN_TEST(test_a_short_interface_descriptor_is_a_failed_read);
    RUN_TEST(test_a_bulk_in_with_a_bad_packet_size_is_not_taken);
    return UNITY_END();
}
