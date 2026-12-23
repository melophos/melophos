// the DDP sender byte for byte against the specification (http://www.3waylabs.com/ddp/) and the room light
// colours against the vectors the server's WLED integration is checked with. WledReceiver below follows the
// DDP receiver of WLED v16.0.1 (wled00/e131.cpp, handleDDPPacket) as far as the sender depends on it. It is a
// model read from that source: no real controller has been tried.
#include <unity.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <atomic>
#include <string>
#include <thread>
#include <vector>

#include "ddp.h"
#include "profile.h"

using namespace melophos;

namespace {

struct FakePort : public DatagramPort {
    std::vector<std::vector<uint8_t>> sent;
    int failAt = -1;  // the send made when this many packets have gone out fails, once
    bool send(const uint8_t *data, size_t length) override {
        if ((int)sent.size() == failAt) {
            failAt = -1;
            return false;
        }
        sent.emplace_back(data, data + length);
        return true;
    }
};

// every packet is drawn into the buffer, the buffer is shown on push (or on every packet until the first push)
// and with "Skip out-of-sequence packets" on a packet is dropped when its sequence number is one of the four
// before the last one shown
struct WledReceiver : public FakePort {
    bool skipOutOfSequence = false;
    bool seenPush = false;
    int lastShown = 0;
    std::vector<uint8_t> buffer, shown;
    explicit WledReceiver(size_t lights) : buffer(lights * 3, 0), shown(lights * 3, 0) {}
    bool send(const uint8_t *data, size_t length) override {
        if (!FakePort::send(data, length)) {
            return false;
        }
        int sn = data[1] & 0x0F;
        if (skipOutOfSequence && lastShown && sn) {
            bool late = lastShown > 5 ? (sn > lastShown - 5 && sn < lastShown) : (sn > 10 + lastShown || sn < lastShown);
            if (late) {
                return true;  // the sender cannot tell: UDP has no answer
            }
        }
        size_t offset = ((size_t)data[4] << 24) | ((size_t)data[5] << 16) | ((size_t)data[6] << 8) | data[7];
        size_t len = ((size_t)data[8] << 8) | data[9];
        for (size_t i = 0; i < len && 10 + i < length && offset + i < buffer.size(); i++) {
            buffer[offset + i] = data[10 + i];
        }
        bool push = (data[0] & 0x01) != 0;
        seenPush = seenPush || push;
        if (!seenPush || push) {
            shown = buffer;
            if (sn) {
                lastShown = sn;
            }
        }
        return true;
    }
};

struct CountingPort : public DatagramPort {
    uint32_t sends = 0;
    bool send(const uint8_t *, size_t) override {
        sends++;
        return true;
    }
};

uint32_t offsetOf(const std::vector<uint8_t> &p) {
    return ((uint32_t)p[4] << 24) | ((uint32_t)p[5] << 16) | ((uint32_t)p[6] << 8) | p[7];
}

size_t lengthOf(const std::vector<uint8_t> &p) { return ((size_t)p[8] << 8) | p[9]; }

std::vector<uint8_t> pattern(size_t bytes, unsigned mul, unsigned add) {
    std::vector<uint8_t> v(bytes);
    for (size_t i = 0; i < bytes; i++) {
        v[i] = (uint8_t)(i * mul + (i >> 8) + add);  // not periodic over a packet, so a wrong slice shows
    }
    return v;
}

}  // namespace

void setUp() {}
void tearDown() {}

void test_one_packet_is_byte_exact() {
    const uint8_t data[6] = {0xff, 0x00, 0x00, 0x00, 0x80, 0xff};
    uint8_t out[32];
    memset(out, 0xee, sizeof out);
    size_t n = ddpEncode(out, sizeof out, 3, 0x01020304u, data, sizeof data, true);
    const uint8_t want[16] = {
        0x41,                    // version 1 (01xxxxxx) with push (bit 0)
        0x03,                    // sequence 3 in the low nibble
        0x0B,                    // standard type, RGB (001), 8 bits a channel (011)
        0x01,                    // the default output device
        0x01, 0x02, 0x03, 0x04,  // offset, most significant byte first
        0x00, 0x06,              // length 6, most significant byte first
        0xff, 0x00, 0x00, 0x00, 0x80, 0xff,
    };
    TEST_ASSERT_EQUAL_UINT(16, n);
    TEST_ASSERT_EQUAL_HEX8_ARRAY(want, out, 16);
    TEST_ASSERT_EQUAL_HEX8(0xee, out[16]);  // nothing written past the packet
}

void test_flags_without_push_and_a_long_length() {
    std::vector<uint8_t> data(ddp::kMaxData, 0x11);
    uint8_t out[ddp::kMaxPacket];
    size_t n = ddpEncode(out, sizeof out, 15, 0, data.data(), data.size(), false);
    TEST_ASSERT_EQUAL_UINT(1450, n);
    TEST_ASSERT_EQUAL_HEX8(0x40, out[0]);
    TEST_ASSERT_EQUAL_HEX8(0x0F, out[1]);
    TEST_ASSERT_EQUAL_HEX8(0x05, out[8]);  // 1440 is 0x05A0
    TEST_ASSERT_EQUAL_HEX8(0xA0, out[9]);
}

void test_a_push_with_no_data_is_ten_bytes() {
    uint8_t out[10];
    TEST_ASSERT_EQUAL_UINT(10, ddpEncode(out, sizeof out, 0, 0, nullptr, 0, true));
    const uint8_t want[10] = {0x41, 0x00, 0x0B, 0x01, 0, 0, 0, 0, 0, 0};
    TEST_ASSERT_EQUAL_HEX8_ARRAY(want, out, 10);
}

void test_out_of_range_arguments_write_nothing() {
    static uint8_t data[ddp::kMaxData + 1];
    uint8_t out[ddp::kMaxPacket + 8];
    struct Case {
        size_t cap;
        uint8_t sequence;
        uint32_t offset;
        const uint8_t *data;
        size_t length;
    };
    const Case refused[] = {
        {sizeof out, 16, 0, data, 3},                 // the sequence is four bits
        {sizeof out, 1, 0, data, ddp::kMaxData + 1},  // more than a packet holds
        {12, 1, 0, data, 3},                          // 13 bytes needed
        {sizeof out, 1, 0xFFFFFFFEu, data, 3},        // the last byte would be past 2^32 - 1
        {sizeof out, 1, 0, nullptr, 3},               // no data
    };
    for (const Case &c : refused) {
        memset(out, 0xA5, sizeof out);
        TEST_ASSERT_EQUAL_UINT(0, ddpEncode(out, c.cap, c.sequence, c.offset, c.data, c.length, false));
        for (size_t i = 0; i < sizeof out; i++) {
            TEST_ASSERT_EQUAL_HEX8_MESSAGE(0xA5, out[i], "a refusal leaves the buffer untouched");
        }
    }
    TEST_ASSERT_EQUAL_UINT(0, ddpEncode(nullptr, 64, 1, 0, data, 3, false));
    TEST_ASSERT_EQUAL_UINT(13, ddpEncode(out, 13, 1, 0, data, 3, false));  // an exact fit
}

void test_data_may_end_on_the_last_byte_a_32_bit_offset_names() {
    // offset plus length may be exactly 2^32: the last byte is then 2^32 - 1
    const uint8_t data[3] = {7, 8, 9};
    uint8_t out[16];
    TEST_ASSERT_EQUAL_UINT(13, ddpEncode(out, sizeof out, 1, 0xFFFFFFFDu, data, 3, false));
    const uint8_t offset[4] = {0xFF, 0xFF, 0xFF, 0xFD};
    TEST_ASSERT_EQUAL_HEX8_ARRAY(offset, out + 4, 4);
    TEST_ASSERT_EQUAL_UINT(13, ddpEncode(out, sizeof out, 1, 0xFFFFFFFCu, data, 3, false));
    TEST_ASSERT_EQUAL_UINT(0, ddpEncode(out, sizeof out, 1, 0xFFFFFFFEu, data, 3, false));
    TEST_ASSERT_EQUAL_UINT(0, ddpEncode(out, sizeof out, 1, 0xFFFFFFFFu, data, 3, false));
}

void test_the_sender_is_off_by_default() {
    FakePort port;
    DdpSender s(port);
    uint8_t rgb[3] = {1, 2, 3};
    TEST_ASSERT_FALSE(s.enabled());
    TEST_ASSERT_FALSE(s.sendFrame(rgb, 3));
    TEST_ASSERT_EQUAL_UINT(0, port.sent.size());
}

void test_a_frame_is_split_into_whole_pixel_packets_with_push_on_the_last() {
    FakePort port;
    DdpSender s(port);
    s.setEnabled(true);
    const size_t lights = 1000;  // 3000 bytes: 1440, 1440 and 120
    std::vector<uint8_t> frame(lights * 3);
    for (size_t i = 0; i < frame.size(); i++) {
        frame[i] = (uint8_t)(i * 7);
    }
    TEST_ASSERT_TRUE(s.sendFrame(frame.data(), frame.size()));
    TEST_ASSERT_EQUAL_UINT(3, port.sent.size());
    size_t expectLen[3] = {1440, 1440, 120};
    std::vector<uint8_t> rebuilt;
    for (size_t i = 0; i < 3; i++) {
        const std::vector<uint8_t> &p = port.sent[i];
        TEST_ASSERT_EQUAL_UINT(10 + expectLen[i], p.size());
        TEST_ASSERT_TRUE(p.size() <= 1472);  // never fragmented over a 1500 byte link
        TEST_ASSERT_EQUAL_HEX8(i == 2 ? 0x41 : 0x40, p[0]);
        TEST_ASSERT_EQUAL_UINT8(i + 1, p[1]);
        TEST_ASSERT_EQUAL_HEX8(0x0B, p[2]);
        TEST_ASSERT_EQUAL_HEX8(0x01, p[3]);
        TEST_ASSERT_EQUAL_UINT32(i * 1440, offsetOf(p));
        TEST_ASSERT_EQUAL_UINT(expectLen[i], lengthOf(p));
        TEST_ASSERT_EQUAL_UINT(0, offsetOf(p) % 3);
        rebuilt.insert(rebuilt.end(), p.begin() + 10, p.end());
    }
    TEST_ASSERT_EQUAL_HEX8_ARRAY(frame.data(), rebuilt.data(), frame.size());
}

void test_481_lights_are_two_packets_with_push_on_the_second() {
    // one light past a packet: the split sits exactly at 1440 bytes
    FakePort port;
    DdpSender s(port);
    s.setEnabled(true);
    std::vector<uint8_t> frame = pattern(481 * 3, 11, 0);
    TEST_ASSERT_TRUE(s.sendFrame(frame.data(), frame.size()));
    TEST_ASSERT_EQUAL_UINT(2, port.sent.size());
    const std::vector<uint8_t> &a = port.sent[0];
    const std::vector<uint8_t> &b = port.sent[1];
    TEST_ASSERT_EQUAL_HEX8(0x40, a[0]);
    TEST_ASSERT_EQUAL_UINT32(0, offsetOf(a));
    TEST_ASSERT_EQUAL_UINT(1440, lengthOf(a));
    TEST_ASSERT_EQUAL_UINT(1450, a.size());
    TEST_ASSERT_EQUAL_HEX8_ARRAY(frame.data(), a.data() + 10, 1440);
    TEST_ASSERT_EQUAL_HEX8(0x41, b[0]);
    TEST_ASSERT_EQUAL_UINT32(1440, offsetOf(b));
    TEST_ASSERT_EQUAL_UINT(3, lengthOf(b));
    TEST_ASSERT_EQUAL_UINT(13, b.size());
    TEST_ASSERT_EQUAL_HEX8_ARRAY(frame.data() + 1440, b.data() + 10, 3);
}

void test_a_frame_of_exactly_one_packet_and_an_empty_frame() {
    FakePort port;
    DdpSender s(port);
    s.setEnabled(true);
    std::vector<uint8_t> frame(ddp::kMaxData, 9);
    TEST_ASSERT_TRUE(s.sendFrame(frame.data(), frame.size()));
    TEST_ASSERT_EQUAL_UINT(1, port.sent.size());
    TEST_ASSERT_EQUAL_HEX8(0x41, port.sent[0][0]);
    // an empty frame is a push alone: the controller shows what it holds
    TEST_ASSERT_TRUE(s.sendFrame(nullptr, 0));
    TEST_ASSERT_EQUAL_UINT(2, port.sent.size());
    TEST_ASSERT_EQUAL_UINT(10, port.sent[1].size());
    TEST_ASSERT_EQUAL_HEX8(0x41, port.sent[1][0]);
}

void test_the_sequence_runs_1_to_15_and_skips_0() {
    FakePort port;
    DdpSender s(port);
    s.setEnabled(true);
    uint8_t rgb[3] = {0, 0, 0};
    for (int i = 0; i < 40; i++) {
        TEST_ASSERT_TRUE(s.sendFrame(rgb, 3));
    }
    for (size_t i = 0; i < port.sent.size(); i++) {
        TEST_ASSERT_EQUAL_UINT8(i % 15 + 1, port.sent[i][1]);
        TEST_ASSERT_EQUAL_HEX8(0, port.sent[i][1] & 0xF0);
    }
}

void test_frames_that_are_not_whole_pixels_or_too_long_are_refused() {
    FakePort port;
    DdpSender s(port);
    s.setEnabled(true);
    std::vector<uint8_t> frame(ddp::kMaxFrameBytes + 3, 1);
    TEST_ASSERT_FALSE(s.sendFrame(frame.data(), 4));
    TEST_ASSERT_FALSE(s.sendFrame(frame.data(), frame.size()));
    TEST_ASSERT_FALSE(s.sendFrame(nullptr, 3));
    TEST_ASSERT_EQUAL_UINT(0, port.sent.size());
    TEST_ASSERT_EQUAL_UINT8(0, s.lastSequence());  // a refused frame uses no sequence numbers
}

void test_the_longest_frame_is_nine_packets_byte_for_byte() {
    // 4096 lights are 12288 bytes: eight packets of 1440 and one of 768
    FakePort port;
    DdpSender s(port);
    s.setEnabled(true);
    std::vector<uint8_t> frame = pattern(ddp::kMaxFrameBytes, 13, 5);
    TEST_ASSERT_TRUE(s.sendFrame(frame.data(), frame.size()));
    TEST_ASSERT_EQUAL_UINT(9, port.sent.size());
    for (size_t i = 0; i < 9; i++) {
        const std::vector<uint8_t> &p = port.sent[i];
        size_t want = i < 8 ? 1440 : 768;
        TEST_ASSERT_EQUAL_HEX8(i == 8 ? 0x41 : 0x40, p[0]);
        TEST_ASSERT_EQUAL_UINT8(i + 1, p[1]);
        TEST_ASSERT_EQUAL_HEX8(0x0B, p[2]);
        TEST_ASSERT_EQUAL_HEX8(0x01, p[3]);
        TEST_ASSERT_EQUAL_UINT32(i * 1440, offsetOf(p));
        TEST_ASSERT_EQUAL_UINT(want, lengthOf(p));
        TEST_ASSERT_EQUAL_UINT(10 + want, p.size());
        TEST_ASSERT_EQUAL_HEX8_ARRAY(frame.data() + i * 1440, p.data() + 10, want);
    }
    TEST_ASSERT_EQUAL_UINT8(9, s.lastSequence());
}

void test_a_failed_send_stops_the_frame() {
    FakePort port;
    port.failAt = 1;
    DdpSender s(port);
    s.setEnabled(true);
    std::vector<uint8_t> frame(3000, 2);
    TEST_ASSERT_FALSE(s.sendFrame(frame.data(), frame.size()));
    TEST_ASSERT_EQUAL_UINT(1, port.sent.size());  // the push packet never goes out, so nothing half-new is shown
    TEST_ASSERT_EQUAL_HEX8(0x40, port.sent[0][0]);
}

void test_an_abandoned_frame_gives_back_its_sequence_numbers() {
    FakePort port;
    DdpSender s(port);
    s.setEnabled(true);
    std::vector<uint8_t> frame(3000, 4);  // three packets
    TEST_ASSERT_TRUE(s.sendFrame(frame.data(), frame.size()));  // 1, 2 and 3 with push on 3
    port.failAt = 4;                                             // the next frame's first packet (4) goes out, its second fails
    TEST_ASSERT_FALSE(s.sendFrame(frame.data(), frame.size()));
    // the one packet that went out keeps its number: the next frame's first packet would otherwise repeat it,
    // header and all, straight after it and a receiver may drop that as a duplicate
    TEST_ASSERT_EQUAL_UINT8(4, s.lastSequence());
    TEST_ASSERT_TRUE(s.sendFrame(frame.data(), frame.size()));
    TEST_ASSERT_EQUAL_UINT(7, port.sent.size());
    TEST_ASSERT_EQUAL_UINT8(4, port.sent[3][1]);  // the abandoned frame's one packet
    TEST_ASSERT_EQUAL_UINT8(5, port.sent[4][1]);  // the next frame starts from the number after it
    TEST_ASSERT_EQUAL_UINT8(6, port.sent[5][1]);
    TEST_ASSERT_EQUAL_UINT8(7, port.sent[6][1]);
    TEST_ASSERT_EQUAL_HEX8(0x41, port.sent[6][0]);
    // two packets out before the third failed: both numbers go back, as no packet would follow its twin
    port.failAt = 9;
    TEST_ASSERT_FALSE(s.sendFrame(frame.data(), frame.size()));  // 8 and 9 go out, the third fails
    TEST_ASSERT_EQUAL_UINT8(7, s.lastSequence());
}

void test_a_receiver_that_skips_late_packets_shows_the_frame_after_an_abandoned_one() {
    const size_t lights = 4096;  // nine packets, the longest frame
    std::vector<uint8_t> first = pattern(lights * 3, 1, 0);
    std::vector<uint8_t> lost = pattern(lights * 3, 3, 1);
    std::vector<uint8_t> next = pattern(lights * 3, 5, 2);
    uint8_t dot[3] = {9, 9, 9};
    // from every last pushed number, with each packet of a frame in turn as the one that fails
    for (int warm = 0; warm < 15; warm++) {
        for (int failing = 0; failing < 9; failing++) {
            WledReceiver wled(lights);
            wled.skipOutOfSequence = true;
            DdpSender s(wled);
            s.setEnabled(true);
            for (int i = 0; i < warm; i++) {
                TEST_ASSERT_TRUE(s.sendFrame(dot, sizeof dot));
            }
            TEST_ASSERT_TRUE(s.sendFrame(first.data(), first.size()));
            TEST_ASSERT_EQUAL_HEX8_ARRAY(first.data(), wled.shown.data(), first.size());
            wled.failAt = (int)wled.sent.size() + failing;
            TEST_ASSERT_FALSE(s.sendFrame(lost.data(), lost.size()));
            TEST_ASSERT_EQUAL_HEX8_ARRAY_MESSAGE(first.data(), wled.shown.data(), first.size(), "nothing of the failed frame is shown");
            TEST_ASSERT_TRUE(s.sendFrame(next.data(), next.size()));
            TEST_ASSERT_EQUAL_HEX8_ARRAY_MESSAGE(next.data(), wled.shown.data(), next.size(), "the frame after the failed one is shown whole");
        }
    }
}

void test_the_sender_can_be_turned_off_from_another_thread() {
    // the board's network task turns the sender on and off while the render loop sends. A plain bool would be a
    // data race, which native-tsan reports. The loop sends 2000 frames before it first reads done and the toggling
    // waits for nothing, so nothing orders those sends with the toggling: tsan sees a plain bool on every run,
    // however the two threads are scheduled. Waiting on done first, a loop that starts late sees the toggling as
    // finished and is ordered after all of it
    CountingPort port;
    DdpSender s(port);
    std::atomic<bool> done{false};
    std::thread toggler([&] {
        for (int i = 0; i < 2000; i++) {
            s.setEnabled(i % 2 == 0);
        }
        s.setEnabled(false);
        done = true;
    });
    uint8_t rgb[6] = {1, 2, 3, 4, 5, 6};
    for (int i = 0; i < 2000 || !done; i++) {
        s.sendFrame(rgb, sizeof rgb);
    }
    toggler.join();
    TEST_ASSERT_FALSE(s.enabled());
    uint32_t before = port.sends;
    TEST_ASSERT_FALSE(s.sendFrame(rgb, sizeof rgb));
    TEST_ASSERT_EQUAL_UINT32(before, port.sends);
}

namespace {

// a sender that is on with a refresher in front of it. The tests are the clock: each call gets the millisecond
// count the board's millis() would give at that moment
struct Held {
    FakePort port;
    DdpSender sender{port};
    DdpRefresher lights{sender};
    Held() { sender.setEnabled(true); }
};

const uint8_t *dataOf(const std::vector<uint8_t> &p) { return p.data() + ddp::kHeaderBytes; }

}  // namespace

void test_a_held_frame_goes_out_again_every_second_while_it_is_unchanged() {
    Held h;
    uint8_t frame[30] = {0};
    frame[29] = 1;  // only the last channel of the last light is on: the frame still counts as lit
    const uint32_t start = 5000;
    TEST_ASSERT_TRUE(h.lights.show(frame, sizeof frame, start));
    std::vector<uint32_t> at{start};
    for (uint32_t t = start + 10; t <= start + 10000; t += 10) {  // a render loop at 100 passes a second
        if (h.lights.tick(t)) {
            at.push_back(t);
        }
    }
    TEST_ASSERT_EQUAL_UINT(11, at.size());  // the frame, then again every second for 10 s
    for (size_t i = 1; i < at.size(); i++) {
        TEST_ASSERT_EQUAL_UINT32(DdpRefresher::kRefreshMs, at[i] - at[i - 1]);
    }
    TEST_ASSERT_EQUAL_UINT(11, h.port.sent.size());
    for (const auto &p : h.port.sent) {
        TEST_ASSERT_EQUAL_UINT(ddp::kHeaderBytes + sizeof frame, p.size());
        TEST_ASSERT_EQUAL_HEX8_ARRAY(frame, dataOf(p), sizeof frame);
    }
}

void test_a_cleared_frame_goes_out_once() {
    Held h;
    uint8_t frame[30];
    fillNoteFrame(frame, 10, 60, 100);
    TEST_ASSERT_TRUE(h.lights.show(frame, sizeof frame, 0));
    TEST_ASSERT_TRUE(h.lights.tick(1000));
    fillNoteFrame(frame, 10, 60, 0);  // the note ends
    TEST_ASSERT_TRUE(h.lights.show(frame, sizeof frame, 1500));
    for (uint32_t t = 1510; t <= 30000; t += 10) {
        TEST_ASSERT_FALSE(h.lights.tick(t));
    }
    TEST_ASSERT_EQUAL_UINT(3, h.port.sent.size());
    const uint8_t dark[30] = {0};
    TEST_ASSERT_EQUAL_HEX8_ARRAY(dark, dataOf(h.port.sent[2]), sizeof dark);
}

void test_a_refresh_takes_new_sequence_numbers_like_a_fresh_frame() {
    // 481 lights are two packets, so a held frame runs through the numbers and wraps from 15 to 1 inside a
    // refresh. With "Skip out-of-sequence packets" on, a refresh that reused the numbers before it would be
    // dropped as late
    WledReceiver wled(481);
    wled.skipOutOfSequence = true;
    DdpSender s(wled);
    s.setEnabled(true);
    DdpRefresher lights(s);
    FakePort freshPort;
    DdpSender fresh(freshPort);  // the same frame sent anew every second, to compare with
    fresh.setEnabled(true);
    std::vector<uint8_t> frame = pattern(481 * 3, 5, 3);
    TEST_ASSERT_TRUE(lights.show(frame.data(), frame.size(), 0));
    TEST_ASSERT_TRUE(fresh.sendFrame(frame.data(), frame.size()));
    for (uint32_t second = 1; second <= 20; second++) {
        TEST_ASSERT_TRUE(lights.tick(second * 1000));
        TEST_ASSERT_TRUE(fresh.sendFrame(frame.data(), frame.size()));
        TEST_ASSERT_EQUAL_INT(s.lastSequence(), wled.lastShown);  // shown, not dropped as late
    }
    TEST_ASSERT_EQUAL_UINT(42, wled.sent.size());
    TEST_ASSERT_EQUAL_UINT(42, freshPort.sent.size());
    for (size_t i = 0; i < wled.sent.size(); i++) {
        TEST_ASSERT_EQUAL_UINT8(i % 15 + 1, wled.sent[i][1]);  // 1 to 15, then 1 again, never 0
        TEST_ASSERT_EQUAL_UINT(freshPort.sent[i].size(), wled.sent[i].size());
        TEST_ASSERT_EQUAL_HEX8_ARRAY(freshPort.sent[i].data(), wled.sent[i].data(), wled.sent[i].size());
    }
    TEST_ASSERT_EQUAL_HEX8_ARRAY(frame.data(), wled.shown.data(), frame.size());
}

void test_the_refresh_stops_while_the_sender_is_off_and_resumes_when_it_is_on() {
    Held h;
    std::vector<uint8_t> lit = pattern(30, 3, 9);
    TEST_ASSERT_TRUE(h.lights.show(lit.data(), lit.size(), 100));
    h.sender.setEnabled(false);
    for (uint32_t t = 110; t <= 10000; t += 10) {
        TEST_ASSERT_FALSE(h.lights.tick(t));
    }
    TEST_ASSERT_EQUAL_UINT(1, h.port.sent.size());
    h.sender.setEnabled(true);
    TEST_ASSERT_TRUE(h.lights.tick(10010));  // at once: the held frame is still the one the loop last showed
    TEST_ASSERT_FALSE(h.lights.tick(10020));
    TEST_ASSERT_TRUE(h.lights.tick(11010));
    // a lit frame shown while the sender is off goes out at the first tick after it is turned on
    h.sender.setEnabled(false);
    std::vector<uint8_t> other = pattern(30, 11, 2);
    TEST_ASSERT_FALSE(h.lights.show(other.data(), other.size(), 12000));
    TEST_ASSERT_FALSE(h.lights.tick(12010));
    h.sender.setEnabled(true);
    TEST_ASSERT_TRUE(h.lights.tick(12020));
    TEST_ASSERT_EQUAL_HEX8_ARRAY(other.data(), dataOf(h.port.sent.back()), other.size());
    // a cleared frame shown while it is off is never sent: the controller leaves realtime mode by itself
    h.sender.setEnabled(false);
    const uint8_t dark[30] = {0};
    TEST_ASSERT_FALSE(h.lights.show(dark, sizeof dark, 13000));
    h.sender.setEnabled(true);
    for (uint32_t t = 13010; t <= 20000; t += 10) {
        TEST_ASSERT_FALSE(h.lights.tick(t));
    }
    TEST_ASSERT_EQUAL_UINT(4, h.port.sent.size());
}

void test_the_refresh_holds_across_the_millisecond_wrap() {
    Held h;
    std::vector<uint8_t> lit = pattern(6, 13, 5);
    const uint32_t start = 0xFFFFFF00u;  // 256 ms before the counter wraps to 0
    TEST_ASSERT_TRUE(h.lights.show(lit.data(), lit.size(), start));
    TEST_ASSERT_FALSE(h.lights.tick(0xFFFFFFFFu));
    TEST_ASSERT_FALSE(h.lights.tick(0u));  // 256 ms on, not a wait of 49 days
    TEST_ASSERT_FALSE(h.lights.tick(start + 999u));
    TEST_ASSERT_TRUE(h.lights.tick(start + 1000u));
    // held right across the wrap and ticked every 10 ms, every gap is still a second
    Held across;
    const uint32_t from = 0xFFFFF000u;  // 4 096 ms before the wrap
    TEST_ASSERT_TRUE(across.lights.show(lit.data(), lit.size(), from));
    uint32_t last = from;
    for (uint32_t step = 1; step <= 1000; step++) {
        uint32_t t = from + step * 10u;
        if (across.lights.tick(t)) {
            TEST_ASSERT_EQUAL_UINT32(1000u, t - last);
            last = t;
        }
    }
    TEST_ASSERT_EQUAL_UINT(11, across.port.sent.size());
}

void test_a_frame_the_sender_can_never_take_ends_the_hold() {
    Held h;
    std::vector<uint8_t> lit = pattern(9, 3, 1);
    TEST_ASSERT_TRUE(h.lights.show(lit.data(), lit.size(), 0));
    TEST_ASSERT_FALSE(h.lights.show(lit.data(), 8, 100));  // not whole lights
    TEST_ASSERT_FALSE(h.lights.tick(1100));
    TEST_ASSERT_FALSE(h.lights.tick(5000));
    TEST_ASSERT_TRUE(h.lights.show(lit.data(), lit.size(), 6000));
    std::vector<uint8_t> tooLong(ddp::kMaxFrameBytes + 3, 1);
    TEST_ASSERT_FALSE(h.lights.show(tooLong.data(), tooLong.size(), 6100));
    TEST_ASSERT_FALSE(h.lights.tick(7100));
    TEST_ASSERT_TRUE(h.lights.show(lit.data(), lit.size(), 8000));
    TEST_ASSERT_FALSE(h.lights.show(nullptr, 3, 8100));  // no frame at all
    TEST_ASSERT_FALSE(h.lights.tick(9100));
    TEST_ASSERT_EQUAL_UINT(3, h.port.sent.size());
}

void test_a_new_frame_goes_out_at_once_and_starts_the_second_again() {
    Held h;
    std::vector<uint8_t> a = pattern(30, 3, 1), b = pattern(30, 7, 2);
    TEST_ASSERT_TRUE(h.lights.show(a.data(), a.size(), 0));
    TEST_ASSERT_FALSE(h.lights.tick(600));
    TEST_ASSERT_TRUE(h.lights.show(b.data(), b.size(), 600));
    TEST_ASSERT_FALSE(h.lights.tick(1000));  // 400 ms after b went out
    TEST_ASSERT_FALSE(h.lights.tick(1599));
    TEST_ASSERT_TRUE(h.lights.tick(1600));
    TEST_ASSERT_EQUAL_UINT(3, h.port.sent.size());
    TEST_ASSERT_EQUAL_HEX8_ARRAY(b.data(), dataOf(h.port.sent[2]), b.size());
}

void test_the_held_frame_is_a_copy() {
    Held h;
    std::vector<uint8_t> buffer = pattern(30, 7, 7);
    const std::vector<uint8_t> shown = buffer;
    TEST_ASSERT_TRUE(h.lights.show(buffer.data(), buffer.size(), 0));
    std::fill(buffer.begin(), buffer.end(), 0x55);  // the loop starts its next frame in the same buffer
    TEST_ASSERT_TRUE(h.lights.tick(1000));
    TEST_ASSERT_EQUAL_HEX8_ARRAY(shown.data(), dataOf(h.port.sent[1]), shown.size());
}

void test_a_failed_refresh_is_tried_again_a_second_later_with_its_numbers_given_back() {
    Held h;
    std::vector<uint8_t> lit = pattern(30, 5, 5);
    TEST_ASSERT_TRUE(h.lights.show(lit.data(), lit.size(), 0));  // number 1
    h.port.failAt = 1;  // the refresh's packet fails
    TEST_ASSERT_FALSE(h.lights.tick(1000));
    TEST_ASSERT_FALSE(h.lights.tick(1500));  // not tried again on every pass
    TEST_ASSERT_TRUE(h.lights.tick(2000));
    TEST_ASSERT_EQUAL_UINT(2, h.port.sent.size());
    TEST_ASSERT_EQUAL_UINT8(2, h.port.sent[1][1]);  // the failed refresh gave its number back
}

void test_colours_and_brightness_match_the_shared_vectors() {
    FILE *f = fopen("test/data/wled_vectors.txt", "rb");
    TEST_ASSERT_NOT_NULL_MESSAGE(f, "test/data/wled_vectors.txt");
    char line[160];
    int pitchRows = 0, brightRows = 0;
    while (fgets(line, sizeof line, f)) {
        int a, b, c, d;
        if (sscanf(line, "pitch\t%d\t%d\t%d\t%d", &a, &b, &c, &d) == 4) {
            Rgb got = pitchClassColour((uint8_t)a);
            TEST_ASSERT_EQUAL_UINT8_MESSAGE(b, got.r, line);
            TEST_ASSERT_EQUAL_UINT8_MESSAGE(c, got.g, line);
            TEST_ASSERT_EQUAL_UINT8_MESSAGE(d, got.b, line);
            pitchRows++;
        } else if (sscanf(line, "bright\t%d\t%d", &a, &b) == 2) {
            TEST_ASSERT_EQUAL_UINT8_MESSAGE(b, velocityBrightness((uint8_t)a), line);
            brightRows++;
        }
    }
    fclose(f);
    TEST_ASSERT_EQUAL_INT(17, pitchRows);  // the 12 pitch classes and notes 21, 60, 61, 108 and 127
    TEST_ASSERT_EQUAL_INT(128, brightRows);
}

void test_scaling_rounds_to_the_nearest_step() {
    Rgb full{255, 127, 0};
    Rgb same = scaleColour(full, 255);
    TEST_ASSERT_EQUAL_UINT8(255, same.r);
    TEST_ASSERT_EQUAL_UINT8(127, same.g);
    Rgb half = scaleColour(full, 128);  // 255*128/255 = 128, 127*128/255 = 63.75
    TEST_ASSERT_EQUAL_UINT8(128, half.r);
    TEST_ASSERT_EQUAL_UINT8(64, half.g);
    TEST_ASSERT_EQUAL_UINT8(0, half.b);
    Rgb dim = scaleColour(full, 8);  // 8.0 and 3.98
    TEST_ASSERT_EQUAL_UINT8(8, dim.r);
    TEST_ASSERT_EQUAL_UINT8(4, dim.g);
    Rgb off = scaleColour(full, 0);
    TEST_ASSERT_EQUAL_UINT8(0, off.r);
}

void test_every_value_at_every_brightness_rounds_to_the_nearest_step_on_every_channel() {
    // the nearest step worked out a second way: c * b / 255 rounded is (2 * c * b + 255) / 510. There is never a
    // tie, since 255 is odd. Each channel gets every value, in a different order
    for (unsigned v = 0; v < 256; v++) {
        Rgb in{(uint8_t)v, (uint8_t)(255 - v), (uint8_t)(v ^ 0x5a)};
        for (unsigned b = 0; b < 256; b++) {
            Rgb out = scaleColour(in, (uint8_t)b);
            unsigned want[3] = {(2 * in.r * b + 255) / 510, (2 * in.g * b + 255) / 510, (2 * in.b * b + 255) / 510};
            unsigned got[3] = {out.r, out.g, out.b};
            for (int ch = 0; ch < 3; ch++) {
                if (got[ch] != want[ch]) {
                    char message[96];
                    snprintf(message, sizeof message, "channel %d, value %u, brightness %u: %u, not %u", ch,
                             (unsigned)(ch == 0 ? in.r : ch == 1 ? in.g : in.b), b, got[ch], want[ch]);
                    TEST_FAIL_MESSAGE(message);
                }
            }
        }
    }
}

void test_a_note_fills_the_frame_and_note_off_clears_it() {
    uint8_t rgb[3 * 4];
    fillNoteFrame(rgb, 4, 69, 100);  // A: 127 0 255 at brightness 200
    for (int i = 0; i < 4; i++) {
        TEST_ASSERT_EQUAL_UINT8(100, rgb[i * 3]);  // 127*200/255 = 99.6
        TEST_ASSERT_EQUAL_UINT8(0, rgb[i * 3 + 1]);
        TEST_ASSERT_EQUAL_UINT8(200, rgb[i * 3 + 2]);
    }
    fillNoteFrame(rgb, 4, 69, 0);
    for (int i = 0; i < 12; i++) {
        TEST_ASSERT_EQUAL_UINT8(0, rgb[i]);
    }
    fillNoteFrame(rgb, 1, 60, 1);  // the softest note is still lit: C at the floor brightness of 8
    TEST_ASSERT_EQUAL_UINT8(8, rgb[0]);
    TEST_ASSERT_EQUAL_UINT8(0, rgb[1]);
    TEST_ASSERT_EQUAL_UINT8(0, rgb[2]);
}

// the stream follows the active profile's room_lights.ddp and the controller address, both needed
void test_room_lights_run_only_when_the_profile_asks_and_a_controller_is_set() {
    FakePort port;
    DdpSender sender(port);
    const uint8_t frame[3] = {255, 0, 0};
    TEST_ASSERT_FALSE(followRoomLights(sender, true, false));  // the profile asks, no address yet
    TEST_ASSERT_FALSE(sender.sendFrame(frame, 3));
    TEST_ASSERT_FALSE(followRoomLights(sender, false, true));  // an address, the profile does not ask
    TEST_ASSERT_FALSE(sender.sendFrame(frame, 3));
    TEST_ASSERT_EQUAL(0, (int)port.sent.size());
    TEST_ASSERT_TRUE(followRoomLights(sender, true, true));
    TEST_ASSERT_TRUE(sender.sendFrame(frame, 3));
    TEST_ASSERT_EQUAL(1, (int)port.sent.size());
    // a switch to a profile without the setting stops the stream at once
    TEST_ASSERT_FALSE(followRoomLights(sender, false, true));
    TEST_ASSERT_FALSE(sender.sendFrame(frame, 3));
    TEST_ASSERT_EQUAL(1, (int)port.sent.size());
}

void test_a_profile_turns_the_stream_on_through_room_lights_ddp() {
    const char *keys = "{\"id\":\"lit\",\"name\":\"Lit room\",\"type\":\"keyboard\",\"notes\":{\"lowest\":36,\"highest\":96},"
                       "\"geometry\":{\"white_key_mm\":23.5},\"leds\":{\"layout\":\"per-key\"}";
    std::string on = std::string(keys) + ",\"room_lights\":{\"ddp\":true}}";
    std::string off = std::string(keys) + ",\"room_lights\":{\"ddp\":false}}";
    std::string absent = std::string(keys) + "}";
    Profile p;
    FakePort port;
    DdpSender sender(port);
    TEST_ASSERT_TRUE(parseProfile(on.c_str(), on.size(), p).ok);
    TEST_ASSERT_TRUE(followRoomLights(sender, p.roomLightsDdp, true));
    TEST_ASSERT_TRUE(parseProfile(off.c_str(), off.size(), p).ok);
    TEST_ASSERT_FALSE(followRoomLights(sender, p.roomLightsDdp, true));
    TEST_ASSERT_TRUE(parseProfile(absent.c_str(), absent.size(), p).ok);
    TEST_ASSERT_FALSE(followRoomLights(sender, p.roomLightsDdp, true));
    // the built-in piano-88 has no room lights
    TEST_ASSERT_FALSE(followRoomLights(sender, defaultProfile().roomLightsDdp, true));
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_one_packet_is_byte_exact);
    RUN_TEST(test_flags_without_push_and_a_long_length);
    RUN_TEST(test_a_push_with_no_data_is_ten_bytes);
    RUN_TEST(test_out_of_range_arguments_write_nothing);
    RUN_TEST(test_data_may_end_on_the_last_byte_a_32_bit_offset_names);
    RUN_TEST(test_the_sender_is_off_by_default);
    RUN_TEST(test_a_frame_is_split_into_whole_pixel_packets_with_push_on_the_last);
    RUN_TEST(test_481_lights_are_two_packets_with_push_on_the_second);
    RUN_TEST(test_a_frame_of_exactly_one_packet_and_an_empty_frame);
    RUN_TEST(test_the_sequence_runs_1_to_15_and_skips_0);
    RUN_TEST(test_frames_that_are_not_whole_pixels_or_too_long_are_refused);
    RUN_TEST(test_the_longest_frame_is_nine_packets_byte_for_byte);
    RUN_TEST(test_a_failed_send_stops_the_frame);
    RUN_TEST(test_an_abandoned_frame_gives_back_its_sequence_numbers);
    RUN_TEST(test_a_receiver_that_skips_late_packets_shows_the_frame_after_an_abandoned_one);
    RUN_TEST(test_the_sender_can_be_turned_off_from_another_thread);
    RUN_TEST(test_a_held_frame_goes_out_again_every_second_while_it_is_unchanged);
    RUN_TEST(test_a_cleared_frame_goes_out_once);
    RUN_TEST(test_a_refresh_takes_new_sequence_numbers_like_a_fresh_frame);
    RUN_TEST(test_the_refresh_stops_while_the_sender_is_off_and_resumes_when_it_is_on);
    RUN_TEST(test_the_refresh_holds_across_the_millisecond_wrap);
    RUN_TEST(test_a_frame_the_sender_can_never_take_ends_the_hold);
    RUN_TEST(test_a_new_frame_goes_out_at_once_and_starts_the_second_again);
    RUN_TEST(test_the_held_frame_is_a_copy);
    RUN_TEST(test_a_failed_refresh_is_tried_again_a_second_later_with_its_numbers_given_back);
    RUN_TEST(test_colours_and_brightness_match_the_shared_vectors);
    RUN_TEST(test_scaling_rounds_to_the_nearest_step);
    RUN_TEST(test_every_value_at_every_brightness_rounds_to_the_nearest_step_on_every_channel);
    RUN_TEST(test_a_note_fills_the_frame_and_note_off_clears_it);
    RUN_TEST(test_room_lights_run_only_when_the_profile_asks_and_a_controller_is_set);
    RUN_TEST(test_a_profile_turns_the_stream_on_through_room_lights_ddp);
    return UNITY_END();
}
