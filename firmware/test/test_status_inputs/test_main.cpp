// the status message lists ble_midi while a trusted Bluetooth host is on an encrypted link and only then.
// test_publish keeps its own golden check of the encoder. This suite drives the Bluetooth link through its
// life and encodes the status from link.active() at every step, which is what the main loop does with
// setBleMidiActive(ble.active()). That one line in src/main.cpp runs only on the board
#include <stdio.h>
#include <string.h>
#include <unity.h>

#include <string>

#include "../support/fakes.h"
#include "blemidi.h"
#include "publish.h"

using namespace melophos;

void setUp() {}
void tearDown() {}

static const char kBle[] = "\"ble_midi\"";

// the status line of test/data/mqtt_golden.txt: a hub with USB, Bluetooth and the jack active
static std::string goldenStatus() {
    FILE *f = fopen("test/data/mqtt_golden.txt", "rb");
    TEST_ASSERT_NOT_NULL_MESSAGE(f, "test/data/mqtt_golden.txt");
    char line[4096];
    const std::string want = "status\t";
    while (fgets(line, sizeof line, f)) {
        std::string l = line;
        while (!l.empty() && (l.back() == '\n' || l.back() == '\r')) {
            l.pop_back();
        }
        if (l.compare(0, want.size(), want) == 0) {
            fclose(f);
            return l.substr(want.size());
        }
    }
    fclose(f);
    TEST_FAIL_MESSAGE("golden status line missing");
    return "";
}

// the golden status with ble_midi taken out of the inputs list: derived from the golden line, not typed out a
// second time, so the two can never drift apart
static std::string withoutBle(const std::string &line) {
    size_t at = line.find(kBle);
    TEST_ASSERT_TRUE_MESSAGE(at != std::string::npos, "the golden status must list ble_midi");
    TEST_ASSERT_TRUE_MESSAGE(line.find(kBle, at + 1) == std::string::npos, "the golden status lists ble_midi once");
    const size_t n = sizeof kBle - 1;
    std::string out = line;
    if (at + n < out.size() && out[at + n] == ',') {
        out.erase(at, n + 1);  // "ble_midi", in the middle or at the front
    } else if (at > 0 && out[at - 1] == ',') {
        out.erase(at - 1, n + 1);  // ,"ble_midi" at the end
    } else {
        out.erase(at, n);  // the only input
    }
    return out;
}

// the status the hub sends: every other field as in the golden line, Bluetooth as given
static std::string encode(bool bleMidi) {
    StatusInfo info{"0.1.0", "piano-88", true, bleMidi, true, false, 12};
    StringSink sink;
    TEST_ASSERT_TRUE(encodeStatus(7, 3, info, sink));
    return sink.text;
}

static PeerAddr addr(uint8_t last) {
    PeerAddr a;
    a.bytes[0] = 0xC0;
    a.bytes[5] = last;
    return a;
}

void test_ble_midi_is_listed_while_a_host_is_active() {
    TEST_ASSERT_EQUAL_STRING(goldenStatus().c_str(), encode(true).c_str());
}

void test_ble_midi_is_left_out_with_no_host() {
    const std::string golden = goldenStatus();
    const std::string without = withoutBle(golden);
    TEST_ASSERT_EQUAL(golden.size() - strlen("\"ble_midi\","), without.size());  // one name and one comma, no more
    TEST_ASSERT_TRUE(without.find("ble_midi") == std::string::npos);
    TEST_ASSERT_EQUAL_STRING(without.c_str(), encode(false).c_str());
}

// waiting, accepted, encrypted, gone, back again, a lost disconnect: the status follows the link at every step
void test_the_status_follows_a_bluetooth_host_through_its_life() {
    const std::string with = goldenStatus();
    const std::string without = withoutBle(with);
    FakeBlePort port;
    GuideSet guides;
    BleMidiLink link(port, guides);
    auto status = [&]() { return encode(link.active()); };
    TEST_ASSERT_EQUAL_STRING(without.c_str(), status().c_str());  // nobody yet
    link.openPairing(0);
    TEST_ASSERT_TRUE(link.onPeerConnect(4, addr(1), 1) == BleMidiLink::Peer::Waiting);
    TEST_ASSERT_EQUAL_STRING(without.c_str(), status().c_str());  // waiting for the owner
    TEST_ASSERT_TRUE(link.acceptWaiting());
    TEST_ASSERT_EQUAL_STRING(without.c_str(), status().c_str());  // accepted but not encrypted yet
    link.onPeerEncrypted(4);
    TEST_ASSERT_EQUAL_STRING(with.c_str(), status().c_str());  // accepted and encrypted
    link.onPeerDisconnect(4);
    TEST_ASSERT_EQUAL_STRING(without.c_str(), status().c_str());  // gone
    TEST_ASSERT_TRUE(link.onPeerConnect(5, addr(1), 100) == BleMidiLink::Peer::Trusted);
    TEST_ASSERT_EQUAL_STRING(without.c_str(), status().c_str());  // back, not encrypted yet
    link.onPeerEncrypted(5);
    TEST_ASSERT_EQUAL_STRING(with.c_str(), status().c_str());
    // a stranger waiting beside the host changes nothing. Nor does its leaving
    link.openPairing(200);
    TEST_ASSERT_TRUE(link.onPeerConnect(6, addr(2), 201) == BleMidiLink::Peer::Waiting);
    link.onPeerEncrypted(6);
    TEST_ASSERT_EQUAL_STRING(with.c_str(), status().c_str());
    link.onPeerDisconnect(6);
    TEST_ASSERT_EQUAL_STRING(with.c_str(), status().c_str());
    // the host's disconnect is lost on the way: ble_midi stays until the loop asks the stack
    port.gone.push_back(5);
    TEST_ASSERT_EQUAL_STRING(with.c_str(), status().c_str());
    link.checkLinks();
    TEST_ASSERT_EQUAL_STRING(without.c_str(), status().c_str());
}

// the usual order on a real host: it pairs while it waits, then the owner accepts it. And when a newly
// accepted device replaces the host, ble_midi stays listed for the new one
void test_a_device_paired_while_waiting_is_listed_once_accepted_and_a_replacement_keeps_it() {
    const std::string with = goldenStatus();
    const std::string without = withoutBle(with);
    FakeBlePort port;
    GuideSet guides;
    BleMidiLink link(port, guides);
    auto status = [&]() { return encode(link.active()); };
    link.openPairing(0);
    TEST_ASSERT_TRUE(link.onPeerConnect(1, addr(1), 1) == BleMidiLink::Peer::Waiting);
    link.onPeerEncrypted(1);
    TEST_ASSERT_EQUAL_STRING(without.c_str(), status().c_str());  // paired but not yet accepted
    TEST_ASSERT_TRUE(link.acceptWaiting());
    TEST_ASSERT_EQUAL_STRING(with.c_str(), status().c_str());
    link.openPairing(100);
    TEST_ASSERT_TRUE(link.onPeerConnect(2, addr(2), 101) == BleMidiLink::Peer::Waiting);
    link.onPeerEncrypted(2);
    TEST_ASSERT_TRUE(link.acceptWaiting());
    TEST_ASSERT_EQUAL(1, (int)port.ended.size());  // the first host's link is ended
    TEST_ASSERT_EQUAL_STRING(with.c_str(), status().c_str());
    link.onPeerDisconnect(1);  // its disconnect arrives later and changes nothing
    TEST_ASSERT_EQUAL_STRING(with.c_str(), status().c_str());
    link.onPeerDisconnect(2);
    TEST_ASSERT_EQUAL_STRING(without.c_str(), status().c_str());
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_ble_midi_is_listed_while_a_host_is_active);
    RUN_TEST(test_ble_midi_is_left_out_with_no_host);
    RUN_TEST(test_the_status_follows_a_bluetooth_host_through_its_life);
    RUN_TEST(test_a_device_paired_while_waiting_is_listed_once_accepted_and_a_replacement_keeps_it);
    return UNITY_END();
}
