#include <string.h>
#include <unity.h>

#include <vector>

#include "../support/fakes.h"
#include "midi.h"
#include "practice.h"
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <chrono>
#include <map>
#include <random>
#include <string>

using namespace melophos;

void setUp() {}
void tearDown() {}

static void feedAll(MidiParser &p, CollectSink &s, std::vector<uint8_t> bytes, uint32_t t = 0) {
    for (uint8_t b : bytes) {
        p.feed(b, t, s);
    }
}

void test_note_on_and_off() {
    MidiParser p(NoteSource::MidiJack);
    CollectSink s;
    feedAll(p, s, {0x93, 60, 100, 0x83, 60, 40});
    TEST_ASSERT_EQUAL(2, (int)s.notes.size());
    TEST_ASSERT_EQUAL(60, s.notes[0].note);
    TEST_ASSERT_EQUAL(100, s.notes[0].velocity);
    TEST_ASSERT_EQUAL(3, s.notes[0].channel);
    TEST_ASSERT_TRUE(s.notes[0].source == NoteSource::MidiJack);
    TEST_ASSERT_EQUAL(0, s.notes[1].velocity);  // a note off is velocity 0 on the bus
}

void test_running_status_and_velocity_zero() {
    MidiParser p(NoteSource::MidiJack);
    CollectSink s;
    feedAll(p, s, {0x90, 60, 90, 62, 91, 64, 0});
    TEST_ASSERT_EQUAL(3, (int)s.notes.size());
    TEST_ASSERT_EQUAL(62, s.notes[1].note);
    TEST_ASSERT_EQUAL(0, s.notes[2].velocity);
}

void test_realtime_bytes_inside_a_message_change_nothing() {
    MidiParser p(NoteSource::MidiJack);
    CollectSink s;
    feedAll(p, s, {0x90, 0xF8, 60, 0xFE, 0xF8, 100, 0xF8});
    TEST_ASSERT_EQUAL(1, (int)s.notes.size());
    TEST_ASSERT_EQUAL(60, s.notes[0].note);
    TEST_ASSERT_EQUAL(100, s.notes[0].velocity);
    TEST_ASSERT_EQUAL(0, (int)p.stats().malformed);
}

void test_truncated_message_is_dropped_and_the_next_is_clean() {
    MidiParser p(NoteSource::MidiJack);
    CollectSink s;
    feedAll(p, s, {0x90, 60, 0x90, 62, 100});  // the first lost its velocity
    TEST_ASSERT_EQUAL(1, (int)s.notes.size());
    TEST_ASSERT_EQUAL(62, s.notes[0].note);
    TEST_ASSERT_EQUAL(1, (int)p.stats().malformed);
}

void test_stray_data_without_status_is_counted_not_played() {
    MidiParser p(NoteSource::MidiJack);
    CollectSink s;
    feedAll(p, s, {60, 100, 62});
    TEST_ASSERT_EQUAL(0, (int)s.notes.size());
    TEST_ASSERT_EQUAL(3, (int)p.stats().malformed);
}

void test_sysex_is_skipped_and_never_buffered() {
    MidiParser p(NoteSource::MidiJack);
    CollectSink s;
    std::vector<uint8_t> msg = {0xF0, 0x7D};
    for (int i = 0; i < 5000; i++) {
        msg.push_back(0x40);  // a long dump of data bytes that look like notes
    }
    msg.push_back(0xF7);
    msg.insert(msg.end(), {0x90, 60, 100});
    feedAll(p, s, msg);
    TEST_ASSERT_EQUAL(1, (int)s.notes.size());
    TEST_ASSERT_EQUAL(5001, (int)p.stats().sysexBytes);
}

void test_sysex_without_an_end_is_ended_by_the_next_status_or_a_stall() {
    MidiParser p(NoteSource::MidiJack);
    CollectSink s;
    feedAll(p, s, {0xF0, 1, 2, 3, 0x90, 60, 100});  // a status byte ends it
    TEST_ASSERT_EQUAL(1, (int)s.notes.size());
    TEST_ASSERT_EQUAL(1, (int)p.stats().malformed);
    MidiParser q(NoteSource::MidiJack);
    CollectSink t;
    q.feed(0xF0, 0, t);
    q.feed(5, 10, t);
    // nothing for a second: the stream recovered, so these bytes are not sysex
    q.feed(0x90, 2000, t);
    q.feed(61, 2000, t);
    q.feed(100, 2000, t);
    TEST_ASSERT_EQUAL(1, (int)t.notes.size());
}

void test_a_stalled_partial_message_does_not_swallow_the_next() {
    MidiParser p(NoteSource::MidiJack);
    CollectSink s;
    p.feed(0x90, 0, s);
    p.feed(60, 1, s);
    // the cable was pulled here: a status arrives much later
    p.feed(0x90, 5000, s);
    p.feed(62, 5001, s);
    p.feed(80, 5001, s);
    TEST_ASSERT_EQUAL(1, (int)s.notes.size());
    TEST_ASSERT_EQUAL(62, s.notes[0].note);
}

void test_system_common_cancels_running_status_and_other_channel_messages_are_ignored() {
    MidiParser p(NoteSource::MidiJack);
    CollectSink s;
    feedAll(p, s, {0x90, 60, 100, 0xF6, 62, 100});  // running status is gone after tune request
    TEST_ASSERT_EQUAL(1, (int)s.notes.size());
    feedAll(p, s, {0xC0, 5, 0xE0, 1, 2, 0xB0, 7, 100});  // program change, pitch bend, a controller
    TEST_ASSERT_EQUAL(1, (int)s.notes.size());
    feedAll(p, s, {0xB0, 123, 0});
    TEST_ASSERT_EQUAL(1, s.allOff);
}

void test_flood_is_bounded_by_the_bus() {
    MidiParser p(NoteSource::MidiJack);
    NoteBus bus;
    BusSink sink(bus);
    for (int i = 0; i < 100000; i++) {
        p.feed(0x90, 0, sink);
        p.feed(60, 0, sink);
        p.feed(100, 0, sink);
    }
    TEST_ASSERT_EQUAL(255, (int)bus.size());
    TEST_ASSERT_TRUE(bus.dropped() > 99000);
}

// ----- the owner's test keyboard, as it really sends -----

// test/data/visionkey-100-capture.txt: what the Gear4music VISIONKEY-100 sent over USB (83 messages, releases as note-on
// with velocity 0, three releases at the start whose presses never arrived). It goes through the same path a USB MIDI
// message takes on the hub: USB-MIDI packets, the parser, the note bus and the practice engine
void test_the_visionkey_100_capture_through_the_hub_path() {
    FILE *f = fopen("test/data/visionkey-100-capture.txt", "r");
    TEST_ASSERT_NOT_NULL(f);
    struct Msg {
        uint32_t ms;
        unsigned st, note, vel;
    };
    std::vector<Msg> msgs;
    char line[120];
    while (fgets(line, sizeof line, f)) {
        if (line[0] == '#' || line[0] == '\n') continue;
        Msg m;
        TEST_ASSERT_EQUAL(4, sscanf(line, "%u %x %x %x", &m.ms, &m.st, &m.note, &m.vel));
        msgs.push_back(m);
    }
    fclose(f);
    TEST_ASSERT_EQUAL(83, (int)msgs.size());

    NoteBus bus;
    BusSink sink(bus);
    UsbMidiParser parser;
    for (auto &m : msgs) {
        uint8_t packet[4] = {(uint8_t)(0x00 | (m.st >> 4)), (uint8_t)m.st, (uint8_t)m.note, (uint8_t)m.vel};  // cable 0, code index = status high nibble
        parser.feedTransfer(packet, 4, m.ms, sink);
    }
    TEST_ASSERT_EQUAL(0, (int)parser.stats().malformed);
    TEST_ASSERT_EQUAL(83, (int)parser.stats().notes);

    // an engine in free play: every event goes to it as the hub does
    PracticeEngine engine;
    PracticeSettings ps;
    static LessonStep step[] = {{0, 1, {60}, 0}};
    char msg[80];
    TEST_ASSERT_TRUE(engine.start(Mode::Melody, Lesson{step, 1}, ps, 0, msg, sizeof msg));
    std::map<int, int> held;  // our own count of which notes are down
    size_t i = 0;
    int presses = 0, releases = 0, unmatched = 0;
    NoteEvent e;
    uint32_t last = 0;
    while (bus.pop(e)) {
        TEST_ASSERT_TRUE(i < msgs.size());
        TEST_ASSERT_EQUAL(msgs[i].note, e.note);
        TEST_ASSERT_TRUE(e.source == NoteSource::UsbMidi);
        if (msgs[i].vel > 0) {
            TEST_ASSERT_EQUAL_MESSAGE(msgs[i].vel, e.velocity, "a velocity changed on the way");  // 21 to 95 unchanged
            presses++;
            held[e.note]++;
        } else {
            TEST_ASSERT_EQUAL(0, e.velocity);  // a release is a note-on with velocity 0, ends the note
            releases++;
            if (held[e.note] == 0) {
                unmatched++;  // a release whose press never arrived: ignored, nothing goes negative
            } else {
                held[e.note]--;
            }
        }
        engine.onNote(e);
        last = e.timeMs;
        i++;
    }
    TEST_ASSERT_EQUAL((int)msgs.size(), (int)i);
    // the capture holds FOUR releases without a press (notes 0x3E, 0x43, 0x41 and 0x2F, all in the first burst), not three
    // and its last key press (note 0x16) has no release because the listen ended with the key down. Everything else matches
    TEST_ASSERT_EQUAL(4, unmatched);
    for (auto &kv : held) {
        TEST_ASSERT_EQUAL_MESSAGE(kv.first == 0x16 ? 1 : 0, kv.second, "a note other than the key still down at the end of the capture is left sounding");
    }
    TEST_ASSERT_EQUAL(presses + releases, (int)msgs.size());
    // and the engine takes it all without trouble: after the key still down is released nothing is left on
    engine.onNote(NoteEvent{last + 10, 0x16, 0, 0, NoteSource::UsbMidi});
    CueList cues;
    engine.tick(last + 5000);
    engine.collect(last + 5000, cues);
    for (size_t k = 0; k < cues.count; k++) TEST_ASSERT_TRUE(cues.cue[k].role != LightRole::Played);
}

// ----- USB-MIDI packets -----

void test_usb_packets() {
    UsbMidiParser p;
    CollectSink s;
    uint8_t data[] = {0x09, 0x90, 60, 100, 0x08, 0x80, 60, 0, 0x0C, 0xC0, 5, 0, 0x04, 0xF0, 1, 2, 0x0F, 0xF8, 0, 0};
    p.feedTransfer(data, sizeof data, 7, s);
    TEST_ASSERT_EQUAL(2, (int)s.notes.size());
    TEST_ASSERT_TRUE(s.notes[0].source == NoteSource::UsbMidi);
    TEST_ASSERT_EQUAL(100, s.notes[0].velocity);
    TEST_ASSERT_EQUAL(0, s.notes[1].velocity);
    TEST_ASSERT_EQUAL(7, s.notes[0].timeMs);
}

void test_usb_hostile_packets_are_refused() {
    UsbMidiParser p;
    CollectSink s;
    uint8_t badData[] = {0x09, 0x90, 200, 100};   // data byte with bit 7
    uint8_t noStatus[] = {0x09, 0x10, 60, 100};   // no status byte
    uint8_t mismatch[] = {0x09, 0x80, 60, 100};   // code index says note on, status says note off
    uint8_t shortOne[] = {0x09, 0x90, 60};        // incomplete
    p.feedTransfer(badData, 4, 0, s);
    p.feedTransfer(noStatus, 4, 0, s);
    p.feedTransfer(mismatch, 4, 0, s);
    p.feedTransfer(shortOne, 3, 0, s);
    p.feedTransfer(nullptr, 8, 0, s);
    p.feedTransfer(badData, 0, 0, s);
    TEST_ASSERT_EQUAL(0, (int)s.notes.size());
    TEST_ASSERT_EQUAL(4, (int)p.stats().malformed);
    // a whole good packet followed by a stub still delivers the good one
    uint8_t mixed[] = {0x09, 0x90, 60, 100, 0x09, 0x90};
    p.feedTransfer(mixed, sizeof mixed, 0, s);
    TEST_ASSERT_EQUAL(1, (int)s.notes.size());
}

// ----- Bluetooth MIDI -----

void test_ble_packets_with_running_status_and_timestamps() {
    BleMidiParser p;
    CollectSink s;
    // header, ts, note on, ts, running-status note, ts, note off
    uint8_t pkt[] = {0x80 | 0x12, 0x80 | 0x34, 0x90, 60, 100, 0x80 | 0x35, 62, 90, 0x80 | 0x36, 0x80, 60, 0};
    p.feedPacket(pkt, sizeof pkt, 5, s);
    TEST_ASSERT_EQUAL(3, (int)s.notes.size());
    TEST_ASSERT_TRUE(s.notes[0].source == NoteSource::BleMidi);
    TEST_ASSERT_EQUAL(62, s.notes[1].note);
    TEST_ASSERT_EQUAL(0, s.notes[2].velocity);
    TEST_ASSERT_EQUAL(0, (int)p.badPackets());
}

// BLE-MIDI 1.0 lets a running-status message inside a packet leave out its timestamp byte: it then has the
// timestamp of the message before it. The specification allows a chord to arrive this way. Whether macOS or iOS
// really sends one like this is for a board check to confirm
void test_ble_running_status_without_a_timestamp_byte() {
    BleMidiParser p;
    CollectSink s;
    // header, ts, note on 60, then 62 and 64 as running status with no timestamp, then a timestamped note off
    uint8_t pkt[] = {0x80, 0x80, 0x90, 60, 100, 62, 90, 64, 80, 0x81, 0x80, 60, 0};
    p.feedPacket(pkt, sizeof pkt, 5, s);
    TEST_ASSERT_EQUAL(4, (int)s.notes.size());
    TEST_ASSERT_EQUAL(62, s.notes[1].note);
    TEST_ASSERT_EQUAL(90, s.notes[1].velocity);
    TEST_ASSERT_EQUAL(64, s.notes[2].note);
    TEST_ASSERT_EQUAL(0, s.notes[3].velocity);
    TEST_ASSERT_EQUAL(0, (int)p.badPackets());
    TEST_ASSERT_EQUAL(0, (int)p.stats().malformed);
    // a one data byte status (channel pressure) runs the same way
    uint8_t pressure[] = {0x80, 0x80, 0xD0, 10, 20, 30, 0x81, 0x90, 61, 1};
    p.feedPacket(pressure, sizeof pressure, 6, s);
    TEST_ASSERT_EQUAL(5, (int)s.notes.size());
    TEST_ASSERT_EQUAL(0, (int)p.badPackets());
}

// the omission only works inside a packet straight after a channel message: the first byte after the header must
// be a timestamp and running status ends with the packet
void test_ble_data_without_a_timestamp_or_a_status_is_still_refused() {
    BleMidiParser p;
    CollectSink s;
    uint8_t first[] = {0x80, 0x80, 0x90, 60, 100};
    p.feedPacket(first, sizeof first, 0, s);
    TEST_ASSERT_EQUAL(1, (int)s.notes.size());
    // a new packet whose first byte after the header is data: the last packet's running status has ended and the
    // timestamp is missing
    uint8_t noTs[] = {0x80, 62, 90};
    p.feedPacket(noTs, sizeof noTs, 1, s);
    TEST_ASSERT_EQUAL(1, (int)s.notes.size());
    TEST_ASSERT_TRUE(p.badPackets() > 0);
    // a system common message leaves running status in force, but the running-status message after it needs a
    // timestamp of its own. This one has none, so it is refused
    BleMidiParser q;
    CollectSink t;
    uint8_t afterCommon[] = {0x80, 0x80, 0x90, 60, 100, 0x80, 0xF6, 62, 90};
    q.feedPacket(afterCommon, sizeof afterCommon, 0, t);
    TEST_ASSERT_EQUAL(1, (int)t.notes.size());
    TEST_ASSERT_TRUE(q.badPackets() > 0);
}

void test_ble_hostile_packets() {
    BleMidiParser p;
    CollectSink s;
    uint8_t noHeader[] = {0x10, 0x90, 60, 100};
    uint8_t twoByte[] = {0x80, 0x90};
    uint8_t headerOnlyBit6[] = {0xC0, 0x80, 0x90, 60, 100};
    p.feedPacket(noHeader, sizeof noHeader, 0, s);
    p.feedPacket(twoByte, sizeof twoByte, 0, s);
    p.feedPacket(headerOnlyBit6, sizeof headerOnlyBit6, 0, s);
    p.feedPacket(nullptr, 20, 0, s);
    TEST_ASSERT_EQUAL(0, (int)s.notes.size());
    TEST_ASSERT_EQUAL(4, (int)p.badPackets());
    // a message with no timestamp byte is not played
    uint8_t noTs[] = {0x80, 0x90, 60, 100};  // header then status straight away
    p.feedPacket(noTs, sizeof noTs, 0, s);
    // here 0x90 is read as the timestamp, so 60 and 100 have no status
    TEST_ASSERT_EQUAL(0, (int)s.notes.size());
}

void test_ble_sysex_spanning_packets() {
    BleMidiParser p;
    CollectSink s;
    uint8_t one[] = {0x80, 0x80, 0xF0, 1, 2, 3};
    uint8_t two[] = {0x80, 4, 5, 0x81, 0xF7, 0x82, 0x90, 60, 100};
    p.feedPacket(one, sizeof one, 0, s);
    p.feedPacket(two, sizeof two, 1, s);
    TEST_ASSERT_EQUAL(1, (int)s.notes.size());
}

void test_ble_encode_round_trip() {
    uint8_t out[5];
    NoteEvent e{0x1234, 64, 90, 2, NoteSource::UsbMidi};
    TEST_ASSERT_EQUAL(5, (int)encodeBleNote(e, out));
    BleMidiParser p;
    CollectSink s;
    p.feedPacket(out, 5, 0, s);
    TEST_ASSERT_EQUAL(1, (int)s.notes.size());
    TEST_ASSERT_EQUAL(64, s.notes[0].note);
    TEST_ASSERT_EQUAL(90, s.notes[0].velocity);
    TEST_ASSERT_EQUAL(2, s.notes[0].channel);
    NoteEvent off{0, 64, 0, 2, NoteSource::UsbMidi};
    encodeBleNote(off, out);
    TEST_ASSERT_EQUAL(0x82, out[2]);
    NoteEvent bad{0, 200, 90, 2, NoteSource::UsbMidi};
    TEST_ASSERT_EQUAL(0, (int)encodeBleNote(bad, out));
    NoteEvent badChannel{0, 60, 90, 16, NoteSource::UsbMidi};
    TEST_ASSERT_EQUAL(0, (int)encodeBleNote(badChannel, out));
}

// ----- Bluetooth MIDI: the BLE-MIDI 1.0 running status rules -----
//
// In short, from the specification's packet encoding:
//   1. a running-status message may only follow a full message in the same packet
//   2. every status byte has a timestamp byte in front of it. A running-status message may leave its timestamp
//      out and then shares the one before it
//   3. system common and real-time messages leave running status in force, but the running-status message after
//      one needs its own timestamp
//   4. the end of a packet ends running status
// A real-time message may sit inside a sysex. Inside any other message it may not.

// what one packet played and how many bad packets it added
struct BleResult {
    std::vector<NoteEvent> notes;
    int allOff;
    uint32_t bad;
};

static BleResult blePacket(BleMidiParser &p, std::vector<uint8_t> pkt, uint32_t t = 0) {
    CollectSink s;
    uint32_t before = p.badPackets();
    p.feedPacket(pkt.data(), pkt.size(), t, s);
    return BleResult{s.notes, s.allOff, p.badPackets() - before};
}

// data straight after the header is refused unless a sysex is open, even when the last packet set running status
void test_ble_data_straight_after_the_header_is_refused() {
    BleMidiParser p;
    BleResult r = blePacket(p, {0x80, 62, 90});
    TEST_ASSERT_EQUAL(0, (int)r.notes.size());
    TEST_ASSERT_EQUAL(1, (int)r.bad);
    TEST_ASSERT_EQUAL(1, (int)blePacket(p, {0x80, 0x80, 0x90, 60, 100}).notes.size());
    r = blePacket(p, {0x80, 62, 90, 64, 80});
    TEST_ASSERT_EQUAL(0, (int)r.notes.size());
    TEST_ASSERT_EQUAL(1, (int)r.bad);
    // the packet layer refuses the data itself. Passed down, it would show here as malformed
    TEST_ASSERT_EQUAL(0, (int)p.stats().malformed);
}

// rule 4: running status ends with the packet. A new packet cannot run on from the last one, with or without a
// timestamp in front of the data, until a full message sets it again
void test_ble_running_status_ends_with_the_packet() {
    BleMidiParser p;
    TEST_ASSERT_EQUAL(1, (int)blePacket(p, {0x80, 0x80, 0x90, 60, 100}).notes.size());
    BleResult r = blePacket(p, {0x80, 0x81, 62, 90});
    TEST_ASSERT_EQUAL(0, (int)r.notes.size());
    TEST_ASSERT_EQUAL(1, (int)r.bad);
    r = blePacket(p, {0x80, 0x81, 62, 90, 64, 80});
    TEST_ASSERT_EQUAL(0, (int)r.notes.size());
    TEST_ASSERT_EQUAL(1, (int)r.bad);
    // the same notes with the status byte sent again are played
    r = blePacket(p, {0x80, 0x81, 0x90, 62, 90, 64, 80});
    TEST_ASSERT_EQUAL(2, (int)r.notes.size());
    TEST_ASSERT_EQUAL(64, r.notes[1].note);
    TEST_ASSERT_EQUAL(0, (int)r.bad);
    // each refused packet counts once, as a bad packet. Its data never reaches the byte parser to count again
    TEST_ASSERT_EQUAL(0, (int)p.stats().malformed);
}

// rule 3: a real-time message between two running-status messages leaves running status in force. The second one
// has its own timestamp, so it is played
void test_ble_running_status_after_realtime_with_a_timestamp_is_played() {
    for (uint8_t rt : {0xF8, 0xFA, 0xFE, 0xFF}) {
        BleMidiParser p;
        BleResult r = blePacket(p, {0x80, 0x80, 0x90, 60, 100, 0x81, rt, 0x82, 62, 90});
        TEST_ASSERT_EQUAL(2, (int)r.notes.size());
        TEST_ASSERT_EQUAL(62, r.notes[1].note);
        TEST_ASSERT_EQUAL(90, r.notes[1].velocity);
        TEST_ASSERT_EQUAL(0, (int)r.bad);
    }
}

// a real-time message between two running-status messages leaves running status in force and the data after it
// may run on without a timestamp of its own. Android's own encoder writes this whenever a clock or active sensing
// byte lands in the same millisecond as the notes around it. BlueZ and Windows read it this way too
void test_ble_running_status_runs_on_through_a_realtime_message() {
    for (uint8_t rt : {0xF8, 0xFA, 0xFE, 0xFF}) {
        BleMidiParser p;
        BleResult r = blePacket(p, {0x80, 0x80, 0x90, 60, 100, 0x81, rt, 62, 90, 64, 80});
        TEST_ASSERT_EQUAL(3, (int)r.notes.size());
        TEST_ASSERT_EQUAL(62, r.notes[1].note);
        TEST_ASSERT_EQUAL(64, r.notes[2].note);
        TEST_ASSERT_EQUAL(0, (int)r.bad);
    }
    // a packet from a port of Android's encoder: four notes, the third straight after a clock byte
    BleMidiParser p;
    BleResult r =
        blePacket(p, {0xB1, 0xA5, 0x90, 0x76, 0x22, 0xAC, 0x25, 0x2D, 0xAD, 0xF8, 0x1C, 0x64, 0xBD, 0x06, 0x60});
    TEST_ASSERT_EQUAL(4, (int)r.notes.size());
    TEST_ASSERT_EQUAL(0x1C, r.notes[2].note);
    TEST_ASSERT_EQUAL(0x64, r.notes[2].velocity);
    TEST_ASSERT_EQUAL(0x06, r.notes[3].note);
    TEST_ASSERT_EQUAL(0, (int)r.bad);
    TEST_ASSERT_EQUAL(0, (int)p.stats().malformed);
}

// a real-time message with no channel message before it in the packet leaves nothing to run on, whatever the last
// packet set (rules 1 and 4), so data after it is refused
void test_ble_data_after_realtime_with_no_running_status_is_refused() {
    BleMidiParser q;
    TEST_ASSERT_EQUAL(1, (int)blePacket(q, {0x80, 0x80, 0x90, 60, 100}).notes.size());
    BleResult r = blePacket(q, {0x80, 0x81, 0xF8, 62, 90});
    TEST_ASSERT_EQUAL(0, (int)r.notes.size());
    TEST_ASSERT_EQUAL(1, (int)r.bad);
    TEST_ASSERT_EQUAL(0, (int)q.stats().malformed);
}

// rule 3: a system common message leaves running status in force when the running-status message after it has its
// own timestamp. The data bytes of a quarter frame, song position or song select are their own, not running
// status. A lone end of exclusive is a system common message too
void test_ble_running_status_after_system_common_with_a_timestamp_is_played() {
    const std::vector<std::vector<uint8_t>> commons = {{0xF6}, {0xF1, 0x05}, {0xF2, 0x01, 0x02}, {0xF3, 0x07}, {0xF7}};
    for (auto &common : commons) {
        std::vector<uint8_t> pkt = {0x80, 0x80, 0x90, 60, 100, 0x81};
        pkt.insert(pkt.end(), common.begin(), common.end());
        pkt.insert(pkt.end(), {0x82, 62, 90});
        BleMidiParser p;
        BleResult r = blePacket(p, pkt);
        TEST_ASSERT_EQUAL(2, (int)r.notes.size());
        TEST_ASSERT_EQUAL(62, r.notes[1].note);
        TEST_ASSERT_EQUAL(0, (int)r.bad);
    }
}

// rule 3 again: with no timestamp after the system common message the running-status message is refused. The note
// before it stands
void test_ble_running_status_after_system_common_without_a_timestamp_is_refused() {
    const std::vector<std::vector<uint8_t>> commons = {{0xF6}, {0xF1, 0x05}, {0xF2, 0x01, 0x02}};
    for (auto &common : commons) {
        std::vector<uint8_t> pkt = {0x80, 0x80, 0x90, 60, 100, 0x81};
        pkt.insert(pkt.end(), common.begin(), common.end());
        pkt.insert(pkt.end(), {62, 90});
        BleMidiParser p;
        BleResult r = blePacket(p, pkt);
        TEST_ASSERT_EQUAL(1, (int)r.notes.size());
        TEST_ASSERT_EQUAL(60, r.notes[0].note);
        TEST_ASSERT_EQUAL(1, (int)r.bad);
    }
}

// a sysex may span packets. The continuation follows the header straight away, a real-time message with its own
// timestamp may sit inside it and an end of exclusive with its timestamp closes it. One data byte after the header
// is a whole continuation packet. Inside a sysex a byte with bit 7 set after data is a timestamp, even F7
void test_ble_sysex_continuation_with_realtime_inside() {
    BleMidiParser p;
    BleResult r = blePacket(p, {0x80, 0x80, 0xF0, 0x7D, 1, 0x81, 0xF8, 2, 3});
    TEST_ASSERT_EQUAL(0, (int)r.notes.size());
    TEST_ASSERT_EQUAL(0, (int)r.bad);
    r = blePacket(p, {0x80, 4});
    TEST_ASSERT_EQUAL(0, (int)r.bad);
    r = blePacket(p, {0x80, 5, 0xF7, 0xF8, 6, 0x81, 0xF7, 0x82, 0x90, 60, 100});
    TEST_ASSERT_EQUAL(1, (int)r.notes.size());
    TEST_ASSERT_EQUAL(0, (int)r.bad);
    TEST_ASSERT_EQUAL(7, (int)p.stats().sysexBytes);  // 7D, 1, 2, 3, 4, 5 and 6
}

// an end of exclusive after its timestamp closes the sysex whatever comes next. A timestamp byte of F8 or above in
// front of the next message is a timestamp, not a real-time byte inside the sysex
void test_ble_sysex_end_followed_by_a_high_timestamp_ends_the_sysex() {
    for (uint8_t ts : {0xF8, 0xFA, 0xFF}) {
        BleMidiParser p;
        BleResult r = blePacket(p, {0x80, 0x80, 0xF0, 1, 2, 0x81, 0xF7, ts, 0x90, 60, 100});
        TEST_ASSERT_EQUAL(1, (int)r.notes.size());
        TEST_ASSERT_EQUAL(0, (int)r.bad);
        // the same at the start of a continuation packet
        BleMidiParser q;
        blePacket(q, {0x80, 0x80, 0xF0, 1});
        r = blePacket(q, {0x80, 0x80, 0xF7, ts, 0x80, 60, 60});
        TEST_ASSERT_EQUAL(1, (int)r.notes.size());
        TEST_ASSERT_EQUAL(0, r.notes[0].velocity);
        TEST_ASSERT_EQUAL(0, (int)r.bad);
    }
}

// a real-time byte inside a channel message breaks the BLE-MIDI layout, which keeps real-time messages apart from
// every message except a sysex. The note is refused, with or without a timestamp in front of the real-time byte.
// The jack follows MIDI 1.0, where a real-time byte may sit anywhere, so the same message there is still a note
void test_realtime_inside_a_channel_message_is_refused_over_bluetooth_but_not_on_the_jack() {
    for (uint8_t ts : {0x82, 0x9A, 0xB0, 0xF0}) {
        BleMidiParser p;
        BleResult r = blePacket(p, {0x80, 0x81, 0x90, ts, 0xF8, 0x3C, 0x64});
        TEST_ASSERT_EQUAL(0, (int)r.notes.size());
        TEST_ASSERT_EQUAL(1, (int)r.bad);
    }
    BleMidiParser p;
    BleResult r = blePacket(p, {0x80, 0x81, 0x90, 0x3C, 0xF8, 0x64});
    TEST_ASSERT_EQUAL(0, (int)r.notes.size());
    TEST_ASSERT_EQUAL(1, (int)r.bad);
    MidiParser jack(NoteSource::MidiJack);
    CollectSink s;
    feedAll(jack, s, {0x90, 0xF8, 0x3C, 0xF8, 0x64});
    TEST_ASSERT_EQUAL(1, (int)s.notes.size());
    TEST_ASSERT_EQUAL(0, (int)jack.stats().malformed);
}

// any other status byte after a timestamp inside an open sysex ends the sysex and is read as the status it is, as
// MIDI 1.0 has it and as BlueZ and Windows read it. The BLE-MIDI text does not say. The cut sysex counts once as
// malformed. A new sysex or a system common message ends it the same way
void test_ble_another_status_inside_a_sysex_ends_it() {
    BleMidiParser p;
    BleResult r = blePacket(p, {0x80, 0x80, 0xF0, 1, 0x81, 0x90, 60, 100});
    TEST_ASSERT_EQUAL(1, (int)r.notes.size());
    TEST_ASSERT_EQUAL(60, r.notes[0].note);
    TEST_ASSERT_EQUAL(0, (int)r.bad);
    TEST_ASSERT_EQUAL(1, (int)p.stats().sysexBytes);
    TEST_ASSERT_EQUAL(1, (int)p.stats().malformed);
    // in a continuation packet too
    BleMidiParser q;
    blePacket(q, {0x80, 0x80, 0xF0, 1});
    r = blePacket(q, {0x80, 2, 0x82, 0x80, 62, 0});
    TEST_ASSERT_EQUAL(1, (int)r.notes.size());
    TEST_ASSERT_EQUAL(0, r.notes[0].velocity);
    TEST_ASSERT_EQUAL(0, (int)r.bad);
    // a new sysex, then a system common message
    BleMidiParser s;
    r = blePacket(s, {0x80, 0x80, 0xF0, 1, 0x81, 0xF0, 2, 0x82, 0xF6, 0x83, 0x90, 64, 80});
    TEST_ASSERT_EQUAL(1, (int)r.notes.size());
    TEST_ASSERT_EQUAL(0, (int)r.bad);
    TEST_ASSERT_EQUAL(2, (int)s.stats().malformed);
    TEST_ASSERT_EQUAL(2, (int)s.stats().sysexBytes);
}

// a sysex write the link cut short (70 bytes cut to 64) never sends its end. The notes after it come every 50 ms,
// never quiet for 500 ms, so only the next status can end the sysex. Every one of them must be played
void test_ble_notes_after_a_cut_sysex_write_are_played() {
    BleMidiParser p;
    std::vector<uint8_t> cut = {0x80, 0x80, 0xF0};
    while (cut.size() < 64) {
        cut.push_back(0x11);
    }
    blePacket(p, cut, 0);
    int played = 0;
    for (uint32_t k = 1; k <= 120; k++) {
        played += (int)blePacket(p, {0x80, 0x81, 0x90, 60, (uint8_t)(k % 2 ? 100 : 0)}, k * 50).notes.size();
    }
    TEST_ASSERT_EQUAL(120, played);
    TEST_ASSERT_EQUAL(0, (int)p.badPackets());
    TEST_ASSERT_EQUAL(1, (int)p.stats().malformed);
}

// running status set before a sysex in the same packet is in force again after the sysex's end of exclusive, so the
// next running-status message may leave out its timestamp. Android's encoder writes this: a sysex never touches its
// running status. The specification does not settle it either way. A sysex that ends in a later packet brings no
// running status back, since running status ends with the packet (rule 4)
void test_ble_running_status_survives_a_sysex_closed_in_the_packet() {
    BleMidiParser p;
    BleResult r = blePacket(p, {0x80, 0x80, 0x90, 60, 100, 0x81, 0xF0, 1, 2, 0x82, 0xF7, 62, 90, 0x83, 64, 80});
    TEST_ASSERT_EQUAL(3, (int)r.notes.size());
    TEST_ASSERT_EQUAL(62, r.notes[1].note);
    TEST_ASSERT_EQUAL(64, r.notes[2].note);
    TEST_ASSERT_EQUAL(0, (int)r.bad);
    BleMidiParser q;
    blePacket(q, {0x80, 0x80, 0x90, 60, 100, 0x81, 0xF0, 1});
    r = blePacket(q, {0x80, 2, 0x82, 0xF7, 0x83, 62, 90});
    TEST_ASSERT_EQUAL(0, (int)r.notes.size());
    TEST_ASSERT_EQUAL(1, (int)r.bad);
}

// a packet that ends inside a message counts once, as a bad packet. The half-read message does not linger to be
// counted again as a stall when the next packet comes more than 500 ms later
void test_ble_a_packet_ending_inside_a_message_counts_once() {
    BleMidiParser p;
    BleResult r = blePacket(p, {0x80, 0x80, 0x90, 60}, 0);
    TEST_ASSERT_EQUAL(1, (int)r.bad);
    r = blePacket(p, {0x80, 0x80, 0x90, 62, 90}, 1000);
    TEST_ASSERT_EQUAL(1, (int)r.notes.size());
    TEST_ASSERT_EQUAL(0, (int)r.bad);
    TEST_ASSERT_EQUAL(0, (int)p.stats().malformed);
}

// a sysex left open by a sender that went quiet is dropped after 500 ms, so the next packet is read as messages and
// its note is played
void test_ble_a_sysex_left_open_does_not_swallow_a_later_note() {
    BleMidiParser p;
    blePacket(p, {0x80, 0x80, 0xF0, 1, 2}, 0);
    BleResult r = blePacket(p, {0x80, 0x81, 0x90, 60, 100}, 600);
    TEST_ASSERT_EQUAL(1, (int)r.notes.size());
    TEST_ASSERT_EQUAL(0, (int)r.bad);
    TEST_ASSERT_EQUAL(1, (int)p.stats().malformed);  // the sysex that never ended
}

// the jack keeps MIDI 1.0 running status: it carries on through real-time bytes with nothing in front of the data
// and a system common message ends it. None of the Bluetooth rules reach it
void test_the_jack_keeps_midi_1_running_status() {
    MidiParser p(NoteSource::MidiJack);
    CollectSink s;
    feedAll(p, s, {0x90, 60, 100, 0xF8, 62, 90, 0xFE, 64, 80, 0xF1, 0x05, 65, 70});
    TEST_ASSERT_EQUAL(3, (int)s.notes.size());
    TEST_ASSERT_EQUAL(64, s.notes[2].note);
    TEST_ASSERT_EQUAL(3, (int)p.stats().malformed);  // the quarter frame's data byte and the two after it have no status
}

// ----- Bluetooth MIDI against a reference reading of the specification -----

// what the hub hears from one message: a note (velocity 0 for a release) or all notes off
struct Heard {
    char kind;  // 'n' note, 'a' all notes off
    uint8_t note, velocity, channel;
    bool operator==(const Heard &o) const {
        return kind == o.kind && note == o.note && velocity == o.velocity && channel == o.channel;
    }
};

class HeardSink : public MidiSink {
   public:
    std::vector<Heard> heard;
    void note(const NoteEvent &e) override { heard.push_back(Heard{'n', e.note, e.velocity, e.channel}); }
    void allNotesOff(uint8_t channel) override { heard.push_back(Heard{'a', 0, 0, channel}); }
};

// BLE-MIDI 1.0 read straight from the rules above, written apart from the parser so that the two can be compared.
// Returns false for a packet that breaks a rule. `sysex` carries an open sysex from one packet to the next, the
// only thing allowed across a packet boundary. Where the specification is silent the reading does what the hub
// does: after a broken rule it drops running status and carries on from the next byte with bit 7 set, read as a
// timestamp. Data after a real-time message runs on in the running status, as Android writes it. Inside a sysex a
// status byte other than real-time or an end of exclusive ends the sysex and is read as itself, as in MIDI 1.0. An
// end of exclusive in the packet that opened the sysex brings back the running status from before it
static bool referencePacket(const uint8_t *p, size_t n, bool &sysex, std::vector<Heard> &out) {
    if (p == nullptr || n < 2 || (p[0] & 0xC0) != 0x80) {
        return false;  // a header byte has bit 7 set and bit 6 clear and at least one byte follows it
    }
    bool ok = true;
    uint8_t running = 0;  // rule 4: no running status at the start of a packet
    uint8_t held = 0;     // the running status a sysex opened in this packet set aside
    bool omit = false;    // rules 1 to 3: a running-status message may leave out its timestamp here
    size_t i = 1;
    auto isData = [&](size_t k) { return k < n && p[k] < 0x80; };
    auto broken = [&]() {
        ok = false;
        running = 0;
        omit = false;
        while (isData(i)) {
            i++;
        }
    };
    // the data bytes of a channel message. A byte with bit 7 set before they are all in cuts it short, a real-time
    // byte included
    auto channel = [&](uint8_t status) {
        uint8_t type = status & 0xF0;
        uint8_t need = (type == 0xC0 || type == 0xD0) ? 1 : 2;
        uint8_t d[2] = {0, 0};
        for (uint8_t k = 0; k < need; k++) {
            if (!isData(i)) {
                broken();
                return;
            }
            d[k] = p[i++];
        }
        uint8_t ch = status & 0x0F;
        if (type == 0x90 || type == 0x80) {
            out.push_back(Heard{'n', d[0], type == 0x80 ? (uint8_t)0 : d[1], ch});
        } else if (type == 0xB0 && (d[0] == 123 || d[0] == 120)) {
            out.push_back(Heard{'a', 0, 0, ch});
        }
        omit = true;
    };
    while (i < n) {
        if (isData(i)) {
            if (sysex) {
                i++;  // sysex data, straight after the header in a continuation
            } else if (omit) {
                channel(running);  // rules 1 and 2: running status without a timestamp
            } else {
                broken();  // no timestamp where one is needed
            }
            continue;
        }
        // a timestamp byte, then the byte it belongs to
        if (++i == n) {
            ok = false;  // nothing after the timestamp
            break;
        }
        uint8_t s = p[i];
        if (sysex) {
            if (s == 0xF7) {
                i++;
                sysex = false;
                running = held;
                held = 0;
                omit = running != 0;
                continue;
            }
            if (s >= 0xF8 || s < 0x80) {
                i++;
                continue;  // sysex data after a timestamp or a real-time message inside the sysex
            }
            sysex = false;  // cut short: the status byte is read below as itself
            held = 0;
        }
        if (s < 0x80) {
            if (running == 0) {
                broken();  // no full message yet in this packet
            } else {
                channel(running);  // a running-status message with its own timestamp
            }
            continue;
        }
        i++;
        omit = false;
        if (s >= 0xF8) {
            omit = running != 0;  // real-time: running status stays (rule 3) and data may run on after it
            continue;
        }
        if (s == 0xF0) {
            sysex = true;
            held = running;
            running = 0;
            continue;
        }
        if (s > 0xF0) {
            // system common, a lone F7 included: running status stays (rule 3)
            int need = s == 0xF2 ? 2 : (s == 0xF1 || s == 0xF3) ? 1 : 0;
            for (int k = 0; k < need; k++) {
                if (!isData(i)) {
                    broken();
                    break;
                }
                i++;
            }
            continue;
        }
        running = s;
        channel(s);
    }
    return ok;
}

static std::string hexOf(const uint8_t *b, size_t n) {
    std::string s;
    char x[4];
    for (size_t k = 0; k < n; k++) {
        snprintf(x, sizeof x, "%02X ", (unsigned)b[k]);
        s += x;
    }
    return s;
}

static std::string heardOf(const std::vector<Heard> &v) {
    std::string s = "[";
    char x[24];
    for (auto &h : v) {
        if (h.kind == 'n') {
            snprintf(x, sizeof x, " %u/%u/c%u", (unsigned)h.note, (unsigned)h.velocity, (unsigned)h.channel);
        } else {
            snprintf(x, sizeof x, " off/c%u", (unsigned)h.channel);
        }
        s += x;
    }
    return s + " ]";
}

static HeardSink parserHeard;
static std::vector<Heard> referenceHeard;

// one packet read by the parser and by the reference from the same starting point. The notes must match and the
// parser must count the packet bad exactly when the reference finds a broken rule. Returns the reference's verdict
static bool sameReading(BleMidiParser &p, bool &sysex, const uint8_t *pkt, size_t n) {
    parserHeard.heard.clear();
    referenceHeard.clear();
    uint32_t before = p.badPackets();
    p.feedPacket(pkt, n, 0, parserHeard);
    bool valid = referencePacket(pkt, n, sysex, referenceHeard);
    uint32_t bad = p.badPackets() - before;
    if (!(parserHeard.heard == referenceHeard) || bad != (valid ? 0u : 1u)) {
        static char msg[400];
        snprintf(msg, sizeof msg, "packet %s: reference %s %s, parser %s with %u bad", hexOf(pkt, n).c_str(),
                 valid ? "valid" : "broken", heardOf(referenceHeard).c_str(), heardOf(parserHeard.heard).c_str(),
                 (unsigned)bad);
        TEST_FAIL_MESSAGE(msg);
    }
    return valid;
}

// the counts behind each set, with the processor time it took as well as the time on the clock, which a busy
// machine stretches
struct Took {
    std::chrono::steady_clock::time_point wall = std::chrono::steady_clock::now();
    clock_t cpu = clock();
};

static void report(const char *set, unsigned long packets, unsigned long valid, const Took &took) {
    long wall = (long)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - took.wall)
                    .count();
    long cpu = (long)((clock() - took.cpu) * 1000 / CLOCKS_PER_SEC);
    printf("%s: %lu packets (%lu valid) read the same, %ld ms of processor time, %ld ms on the clock\n", set, packets,
           valid, cpu, wall);
    fflush(stdout);
}

// every packet of up to six bytes after the header over three small alphabets, from five starting points: a new
// link, after a note whose running status must not leak, inside a sysex, after a packet cut short inside a message
// and after a sysex packet that ended on a timestamp byte
void test_ble_parser_matches_the_reference_on_every_short_packet() {
    const std::vector<uint8_t> alphabets[] = {
        {0x80, 0x90, 0xF0, 0xF6, 0xF7, 0xF8, 0x3C, 0x00},
        {0x81, 0x90, 0xF1, 0xF8, 0xC0, 0x3C, 0x00, 0xFF},
        {0x82, 0xB0, 0x7B, 0xF2, 0xF3, 0xF7, 0xFA, 0x01},
    };
    const int longest[] = {6, 6, 5};
    const std::vector<uint8_t> starts[] = {
        {},
        {0x80, 0x80, 0x90, 60, 100},
        {0x80, 0x80, 0xF0, 1},
        {0x80, 0x80, 0x90, 60},
        {0x80, 0x80, 0xF0, 1, 0x81},
    };
    Took took;
    unsigned long packets = 0, valid = 0;
    for (int a = 0; a < 3; a++) {
        const std::vector<uint8_t> &alpha = alphabets[a];
        for (auto &start : starts) {
            BleMidiParser base;
            bool baseSysex = false;
            if (!start.empty()) {
                sameReading(base, baseSysex, start.data(), start.size());
            }
            uint8_t pkt[7] = {0x80};
            int idx[6] = {0};
            for (int len = 0; len <= longest[a]; len++) {
                for (int k = 0; k < len; k++) {
                    idx[k] = 0;
                }
                while (true) {
                    for (int k = 0; k < len; k++) {
                        pkt[1 + k] = alpha[idx[k]];
                    }
                    BleMidiParser p = base;
                    bool sysex = baseSysex;
                    valid += sameReading(p, sysex, pkt, 1 + len) ? 1 : 0;
                    packets++;
                    int k = len - 1;
                    while (k >= 0 && ++idx[k] == (int)alpha.size()) {
                        idx[k--] = 0;
                    }
                    if (k < 0) {
                        break;
                    }
                }
            }
        }
    }
    report("every short packet", packets, valid, took);
}

// a byte for a random packet: mostly data, then timestamps or status bytes of any kind, channel status bytes and
// system bytes
static uint8_t randomByte(std::mt19937 &rng) {
    uint32_t r = rng();
    uint32_t v = r >> 8;
    switch (r % 8) {
        case 0:
        case 1:
        case 2:
            return (uint8_t)(v & 0x7F);
        case 3:
            return (uint8_t)(v % 2 ? 60 : 123);
        case 4:
        case 5:
            return (uint8_t)(0x80 | (v & 0x7F));
        case 6:
            return (uint8_t)(0x80 + v % 0x70);
        default:
            return (uint8_t)(0xF0 | (v & 0x0F));
    }
}

// longer packets of random bytes in runs that share a link, from a fixed seed. Most break a rule somewhere
void test_ble_parser_matches_the_reference_on_random_packets() {
    std::mt19937 rng(20261221);
    Took took;
    unsigned long packets = 0, valid = 0;
    for (int run = 0; run < 30000; run++) {
        BleMidiParser p;
        bool sysex = false;
        int count = 1 + (int)(rng() % 6);
        for (int k = 0; k < count; k++) {
            uint8_t pkt[40];
            size_t n = 1 + rng() % 40;
            pkt[0] = rng() % 32 == 0 ? (uint8_t)rng() : (uint8_t)(0x80 | (rng() & 0x3F));
            for (size_t j = 1; j < n; j++) {
                pkt[j] = randomByte(rng);
            }
            valid += sameReading(p, sysex, pkt, n) ? 1 : 0;
            packets++;
        }
    }
    report("random packets", packets, valid, took);
}

// a packet a sender following BLE-MIDI 1.0 may build: full and running-status messages with their timestamps or
// without where that is allowed, real-time and system common messages between them, a sysex in one packet or
// across several with real-time inside. Like Android's encoder it leaves out the timestamp after a real-time
// message or a sysex closed in the packet. `open` says whether a sysex is still open from the last packet
static std::vector<uint8_t> conformingPacket(std::mt19937 &rng, bool &open) {
    std::vector<uint8_t> pkt{(uint8_t)(0x80 | (rng() & 0x3F))};
    auto timestamp = [&]() { pkt.push_back((uint8_t)(0x80 | (rng() & 0x7F))); };
    auto data = [&]() { pkt.push_back((uint8_t)(rng() & 0x7F)); };
    // data for a channel status, with a release or all notes off now and then
    auto channelData = [&](uint8_t status) {
        uint8_t type = status & 0xF0;
        if (type == 0xC0 || type == 0xD0) {
            data();
        } else if (type == 0xB0 && rng() % 4 == 0) {
            pkt.push_back(rng() % 2 ? 123 : 120);
            data();
        } else if (type == 0x90 && rng() % 4 == 0) {
            data();
            pkt.push_back(0);
        } else {
            data();
            data();
        }
    };
    // the rest of a sysex: its data with a real-time message inside now and then, then its end. True when the
    // packet stops with the sysex still open
    auto sysexRest = [&](int least) {
        int count = least + (int)(rng() % 6);
        for (int k = 0; k < count; k++) {
            data();
        }
        if (rng() % 3 == 0) {
            timestamp();
            pkt.push_back((uint8_t)(0xF8 + rng() % 8));
            for (int k = (int)(rng() % 3); k > 0; k--) {
                data();
            }
        }
        if (rng() % 3 == 0) {
            return true;
        }
        timestamp();
        pkt.push_back(0xF7);
        return false;
    };
    if (open) {
        open = sysexRest(1);
        if (open) {
            return pkt;
        }
    }
    uint8_t running = 0;
    bool mayOmit = false;
    int parts = 1 + (int)(rng() % 5);
    for (int m = 0; m < parts; m++) {
        int kind = (int)(rng() % 10);
        if (kind <= 3 || (kind <= 5 && running == 0)) {
            static const uint8_t types[] = {0x80, 0x90, 0xA0, 0xB0, 0xC0, 0xD0, 0xE0};
            uint8_t status = (uint8_t)(types[rng() % 7] | (rng() % 16));
            timestamp();
            pkt.push_back(status);
            channelData(status);
            running = status;
            mayOmit = true;
        } else if (kind <= 5) {
            if (!mayOmit || rng() % 2) {
                timestamp();
            }
            channelData(running);
            mayOmit = true;
        } else if (kind == 6) {
            timestamp();
            pkt.push_back((uint8_t)(0xF8 + rng() % 8));
            mayOmit = running != 0;
        } else if (kind == 7) {
            static const uint8_t common[] = {0xF1, 0xF2, 0xF3, 0xF6};
            uint8_t s = common[rng() % 4];
            timestamp();
            pkt.push_back(s);
            for (int k = s == 0xF2 ? 2 : s == 0xF6 ? 0 : 1; k > 0; k--) {
                data();
            }
            mayOmit = false;
        } else {
            timestamp();
            pkt.push_back(0xF0);
            if (sysexRest(0)) {
                open = true;
                return pkt;
            }
            mayOmit = running != 0;
        }
    }
    return pkt;
}

// conforming packets on one long link. The reference must accept every one (if not, the generator is wrong). The
// parser must play each exactly as the reference does without counting a bad packet
void test_ble_parser_matches_the_reference_on_conforming_packets() {
    std::mt19937 rng(153);
    BleMidiParser p;
    bool sysex = false;
    bool open = false;
    Took took;
    unsigned long packets = 0;
    for (int k = 0; k < 100000; k++) {
        std::vector<uint8_t> pkt = conformingPacket(rng, open);
        if (!sameReading(p, sysex, pkt.data(), pkt.size())) {
            static char msg[300];
            snprintf(msg, sizeof msg, "the reference refuses a conforming packet: %s",
                     hexOf(pkt.data(), pkt.size()).c_str());
            TEST_FAIL_MESSAGE(msg);
        }
        packets++;
    }
    report("conforming packets", packets, packets, took);
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_note_on_and_off);
    RUN_TEST(test_running_status_and_velocity_zero);
    RUN_TEST(test_realtime_bytes_inside_a_message_change_nothing);
    RUN_TEST(test_truncated_message_is_dropped_and_the_next_is_clean);
    RUN_TEST(test_stray_data_without_status_is_counted_not_played);
    RUN_TEST(test_sysex_is_skipped_and_never_buffered);
    RUN_TEST(test_sysex_without_an_end_is_ended_by_the_next_status_or_a_stall);
    RUN_TEST(test_a_stalled_partial_message_does_not_swallow_the_next);
    RUN_TEST(test_system_common_cancels_running_status_and_other_channel_messages_are_ignored);
    RUN_TEST(test_flood_is_bounded_by_the_bus);
    RUN_TEST(test_usb_packets);
    RUN_TEST(test_the_visionkey_100_capture_through_the_hub_path);
    RUN_TEST(test_usb_hostile_packets_are_refused);
    RUN_TEST(test_ble_packets_with_running_status_and_timestamps);
    RUN_TEST(test_ble_running_status_without_a_timestamp_byte);
    RUN_TEST(test_ble_data_without_a_timestamp_or_a_status_is_still_refused);
    RUN_TEST(test_ble_hostile_packets);
    RUN_TEST(test_ble_sysex_spanning_packets);
    RUN_TEST(test_ble_encode_round_trip);
    RUN_TEST(test_ble_data_straight_after_the_header_is_refused);
    RUN_TEST(test_ble_running_status_ends_with_the_packet);
    RUN_TEST(test_ble_running_status_after_realtime_with_a_timestamp_is_played);
    RUN_TEST(test_ble_running_status_runs_on_through_a_realtime_message);
    RUN_TEST(test_ble_data_after_realtime_with_no_running_status_is_refused);
    RUN_TEST(test_ble_running_status_after_system_common_with_a_timestamp_is_played);
    RUN_TEST(test_ble_running_status_after_system_common_without_a_timestamp_is_refused);
    RUN_TEST(test_ble_sysex_continuation_with_realtime_inside);
    RUN_TEST(test_ble_sysex_end_followed_by_a_high_timestamp_ends_the_sysex);
    RUN_TEST(test_realtime_inside_a_channel_message_is_refused_over_bluetooth_but_not_on_the_jack);
    RUN_TEST(test_ble_another_status_inside_a_sysex_ends_it);
    RUN_TEST(test_ble_notes_after_a_cut_sysex_write_are_played);
    RUN_TEST(test_ble_running_status_survives_a_sysex_closed_in_the_packet);
    RUN_TEST(test_ble_a_packet_ending_inside_a_message_counts_once);
    RUN_TEST(test_ble_a_sysex_left_open_does_not_swallow_a_later_note);
    RUN_TEST(test_the_jack_keeps_midi_1_running_status);
    RUN_TEST(test_ble_parser_matches_the_reference_on_every_short_packet);
    RUN_TEST(test_ble_parser_matches_the_reference_on_random_packets);
    RUN_TEST(test_ble_parser_matches_the_reference_on_conforming_packets);
    return UNITY_END();
}
