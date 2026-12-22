// how the pairing state machine and the network task treat a device reply the hub cannot read in full, an answer
// other than 200 and a server_time the hub cannot use. The fakes are small copies of those in support/fakes.h so this
// suite stands on its own

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unity.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <string>
#include <vector>

#include "hal.h"
#include "identity.h"
#include "netctl.h"
#include "pairing.h"
#include "publish.h"
#include "recordpair.h"

using namespace melophos;

namespace {

class FakeClock : public Clock {
   public:
    uint32_t now = 0;
    uint32_t nowMs() const override { return now; }
    void advance(uint32_t ms) { now += ms; }
};

// real time that moves with the fake clock
class ClockWall : public WallClock {
   public:
    ClockWall(const FakeClock &c, int64_t base) : c_(c), base_(base) {}
    int64_t epochSeconds() const override { return base_ + (int64_t)c_.now / 1000; }

   private:
    const FakeClock &c_;
    int64_t base_;
};

class FakeKv : public KeyValueStore {
   public:
    std::map<std::string, std::string> data;
    bool get(const char *key, char *out, size_t cap, size_t &length) override {
        auto it = data.find(key);
        length = 0;
        if (it == data.end() || it->second.size() > cap) {
            return false;
        }
        if (!it->second.empty()) {
            memcpy(out, it->second.data(), it->second.size());
        }
        length = it->second.size();
        return true;
    }
    bool put(const char *key, const char *value, size_t length) override {
        data[key] = std::string(value, length);
        return true;
    }
    bool erase(const char *key) override {
        data.erase(key);
        return true;
    }
};

class FakeHttps : public HttpsPort {
   public:
    std::vector<HttpReply> identityReplies;  // taken in order, the last one repeats
    std::vector<HttpReply> deviceReplies;
    int identityCalls = 0;
    int deviceCalls = 0;
    static HttpReply reply(int status, const std::string &body) {
        HttpReply r{};
        r.status = status;
        r.length = std::min(body.size(), sizeof r.body - 1);
        memcpy(r.body, body.data(), r.length);
        return r;
    }
    bool requestIdentity(HttpReply &out) override {
        size_t i = std::min((size_t)identityCalls, identityReplies.size() - 1);
        identityCalls++;
        out = identityReplies[i];
        return true;
    }
    bool checkDevice(const char *, const char *, HttpReply &out) override {
        size_t i = std::min((size_t)deviceCalls, deviceReplies.size() - 1);
        deviceCalls++;
        out = deviceReplies[i];
        return true;
    }
    bool removeClaim(const char *, const char *, HttpReply &out) override {
        out = reply(0, "");
        return true;
    }
};

// records every time the state machine passes on
class FakeTimeSink : public ServerTimeSink {
   public:
    std::vector<int64_t> times;
    void onServerTime(int64_t utcSeconds, bool) override { times.push_back(utcSeconds); }
};

// an erased flash for the boot counter the network task reads at power-up. Nothing in this suite writes to it
class ErasedFlash : public Flash {
   public:
    uint32_t sectorSize() const override { return 4096; }
    uint32_t sectorCount() const override { return 2; }
    bool erase(uint32_t) override { return false; }
    bool read(uint32_t address, void *out, size_t length) const override {
        if ((uint64_t)address + length > 2 * 4096) {
            return false;
        }
        memset(out, 0xFF, length);
        return true;
    }
    bool program(uint32_t, const void *, size_t) override { return false; }
};

// the network task's board side: keeps each serial line with the time it was said and counts the broker links asked
// for without opening any
class SaidPlatform : public NetPlatform {
   public:
    explicit SaidPlatform(const FakeClock &clock) : clock_(clock) {}
    std::vector<std::string> said;
    std::vector<uint32_t> saidAt;
    int linksAsked = 0;
    void say(const char *line) override {
        said.push_back(line);
        saidAt.push_back(clock_.now);
    }
    MqttLink *openLink(const char *, uint16_t, const char *, const char *, uint32_t, BootCommit *) override {
        linksAsked++;
        return nullptr;
    }
    void closeLink(MqttLink *) override {}
    StatusInfo status() override { return StatusInfo{}; }
    // when each line holding part was said
    std::vector<uint32_t> times(const char *part) const {
        std::vector<uint32_t> out;
        for (size_t i = 0; i < said.size(); i++) {
            if (said[i].find(part) != std::string::npos) {
                out.push_back(saidAt[i]);
            }
        }
        return out;
    }

   private:
    const FakeClock &clock_;
};

const char *kIdentity =
    "{\"device_id\":\"hub-k7qm2xpd\",\"device_secret\":\"s3cr3t-value-0123456789\",\"code\":\"K7QM-2XPD\",\"expires_in\":600}";

// a masked address of exactly n bytes, the shape the server sends in claimed_by
std::string claimedBy(size_t n) {
    std::string s = "o***@";
    while (s.size() < n - 4) {
        s += 'e';
    }
    return s + ".com";
}

// a claimed reply in the server's own field order: paired comes before claimed_by
std::string pairedReply(size_t claimedBytes) {
    return "{\"device_id\":\"hub-k7qm2xpd\",\"paired\":true,\"claimed_by\":\"" + claimedBy(claimedBytes) +
           "\",\"undo_until\":\"2026-12-21T12:15:00Z\",\"last_boot\":7}";
}

// the claimed reply above with server_time written exactly as given, the way it would arrive on the wire
std::string pairedReplyWithTime(const char *serverTime) {
    std::string s = pairedReply(79);
    s.pop_back();  // the closing brace
    return s + ",\"server_time\":" + serverTime + ",\"server_time_synced\":true}";
}

// a server_time the JSON reader can produce, with the whole seconds the hub should take from it or -1 for none. The
// reader refuses a whole part above 2^53, more than 6 decimal places and any exponent, so nothing larger arrives
struct TimeCase {
    const char *text;
    int64_t seconds;
};
const TimeCase kTimeCases[] = {
    {"-5", -1},
    {"0", -1},
    {"0.5", -1},  // would truncate to 0, the value an absent field reads as
    {"1", 1},
    {"1766000000", 1766000000},
    {"1766000000.5", 1766000000},
    {"999999999999", 999999999999},
    {"9007199254740992", 9007199254740992},  // 2^53, the largest whole part the reader takes
};

void assertTimeTaken(const FakeTimeSink &sink, const TimeCase &c) {
    if (c.seconds < 0) {
        TEST_ASSERT_EQUAL_MESSAGE(0, (int)sink.times.size(), c.text);
        return;
    }
    TEST_ASSERT_EQUAL_MESSAGE(1, (int)sink.times.size(), c.text);
    TEST_ASSERT_EQUAL_INT64_MESSAGE(c.seconds, sink.times[0], c.text);
}

struct PairRig {
    FakeClock clock;
    FakeHttps http;
    FakeKv kv;
    IdentityStore store{kv};
    ClockWall wall{clock, 1767225600};
    PairingFsm fsm{clock, http, store, wall};
    PairRig() { http.identityReplies = {FakeHttps::reply(201, kIdentity)}; }
    void run(uint32_t ms) {
        for (uint32_t i = 0; i < ms; i += 100) {
            clock.advance(100);
            fsm.tick();
        }
    }
    // asks for an identity and stops at Waiting, before the first poll
    void startWaiting() {
        fsm.begin();
        run(100);
        TEST_ASSERT_TRUE(fsm.state() == PairingFsm::State::Waiting);
        TEST_ASSERT_EQUAL(0, http.deviceCalls);
    }
    // an identity the server has claimed, as storage holds it when the hub restarts
    void storePaired() {
        const char *why = "";
        TEST_ASSERT_TRUE(store.setDevice("hub-k7qm2xpd", "s3cr3t-value-0123456789", &why));
        TEST_ASSERT_TRUE(store.setPaired(true));
    }
};

const char *kPem = "-----BEGIN CERTIFICATE-----\nAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA\n-----END CERTIFICATE-----\n";

// the pairing rig with the network task on top, set up so it asks for a broker link as soon as pairing allows it
struct NetRig : PairRig {
    ErasedFlash flash;
    DurableCounter counter{flash, 0, 1, 0x544F4F42};
    SaidPlatform platform{clock};
    NetworkController net{clock, store, fsm, platform, counter};
    NetRig() {
        const char *why = "";
        TEST_ASSERT_TRUE(store.setWifi("HomeNet", "password123", &why));
        TEST_ASSERT_TRUE(store.setBroker("mqtt.example", 8883, &why));
        TEST_ASSERT_TRUE(store.setCa(kPem, strlen(kPem), &why));
        net.begin();
    }
    // the network task's loop: a pass every 20 ms
    void passes(uint32_t ms) {
        for (uint32_t t = 0; t < ms; t += 20) {
            net.step(true);
            clock.advance(20);
        }
    }
};

// what the network task says while a reply cannot be read
const char *kUnreadable = "the server's reply could not be read in full";

// the gaps between lines said at these times are all over a minute
void assertOverAMinuteApart(const std::vector<uint32_t> &at) {
    for (size_t i = 1; i < at.size(); i++) {
        TEST_ASSERT_TRUE_MESSAGE(at[i] - at[i - 1] > 60000, "said again within a minute");
    }
}

void assertNotPaired(PairRig &r) {
    TEST_ASSERT_TRUE(r.fsm.state() == PairingFsm::State::Waiting);
    TEST_ASSERT_FALSE(r.fsm.refreshed());
    TEST_ASSERT_EQUAL_STRING("", r.fsm.claimedBy());
    TEST_ASSERT_EQUAL_STRING("", r.fsm.undoUntil());
    TEST_ASSERT_EQUAL(-1, (int)r.fsm.lastBoot());
    TEST_ASSERT_FALSE(r.store.paired());
    TEST_ASSERT_EQUAL_STRING("K7QM-2XPD", r.fsm.code());  // the code is still offered
}

}  // namespace

void setUp() {}
void tearDown() {}

void test_the_body_sizes_used_here_are_what_they_say() {
    TEST_ASSERT_EQUAL(79, (int)claimedBy(79).size());
    TEST_ASSERT_EQUAL(80, (int)claimedBy(80).size());
    TEST_ASSERT_TRUE(pairedReply(80).size() < sizeof(HttpReply{}.body) - 1);  // never cut by the fake
    TEST_ASSERT_TRUE(pairedReplyWithTime("1766000000.123456").size() < sizeof(HttpReply{}.body) - 1);
}

void test_a_paired_reply_with_an_80_byte_claimed_by_leaves_the_hub_waiting() {
    PairRig r;
    r.startWaiting();
    r.http.deviceReplies = {FakeHttps::reply(200, pairedReply(80))};
    r.run(3100);
    TEST_ASSERT_EQUAL(1, r.http.deviceCalls);
    assertNotPaired(r);
    TEST_ASSERT_TRUE(r.fsm.lastReplyUnreadable());
    r.run(6000);
    TEST_ASSERT_EQUAL(3, r.http.deviceCalls);  // it keeps asking every 3 s
    assertNotPaired(r);
}

void test_the_same_reply_with_a_79_byte_claimed_by_pairs_the_hub_and_keeps_all_of_it() {
    PairRig r;
    r.startWaiting();
    r.http.deviceReplies = {FakeHttps::reply(200, pairedReply(79))};
    r.run(3100);
    TEST_ASSERT_TRUE(r.fsm.state() == PairingFsm::State::Paired);
    TEST_ASSERT_TRUE(r.fsm.refreshed());
    TEST_ASSERT_TRUE(r.store.paired());
    TEST_ASSERT_EQUAL_STRING(claimedBy(79).c_str(), r.fsm.claimedBy());
    TEST_ASSERT_EQUAL_STRING("2026-12-21T12:15:00Z", r.fsm.undoUntil());
    TEST_ASSERT_EQUAL(7, (int)r.fsm.lastBoot());
    TEST_ASSERT_FALSE(r.fsm.lastReplyUnreadable());
    TEST_ASSERT_EQUAL_STRING("", r.fsm.code());
}

void test_a_body_cut_off_just_after_paired_true_leaves_the_hub_waiting() {
    PairRig r;
    r.startWaiting();
    r.http.deviceReplies = {FakeHttps::reply(200, "{\"device_id\":\"hub-k7qm2xpd\",\"paired\":true")};
    r.run(3100);
    TEST_ASSERT_EQUAL(1, r.http.deviceCalls);
    assertNotPaired(r);
    TEST_ASSERT_TRUE(r.fsm.lastReplyUnreadable());
}

void test_a_reply_read_in_full_clears_the_unreadable_flag_and_can_then_pair() {
    PairRig r;
    r.startWaiting();
    r.http.deviceReplies = {FakeHttps::reply(200, pairedReply(80))};
    r.run(3100);
    TEST_ASSERT_TRUE(r.fsm.lastReplyUnreadable());
    r.http.deviceReplies = {FakeHttps::reply(200, "{\"device_id\":\"hub-k7qm2xpd\",\"paired\":false}")};
    r.http.deviceCalls = 0;
    r.run(3000);
    TEST_ASSERT_EQUAL(1, r.http.deviceCalls);
    TEST_ASSERT_FALSE(r.fsm.lastReplyUnreadable());
    assertNotPaired(r);
    r.http.deviceReplies = {FakeHttps::reply(200, pairedReply(79))};
    r.run(3000);
    TEST_ASSERT_TRUE(r.fsm.state() == PairingFsm::State::Paired);
    TEST_ASSERT_EQUAL_STRING(claimedBy(79).c_str(), r.fsm.claimedBy());
}

void test_unreadable_replies_keep_the_code_until_it_expires_and_a_new_identity_starts_clean() {
    PairRig r;
    r.startWaiting();
    r.http.deviceReplies = {FakeHttps::reply(200, pairedReply(80))};
    r.run(599000);
    TEST_ASSERT_EQUAL(1, r.http.identityCalls);
    assertNotPaired(r);
    TEST_ASSERT_TRUE(r.fsm.lastReplyUnreadable());
    for (int i = 0; i < 100 && r.http.identityCalls < 2; i++) {
        r.run(100);
    }
    TEST_ASSERT_EQUAL(2, r.http.identityCalls);  // expires_in passed: a new identity, as before
    TEST_ASSERT_TRUE(r.fsm.state() == PairingFsm::State::Waiting);
    TEST_ASSERT_FALSE(r.fsm.lastReplyUnreadable());  // nothing has been read for the new identity yet
    TEST_ASSERT_FALSE(r.store.paired());
}

void test_after_a_restart_the_refused_reply_leaves_the_hub_unrefreshed() {
    PairRig r;
    const char *why = "";
    TEST_ASSERT_TRUE(r.store.setDevice("hub-k7qm2xpd", "s3cr3t-value-0123456789", &why));
    TEST_ASSERT_TRUE(r.store.setPaired(true));
    r.http.deviceReplies = {FakeHttps::reply(200, pairedReply(80))};
    r.fsm.begin();
    TEST_ASSERT_TRUE(r.fsm.state() == PairingFsm::State::Paired);
    r.run(100);
    TEST_ASSERT_EQUAL(1, r.http.deviceCalls);
    TEST_ASSERT_TRUE(r.fsm.state() == PairingFsm::State::Paired);
    TEST_ASSERT_FALSE(r.fsm.refreshed());  // so the broker is not tried
    TEST_ASSERT_EQUAL_STRING("", r.fsm.claimedBy());
    TEST_ASSERT_EQUAL(-1, (int)r.fsm.lastBoot());
    TEST_ASSERT_TRUE(r.store.paired());
    r.run(29000);
    TEST_ASSERT_EQUAL(1, r.http.deviceCalls);
    r.run(1100);
    TEST_ASSERT_EQUAL(2, r.http.deviceCalls);  // asked again after 30 s
    TEST_ASSERT_FALSE(r.fsm.refreshed());
    r.http.deviceReplies = {FakeHttps::reply(200, pairedReply(79))};
    r.run(30000);
    TEST_ASSERT_TRUE(r.fsm.refreshed());
    TEST_ASSERT_EQUAL_STRING(claimedBy(79).c_str(), r.fsm.claimedBy());
}

void test_an_answer_other_than_200_changes_nothing_even_with_a_claimed_body() {
    // 401 is left out: it means the hub was removed, so it starts pairing again
    const int statuses[] = {201, 202, 204, 301, 304, 400, 403, 404, 409, 429, 500, 502, 503};
    const std::string body = pairedReplyWithTime("1766000000");
    for (int status : statuses) {
        char what[16];
        snprintf(what, sizeof what, "status %d", status);
        // a poll while waiting
        PairRig waiting;
        FakeTimeSink pollSink;
        waiting.fsm.setTimeSink(&pollSink);
        waiting.startWaiting();
        waiting.http.deviceReplies = {FakeHttps::reply(status, body)};
        waiting.run(3000);
        TEST_ASSERT_EQUAL_MESSAGE(1, waiting.http.deviceCalls, what);
        assertNotPaired(waiting);
        TEST_ASSERT_FALSE_MESSAGE(waiting.fsm.lastReplyUnreadable(), what);
        TEST_ASSERT_EQUAL_MESSAGE(0, (int)pollSink.times.size(), what);
        // the check after a restart
        PairRig restarted;
        FakeTimeSink restartSink;
        restarted.fsm.setTimeSink(&restartSink);
        restarted.storePaired();
        restarted.http.deviceReplies = {FakeHttps::reply(status, body)};
        restarted.fsm.begin();
        restarted.run(100);
        TEST_ASSERT_EQUAL_MESSAGE(1, restarted.http.deviceCalls, what);
        TEST_ASSERT_FALSE_MESSAGE(restarted.fsm.refreshed(), what);
        TEST_ASSERT_EQUAL_STRING_MESSAGE("", restarted.fsm.claimedBy(), what);
        TEST_ASSERT_EQUAL_MESSAGE(-1, (int)restarted.fsm.lastBoot(), what);
        TEST_ASSERT_FALSE_MESSAGE(restarted.fsm.lastReplyUnreadable(), what);
        TEST_ASSERT_EQUAL_MESSAGE(0, (int)restartSink.times.size(), what);
        // the time check once paired: the check after the restart carries no time, so it follows at the next tick
        PairRig paired;
        FakeTimeSink checkSink;
        paired.fsm.setTimeSink(&checkSink);
        paired.storePaired();
        paired.http.deviceReplies = {FakeHttps::reply(200, pairedReply(79)), FakeHttps::reply(status, body)};
        paired.fsm.begin();
        paired.run(200);
        TEST_ASSERT_EQUAL_MESSAGE(2, paired.http.deviceCalls, what);
        TEST_ASSERT_EQUAL_MESSAGE(0, (int)checkSink.times.size(), what);
        paired.run(60000);
        TEST_ASSERT_EQUAL_MESSAGE(3, paired.http.deviceCalls, what);  // asked again a minute later
    }
}

void test_a_poll_reply_cut_at_any_byte_passes_on_no_time_and_changes_nothing() {
    const std::string full = pairedReplyWithTime("1766000000");
    for (size_t n = 0; n < full.size(); n++) {
        char what[24];
        snprintf(what, sizeof what, "cut at byte %u", (unsigned)n);
        PairRig r;
        FakeTimeSink sink;
        r.fsm.setTimeSink(&sink);
        r.startWaiting();
        r.http.deviceReplies = {FakeHttps::reply(200, full.substr(0, n))};
        r.run(3000);
        TEST_ASSERT_EQUAL_MESSAGE(1, r.http.deviceCalls, what);
        TEST_ASSERT_TRUE_MESSAGE(r.fsm.lastReplyUnreadable(), what);
        TEST_ASSERT_EQUAL_MESSAGE(0, (int)sink.times.size(), what);
        assertNotPaired(r);
    }
}

void test_a_restart_check_cut_at_any_byte_passes_on_no_time_and_leaves_the_hub_unrefreshed() {
    const std::string full = pairedReplyWithTime("1766000000");
    for (size_t n = 0; n < full.size(); n++) {
        char what[24];
        snprintf(what, sizeof what, "cut at byte %u", (unsigned)n);
        PairRig r;
        FakeTimeSink sink;
        r.fsm.setTimeSink(&sink);
        r.storePaired();
        r.http.deviceReplies = {FakeHttps::reply(200, full.substr(0, n))};
        r.fsm.begin();
        r.run(100);
        TEST_ASSERT_EQUAL_MESSAGE(1, r.http.deviceCalls, what);
        TEST_ASSERT_EQUAL_MESSAGE(0, (int)sink.times.size(), what);
        TEST_ASSERT_FALSE_MESSAGE(r.fsm.refreshed(), what);
        TEST_ASSERT_TRUE_MESSAGE(r.fsm.lastReplyUnreadable(), what);
        TEST_ASSERT_EQUAL_STRING_MESSAGE("", r.fsm.claimedBy(), what);
        TEST_ASSERT_EQUAL_MESSAGE(-1, (int)r.fsm.lastBoot(), what);
    }
}

void test_a_time_check_cut_at_any_byte_passes_on_no_time_and_asks_again_in_a_minute() {
    const std::string full = pairedReplyWithTime("1766000000");
    for (size_t n = 0; n < full.size(); n++) {
        char what[24];
        snprintf(what, sizeof what, "cut at byte %u", (unsigned)n);
        PairRig r;
        FakeTimeSink sink;
        r.fsm.setTimeSink(&sink);
        r.storePaired();
        // the check after the restart carries no time, so the time check follows at the next tick
        r.http.deviceReplies = {FakeHttps::reply(200, pairedReply(79)), FakeHttps::reply(200, full.substr(0, n))};
        r.fsm.begin();
        r.run(200);
        TEST_ASSERT_EQUAL_MESSAGE(2, r.http.deviceCalls, what);
        TEST_ASSERT_EQUAL_MESSAGE(0, (int)sink.times.size(), what);
        TEST_ASSERT_FALSE_MESSAGE(r.fsm.lastReplyUnreadable(), what);  // paired already: pairing has nothing to report
        r.run(60000);
        TEST_ASSERT_EQUAL_MESSAGE(3, r.http.deviceCalls, what);
        TEST_ASSERT_EQUAL_MESSAGE(0, (int)sink.times.size(), what);
    }
}

void test_a_new_identity_after_a_paired_hub_shows_no_claimant_until_the_new_claim() {
    PairRig r;
    r.startWaiting();
    r.http.deviceReplies = {FakeHttps::reply(200, pairedReply(79))};
    r.run(3000);
    TEST_ASSERT_TRUE(r.fsm.state() == PairingFsm::State::Paired);
    TEST_ASSERT_EQUAL_STRING(claimedBy(79).c_str(), r.fsm.claimedBy());
    // the broker refuses the login, so the hub forgets this identity and asks for a new one
    r.http.deviceReplies = {FakeHttps::reply(200, "{\"device_id\":\"hub-k7qm2xpd\",\"paired\":false}")};
    r.fsm.onUnauthorised();
    r.run(100);
    TEST_ASSERT_EQUAL(2, r.http.identityCalls);
    TEST_ASSERT_TRUE(r.fsm.state() == PairingFsm::State::Waiting);
    TEST_ASSERT_EQUAL_STRING("", r.fsm.claimedBy());
    r.run(3000);  // a poll: not claimed yet
    TEST_ASSERT_TRUE(r.fsm.state() == PairingFsm::State::Waiting);
    TEST_ASSERT_EQUAL_STRING("", r.fsm.claimedBy());
    r.http.deviceReplies = {FakeHttps::reply(200,
                                             "{\"device_id\":\"hub-k7qm2xpd\",\"paired\":true,\"claimed_by\":\"n***@n***.org\","
                                             "\"undo_until\":\"2026-12-22T09:00:00Z\",\"last_boot\":0}")};
    r.run(3000);
    TEST_ASSERT_TRUE(r.fsm.state() == PairingFsm::State::Paired);
    TEST_ASSERT_EQUAL_STRING("n***@n***.org", r.fsm.claimedBy());
    TEST_ASSERT_EQUAL_STRING("2026-12-22T09:00:00Z", r.fsm.undoUntil());
}

void test_begin_starts_with_no_unreadable_reply_on_record() {
    PairRig r;
    r.storePaired();
    r.http.deviceReplies = {FakeHttps::reply(200, pairedReply(80))};
    r.fsm.begin();
    r.run(100);
    TEST_ASSERT_TRUE(r.fsm.lastReplyUnreadable());
    // the identity is gone while the hub runs, so the network task calls begin() and pairing starts over
    r.store.clearDevice();
    r.fsm.begin();
    TEST_ASSERT_TRUE(r.fsm.state() == PairingFsm::State::NeedsPairing);
    TEST_ASSERT_FALSE(r.fsm.lastReplyUnreadable());
}

void test_server_time_is_taken_only_from_1_up_to_2_to_the_53() {
    const double kTwoTo53 = 9007199254740992.0;
    const double inf = std::numeric_limits<double>::infinity();
    // 1e300, the next double above 2^53, the infinities and NaN cannot come through the reader today, so they are
    // checked on the helper itself. 1e300 is first: without the ceiling its cast is undefined
    const double refused[] = {1e300, std::nextafter(kTwoTo53, inf), 0.0, -5.0, 0.5, inf, -inf,
                              std::numeric_limits<double>::quiet_NaN()};
    for (double t : refused) {
        char what[48];
        snprintf(what, sizeof what, "%.17g", t);
        int64_t seconds = -7;
        TEST_ASSERT_FALSE_MESSAGE(serverTimeSeconds(t, seconds), what);
        TEST_ASSERT_EQUAL_INT64_MESSAGE(-7, seconds, what);  // left as it was
    }
    int64_t seconds = 0;
    TEST_ASSERT_TRUE(serverTimeSeconds(kTwoTo53, seconds));  // the ceiling itself
    TEST_ASSERT_EQUAL_INT64(9007199254740992LL, seconds);
    TEST_ASSERT_TRUE(serverTimeSeconds(1.0, seconds));
    TEST_ASSERT_EQUAL_INT64(1, seconds);
    TEST_ASSERT_TRUE(serverTimeSeconds(1766000000.5, seconds));  // a fraction is cut to the whole second
    TEST_ASSERT_EQUAL_INT64(1766000000, seconds);
}

void test_a_poll_passes_on_only_a_usable_server_time_and_still_pairs() {
    for (const TimeCase &c : kTimeCases) {
        PairRig r;
        FakeTimeSink sink;
        r.fsm.setTimeSink(&sink);
        r.startWaiting();
        r.http.deviceReplies = {FakeHttps::reply(200, pairedReplyWithTime(c.text))};
        r.run(3000);  // up to and including the first poll
        TEST_ASSERT_EQUAL_MESSAGE(1, r.http.deviceCalls, c.text);
        TEST_ASSERT_TRUE_MESSAGE(r.fsm.state() == PairingFsm::State::Paired, c.text);
        TEST_ASSERT_TRUE_MESSAGE(r.fsm.refreshed(), c.text);
        TEST_ASSERT_EQUAL_STRING_MESSAGE(claimedBy(79).c_str(), r.fsm.claimedBy(), c.text);
        TEST_ASSERT_EQUAL_MESSAGE(7, (int)r.fsm.lastBoot(), c.text);
        assertTimeTaken(sink, c);
    }
}

void test_the_check_after_a_restart_passes_on_only_a_usable_server_time() {
    for (const TimeCase &c : kTimeCases) {
        PairRig r;
        FakeTimeSink sink;
        r.fsm.setTimeSink(&sink);
        r.storePaired();
        r.http.deviceReplies = {FakeHttps::reply(200, pairedReplyWithTime(c.text))};
        r.fsm.begin();
        r.run(100);
        TEST_ASSERT_EQUAL_MESSAGE(1, r.http.deviceCalls, c.text);
        TEST_ASSERT_TRUE_MESSAGE(r.fsm.refreshed(), c.text);
        TEST_ASSERT_EQUAL_STRING_MESSAGE(claimedBy(79).c_str(), r.fsm.claimedBy(), c.text);
        assertTimeTaken(sink, c);
    }
}

void test_the_time_check_passes_on_only_a_usable_server_time_and_otherwise_asks_again_in_a_minute() {
    for (const TimeCase &c : kTimeCases) {
        PairRig r;
        FakeTimeSink sink;
        r.fsm.setTimeSink(&sink);
        r.storePaired();
        // the check after the restart carries no time, so the time check follows at the next tick
        r.http.deviceReplies = {FakeHttps::reply(200, pairedReply(79)),
                                FakeHttps::reply(200, pairedReplyWithTime(c.text))};
        r.fsm.begin();
        r.run(200);
        TEST_ASSERT_EQUAL_MESSAGE(2, r.http.deviceCalls, c.text);
        assertTimeTaken(sink, c);
        r.run(60000);
        // a time the hub cannot use counts as none, so it asks again a minute later. After one it took it waits longer
        TEST_ASSERT_EQUAL_MESSAGE(c.seconds < 0 ? 3 : 2, r.http.deviceCalls, c.text);
    }
}

void test_a_server_time_the_reader_refuses_leaves_the_whole_reply_unread() {
    // a whole part above 2^53 or an exponent stops the reader, so such a value never reaches the cast. The hub stays
    // Waiting as it does for any reply it cannot read in full
    const char *refused[] = {"9007199254740993", "9007199254740994", "1e300"};
    for (const char *text : refused) {
        PairRig r;
        FakeTimeSink sink;
        r.fsm.setTimeSink(&sink);
        r.startWaiting();
        r.http.deviceReplies = {FakeHttps::reply(200, pairedReplyWithTime(text))};
        r.run(3000);
        TEST_ASSERT_EQUAL_MESSAGE(1, r.http.deviceCalls, text);
        TEST_ASSERT_TRUE_MESSAGE(r.fsm.lastReplyUnreadable(), text);
        assertNotPaired(r);
        TEST_ASSERT_EQUAL_MESSAGE(0, (int)sink.times.size(), text);
    }
}

void test_the_network_task_says_once_a_minute_that_a_poll_reply_could_not_be_read() {
    NetRig r;
    r.http.deviceReplies = {FakeHttps::reply(200, pairedReply(80))};
    r.passes(200000);
    std::vector<uint32_t> at = r.platform.times(kUnreadable);
    TEST_ASSERT_EQUAL(4, (int)at.size());  // at the first poll, 3 s in, then once a minute
    TEST_ASSERT_EQUAL(3000, (int)at[0]);
    assertOverAMinuteApart(at);
    TEST_ASSERT_FALSE(r.platform.times("type K7QM-2XPD into the Studio").empty());  // the code is still shown
    TEST_ASSERT_EQUAL(0, r.platform.linksAsked);
    // a reply read in full ends it
    r.http.deviceReplies = {FakeHttps::reply(200, "{\"device_id\":\"hub-k7qm2xpd\",\"paired\":false}")};
    r.passes(180000);
    TEST_ASSERT_EQUAL(4, (int)r.platform.times(kUnreadable).size());
}

void test_the_network_task_says_once_a_minute_that_the_check_after_a_restart_could_not_be_read() {
    NetRig r;
    r.storePaired();
    r.http.deviceReplies = {FakeHttps::reply(200, pairedReply(80))};
    r.passes(150000);
    std::vector<uint32_t> at = r.platform.times(kUnreadable);
    TEST_ASSERT_EQUAL(3, (int)at.size());  // at the first check, then once a minute while it asks every 30 s
    TEST_ASSERT_EQUAL(0, (int)at[0]);
    assertOverAMinuteApart(at);
    TEST_ASSERT_FALSE(r.fsm.refreshed());
    TEST_ASSERT_EQUAL(0, r.platform.linksAsked);  // the broker is not tried
    TEST_ASSERT_EQUAL(0, r.http.identityCalls);   // nor is a new identity asked for
    // a reply read in full: the line stops, the claimant is shown and only now is the broker tried
    r.http.deviceReplies = {FakeHttps::reply(200,
                                             "{\"device_id\":\"hub-k7qm2xpd\",\"paired\":true,\"claimed_by\":\"o***@e***.com\","
                                             "\"undo_until\":\"2026-12-21T12:15:00Z\",\"last_boot\":0}")};
    r.passes(120000);
    TEST_ASSERT_TRUE(r.fsm.refreshed());
    TEST_ASSERT_EQUAL(3, (int)r.platform.times(kUnreadable).size());
    TEST_ASSERT_FALSE(r.platform.times("claimed by o***@e***.com").empty());
    TEST_ASSERT_TRUE(r.platform.linksAsked > 0);
}

// a paired reply with claimed_by given as shown. An empty shape leaves the field out
std::string pairedWithClaim(const char *claim) {
    std::string s = "{\"device_id\":\"hub-k7qm2xpd\",\"paired\":true";
    if (claim[0] != '\0') {
        s += std::string(",\"claimed_by\":") + claim;
    }
    return s + ",\"undo_until\":\"2026-12-21T12:15:00Z\",\"last_boot\":0}";
}

const char *kNoClaimant = "the server did not say who claimed this hub. Check its owner in the Studio within 15 minutes";
// claimed_by empty, left out, null or not a string
const char *kNoClaimShapes[] = {"\"\"", "", "null", "42", "true"};

void test_a_poll_that_pairs_without_a_claimant_says_once_to_check_the_owner() {
    for (const char *shape : kNoClaimShapes) {
        NetRig r;
        r.http.deviceReplies = {FakeHttps::reply(200, pairedWithClaim(shape))};
        r.passes(120000);
        TEST_ASSERT_TRUE_MESSAGE(r.fsm.refreshed(), shape);  // the reply is not refused
        TEST_ASSERT_EQUAL_MESSAGE(1, (int)r.platform.times(kNoClaimant).size(), shape);
        TEST_ASSERT_TRUE_MESSAGE(r.platform.times("claimed by").empty(), shape);
    }
}

void test_a_restart_check_that_pairs_without_a_claimant_says_once_to_check_the_owner() {
    for (const char *shape : kNoClaimShapes) {
        NetRig r;
        r.storePaired();
        r.http.deviceReplies = {FakeHttps::reply(200, pairedWithClaim(shape))};
        r.passes(120000);
        TEST_ASSERT_TRUE_MESSAGE(r.fsm.refreshed(), shape);
        TEST_ASSERT_EQUAL_MESSAGE(1, (int)r.platform.times(kNoClaimant).size(), shape);
        TEST_ASSERT_TRUE_MESSAGE(r.platform.times("claimed by").empty(), shape);
    }
}

void test_a_named_claimant_is_shown_and_the_no_claimant_line_is_not() {
    NetRig r;
    r.http.deviceReplies = {FakeHttps::reply(200, pairedWithClaim("\"o***@e***.com\""))};
    r.passes(120000);
    TEST_ASSERT_EQUAL(1, (int)r.platform.times("claimed by o***@e***.com").size());
    TEST_ASSERT_TRUE(r.platform.times(kNoClaimant).empty());
}

// an answer other than 200 and a failed request each clear the unreadable flag, on the poll and the restart check
void test_an_answer_other_than_200_or_a_failed_request_clears_the_unreadable_flag() {
    const int statuses[] = {0, 500, 503, 404};
    for (int status : statuses) {
        char what[16];
        snprintf(what, sizeof what, "status %d", status);
        PairRig waiting;
        waiting.startWaiting();
        waiting.http.deviceReplies = {FakeHttps::reply(200, pairedReply(80)), FakeHttps::reply(status, "")};
        waiting.run(3000);
        TEST_ASSERT_TRUE_MESSAGE(waiting.fsm.lastReplyUnreadable(), what);
        waiting.run(3000);
        TEST_ASSERT_EQUAL_MESSAGE(2, waiting.http.deviceCalls, what);
        TEST_ASSERT_FALSE_MESSAGE(waiting.fsm.lastReplyUnreadable(), what);
        PairRig restarted;
        restarted.storePaired();
        restarted.http.deviceReplies = {FakeHttps::reply(200, pairedReply(80)), FakeHttps::reply(status, "")};
        restarted.fsm.begin();
        restarted.run(100);
        TEST_ASSERT_TRUE_MESSAGE(restarted.fsm.lastReplyUnreadable(), what);
        restarted.run(30000);
        TEST_ASSERT_EQUAL_MESSAGE(2, restarted.http.deviceCalls, what);
        TEST_ASSERT_FALSE_MESSAGE(restarted.fsm.lastReplyUnreadable(), what);
    }
}

void test_the_unreadable_line_stops_while_the_server_answers_500() {
    NetRig r;
    r.http.deviceReplies = {FakeHttps::reply(200, pairedReply(80)), FakeHttps::reply(500, "")};
    r.passes(200000);
    TEST_ASSERT_EQUAL(1, (int)r.platform.times(kUnreadable).size());  // the one unreadable reply, not once a minute after
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_the_body_sizes_used_here_are_what_they_say);
    RUN_TEST(test_a_paired_reply_with_an_80_byte_claimed_by_leaves_the_hub_waiting);
    RUN_TEST(test_the_same_reply_with_a_79_byte_claimed_by_pairs_the_hub_and_keeps_all_of_it);
    RUN_TEST(test_a_body_cut_off_just_after_paired_true_leaves_the_hub_waiting);
    RUN_TEST(test_a_reply_read_in_full_clears_the_unreadable_flag_and_can_then_pair);
    RUN_TEST(test_unreadable_replies_keep_the_code_until_it_expires_and_a_new_identity_starts_clean);
    RUN_TEST(test_after_a_restart_the_refused_reply_leaves_the_hub_unrefreshed);
    RUN_TEST(test_an_answer_other_than_200_changes_nothing_even_with_a_claimed_body);
    RUN_TEST(test_a_poll_reply_cut_at_any_byte_passes_on_no_time_and_changes_nothing);
    RUN_TEST(test_a_restart_check_cut_at_any_byte_passes_on_no_time_and_leaves_the_hub_unrefreshed);
    RUN_TEST(test_a_time_check_cut_at_any_byte_passes_on_no_time_and_asks_again_in_a_minute);
    RUN_TEST(test_a_new_identity_after_a_paired_hub_shows_no_claimant_until_the_new_claim);
    RUN_TEST(test_begin_starts_with_no_unreadable_reply_on_record);
    RUN_TEST(test_server_time_is_taken_only_from_1_up_to_2_to_the_53);
    RUN_TEST(test_a_poll_passes_on_only_a_usable_server_time_and_still_pairs);
    RUN_TEST(test_the_check_after_a_restart_passes_on_only_a_usable_server_time);
    RUN_TEST(test_the_time_check_passes_on_only_a_usable_server_time_and_otherwise_asks_again_in_a_minute);
    RUN_TEST(test_a_server_time_the_reader_refuses_leaves_the_whole_reply_unread);
    RUN_TEST(test_the_network_task_says_once_a_minute_that_a_poll_reply_could_not_be_read);
    RUN_TEST(test_the_network_task_says_once_a_minute_that_the_check_after_a_restart_could_not_be_read);
    RUN_TEST(test_a_poll_that_pairs_without_a_claimant_says_once_to_check_the_owner);
    RUN_TEST(test_a_restart_check_that_pairs_without_a_claimant_says_once_to_check_the_owner);
    RUN_TEST(test_a_named_claimant_is_shown_and_the_no_claimant_line_is_not);
    RUN_TEST(test_an_answer_other_than_200_or_a_failed_request_clears_the_unreadable_flag);
    RUN_TEST(test_the_unreadable_line_stops_while_the_server_answers_500);
    return UNITY_END();
}
