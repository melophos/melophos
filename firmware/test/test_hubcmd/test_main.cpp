// profile commands over MQTT (ADR 13 in docs/decisions.md): the framing the server sends, the expiry and replay
// rules, the ack the server stores and the link that carries both
#include <string.h>
#include <unity.h>

#include <string>

#include "../support/fakes.h"
#include "hubcmd.h"
#include "mqttlink.h"
#include "profilestore.h"

using namespace melophos;
using namespace melophos::hubcmd;

void setUp() {}
void tearDown() {}

static const char *kId = "AbCdEfGhIjKlMnOpQrStUvWx";  // 24 characters, like the server's token_urlsafe(18)
static const int64_t kNow = 1798000000;
static const char *kGood =
    "{\"id\":\"mine\",\"name\":\"My keys\",\"type\":\"keyboard\",\"notes\":{\"lowest\":36,\"highest\":96},"
    "\"geometry\":{\"white_key_mm\":23.5},\"leds\":{\"layout\":\"per-key\",\"offset\":0,\"reversed\":false}}";

static std::string line(const char *id, int64_t expires, const std::string &command) {
    return std::string(id) + " " + std::to_string((long long)expires) + " " + command;
}

void test_the_line_is_parsed_exactly() {
    Framed f;
    std::string ok = line(kId, kNow + 30, "switch mine");
    TEST_ASSERT_TRUE(parse(ok.data(), ok.size(), f));
    TEST_ASSERT_EQUAL_STRING(kId, f.id);
    TEST_ASSERT_EQUAL_INT64(kNow + 30, f.expires);
    TEST_ASSERT_EQUAL(11, (int)f.commandLength);
    TEST_ASSERT_EQUAL_MEMORY("switch mine", f.command, 11);

    std::string sixteen = line("0123456789abcdef", 1, "list");
    TEST_ASSERT_TRUE(parse(sixteen.data(), sixteen.size(), f));
    std::string thirtyTwo = line("0123456789abcdef0123456789-_ABCD", 1, "list");
    TEST_ASSERT_TRUE(parse(thirtyTwo.data(), thirtyTwo.size(), f));

    const char *bad[] = {
        "",
        "list",
        "0123456789abcde 1 list",                    // 15 characters
        "0123456789abcdef0123456789-_ABCDE 1 list",  // 33 characters
        "0123456789abcde! 1 list",                   // not a safe character
        "0123456789abcdef  1 list",                  // two spaces
        "0123456789abcdef x list",                   // no expiry
        "0123456789abcdef -1 list",
        "0123456789abcdef 1 ",                        // no command
        "0123456789abcdef 1",
        "0123456789abcdef 1234567890123 list",        // 13 digits
    };
    for (const char *b : bad) {
        TEST_ASSERT_FALSE_MESSAGE(parse(b, strlen(b), f), b);
    }
    std::string nul = line(kId, 1, "list");
    nul[nul.size() - 1] = '\0';
    TEST_ASSERT_FALSE(parse(nul.data(), nul.size(), f));  // a NUL would cut the command short
    std::string tooLong = line(kId, 1, "put " + std::string(kLineMax, 'x'));
    TEST_ASSERT_FALSE(parse(tooLong.data(), tooLong.size(), f));
}

void test_freshness_needs_a_clock_and_a_window_of_120_seconds() {
    TEST_ASSERT_TRUE(freshness(kNow + 30, kNow) == Freshness::Ok);
    TEST_ASSERT_TRUE(freshness(kNow, kNow) == Freshness::Ok);  // the last second still counts
    TEST_ASSERT_TRUE(freshness(kNow - 1, kNow) == Freshness::Expired);
    TEST_ASSERT_TRUE(freshness(kNow + 120, kNow) == Freshness::Ok);
    TEST_ASSERT_TRUE(freshness(kNow + 121, kNow) == Freshness::TooFarAhead);
    TEST_ASSERT_TRUE(freshness(kNow + 30, 0) == Freshness::NoClock);
}

void test_the_ack_is_the_id_and_the_reply_as_it_came() {
    char out[128];
    TEST_ASSERT_TRUE(buildAck(kId, "{\"ok\":true}", out, sizeof out));
    TEST_ASSERT_EQUAL_STRING("{\"id\":\"AbCdEfGhIjKlMnOpQrStUvWx\",\"reply\":{\"ok\":true}}", out);
    TEST_ASSERT_FALSE(buildAck(kId, "{\"ok\":true}", out, 40));  // does not fit
}

void test_seen_ids_forget_the_oldest_after_sixteen() {
    SeenIds seen;
    char id[24];
    for (int i = 0; i < 17; i++) {
        snprintf(id, sizeof id, "command-id-%05d", i);
        seen.remember(id);
    }
    TEST_ASSERT_FALSE(seen.contains("command-id-00000"));
    TEST_ASSERT_TRUE(seen.contains("command-id-00001"));
    TEST_ASSERT_TRUE(seen.contains("command-id-00016"));
    TEST_ASSERT_FALSE(seen.contains(""));  // an empty slot never matches
}

void test_the_mailbox_holds_one_of_each() {
    Mailbox box;
    char out[64];
    size_t n = 0;
    TEST_ASSERT_FALSE(box.takeCommand(out, sizeof out, n));
    TEST_ASSERT_TRUE(box.offerCommand((const uint8_t *)"one", 3));
    TEST_ASSERT_FALSE(box.offerCommand((const uint8_t *)"two", 3));  // one waits already
    TEST_ASSERT_FALSE(box.takeCommand(out, 2, n));                 // too small: it stays
    TEST_ASSERT_TRUE(box.takeCommand(out, sizeof out, n));
    TEST_ASSERT_EQUAL(3, (int)n);
    TEST_ASSERT_EQUAL_MEMORY("one", out, 3);
    TEST_ASSERT_TRUE(box.offerAck("a", 1));
    TEST_ASSERT_FALSE(box.offerAck("b", 1));
    TEST_ASSERT_TRUE(box.takeAck(out, sizeof out, n));
    TEST_ASSERT_EQUAL_MEMORY("a", out, 1);
    std::string big(kLineMax + 1, 'x');
    TEST_ASSERT_FALSE(box.offerCommand((const uint8_t *)big.data(), big.size()));
}

struct Bench {
    FakeFlash flash;
    ProfileStore store{flash};
    Mailbox box;
    Runner runner{store, box};
    Bench() { store.begin(); }
    std::string run(const std::string &l, int64_t now, bool *changed = nullptr) {
        box.offerCommand((const uint8_t *)l.data(), l.size());
        TEST_ASSERT_TRUE(runner.runOne(now, changed));
        char out[kAckMax];
        size_t n = 0;
        if (!box.takeAck(out, sizeof out, n)) {
            return "";
        }
        return std::string(out, n);
    }
};

void test_the_runner_runs_a_command_once_and_answers_with_its_id() {
    Bench b;
    TEST_ASSERT_FALSE(b.runner.runOne(kNow, nullptr));  // nothing waits
    bool changed = true;
    std::string ack = b.run(line(kId, kNow + 30, std::string("put ") + kGood), kNow, &changed);
    TEST_ASSERT_EQUAL_STRING("{\"id\":\"AbCdEfGhIjKlMnOpQrStUvWx\",\"reply\":{\"ok\":true,\"id\":\"mine\"}}", ack.c_str());
    TEST_ASSERT_FALSE(changed);
    TEST_ASSERT_EQUAL(1, b.store.count());

    ack = b.run(line("switch-command-0001", kNow + 30, "switch mine"), kNow, &changed);
    TEST_ASSERT_NOT_NULL(strstr(ack.c_str(), "\"ok\":true"));
    TEST_ASSERT_TRUE(changed);  // the caller reloads the light mapping, as after the serial command

    // the same id again, whatever the command, never runs and gets no reply
    ack = b.run(line(kId, kNow + 30, "remove mine"), kNow);
    TEST_ASSERT_EQUAL_STRING("", ack.c_str());
    TEST_ASSERT_EQUAL(1, b.store.count());
    TEST_ASSERT_EQUAL(1, (int)b.runner.dropped());

    // a line that does not parse has no id to answer
    ack = b.run("not a command", kNow);
    TEST_ASSERT_EQUAL_STRING("", ack.c_str());
    TEST_ASSERT_EQUAL(2, (int)b.runner.dropped());

    // a refusal from the handler goes back as it is
    ack = b.run(line("list-command-00001", kNow + 30, "switch nothing-here"), kNow);
    TEST_ASSERT_NOT_NULL(strstr(ack.c_str(), "\"id\":\"list-command-00001\",\"reply\":{\"ok\":false,\"message\":"));
}

void test_the_runner_refuses_expired_far_ahead_and_unclocked_commands() {
    Bench b;
    std::string put = std::string("put ") + kGood;
    std::string ack = b.run(line("expired-command-01", kNow - 1, put), kNow);
    TEST_ASSERT_NOT_NULL(strstr(ack.c_str(), "\"id\":\"expired-command-01\",\"reply\":{\"ok\":false,\"message\":\"the command expired"));
    ack = b.run(line("ahead-command-0001", kNow + 121, put), kNow);
    TEST_ASSERT_NOT_NULL(strstr(ack.c_str(), "too far ahead"));
    ack = b.run(line("noclock-command-01", kNow + 30, put), 0);
    TEST_ASSERT_NOT_NULL(strstr(ack.c_str(), "no believed time"));
    TEST_ASSERT_EQUAL(0, b.store.count());  // none of them ran
    // a refused id is remembered too: sent again in time, it still does not run
    ack = b.run(line("noclock-command-01", kNow + 30, put), kNow);
    TEST_ASSERT_EQUAL_STRING("", ack.c_str());
    TEST_ASSERT_EQUAL(0, b.store.count());
}

void test_a_reply_waiting_to_go_out_drops_the_next_ones_ack() {
    Bench b;
    std::string first = line("first-command-0001", kNow + 30, "list");
    std::string second = line("second-command-001", kNow + 30, "list");
    b.box.offerCommand((const uint8_t *)first.data(), first.size());
    TEST_ASSERT_TRUE(b.runner.runOne(kNow, nullptr));
    b.box.offerCommand((const uint8_t *)second.data(), second.size());
    TEST_ASSERT_TRUE(b.runner.runOne(kNow, nullptr));
    TEST_ASSERT_EQUAL(1, (int)b.runner.dropped());
    char out[kAckMax];
    size_t n = 0;
    TEST_ASSERT_TRUE(b.box.takeAck(out, sizeof out, n));
    TEST_ASSERT_NOT_NULL(strstr(std::string(out, n).c_str(), "first-command-0001"));
}

void test_the_longest_list_fits_in_one_ack() {
    Bench b;
    for (int i = 0; i < 8; i++) {
        std::string json = kGood;
        // room for any int: gcc's format-truncation check fails the -Werror build otherwise
        char id[48];
        snprintf(id, sizeof id, "long-profile-identifier-%02d-xxxx", i);
        json.replace(json.find("\"mine\""), 6, std::string("\"") + id + "\"");
        json.replace(json.find("My keys"), 7, std::string(64, 'N'));
        char cid[40];
        snprintf(cid, sizeof cid, "put-command-%06d", i);
        std::string ack = b.run(line(cid, kNow + 30, "put " + json), kNow);
        TEST_ASSERT_NOT_NULL_MESSAGE(strstr(ack.c_str(), "\"ok\":true"), ack.c_str());
    }
    std::string ack = b.run(line("list-the-longest-01", kNow + 30, "list"), kNow);
    TEST_ASSERT_TRUE(ack.size() > 800);
    TEST_ASSERT_TRUE(ack.size() < 4096);  // the server's ACK_MAX_BYTES
    TEST_ASSERT_NOT_NULL(strstr(ack.c_str(), "-07-xxxx\""));
    TEST_ASSERT_EQUAL('}', ack.back());
}

// the link: subscribes on each connect, passes commands on and sends replies in the pace
struct LinkRig {
    FakeClock clock;
    FakeMqtt mqtt;
    FakeWall wall;
    OfflineQueue queue;
    Mailbox box;
    MqttLink link{clock, mqtt, queue, wall, "hub-a1b2c3d4e5f6", 7};
    LinkRig() {
        wall.epoch = kNow;
        link.setCommands(&box);
    }
};

void test_the_link_subscribes_passes_commands_and_publishes_acks() {
    LinkRig r;
    r.link.pump();
    TEST_ASSERT_EQUAL(1, (int)r.mqtt.subscriptions.size());
    TEST_ASSERT_EQUAL_STRING("melophos/hub-a1b2c3d4e5f6/cmd/profile", r.mqtt.subscriptions[0].c_str());
    r.mqtt.inbox.push_back("cmd-one");
    r.clock.advance(MqttLink::kSendEveryMs);
    r.link.pump();
    char out[64];
    size_t n = 0;
    TEST_ASSERT_TRUE(r.box.takeCommand(out, sizeof out, n));
    TEST_ASSERT_EQUAL_MEMORY("cmd-one", out, 7);

    size_t before = r.mqtt.sent.size();
    r.box.offerAck("{\"id\":\"x\"}", 10);
    r.clock.advance(MqttLink::kSendEveryMs);
    r.link.pump();
    TEST_ASSERT_EQUAL(before + 1, r.mqtt.sent.size());
    TEST_ASSERT_EQUAL_STRING("melophos/hub-a1b2c3d4e5f6/ack", r.mqtt.sent.back().topic.c_str());
    TEST_ASSERT_EQUAL_STRING("{\"id\":\"x\"}", r.mqtt.sent.back().payload.c_str());
    TEST_ASSERT_FALSE(r.mqtt.sent.back().qos1);

    // an ack waits for the pace like everything else
    r.box.offerAck("{\"id\":\"y\"}", 10);
    r.link.pump();  // no time has passed
    TEST_ASSERT_EQUAL(before + 1, r.mqtt.sent.size());
    r.clock.advance(MqttLink::kSendEveryMs);
    r.link.pump();
    TEST_ASSERT_EQUAL(before + 2, r.mqtt.sent.size());

    // a reconnect asks for the subscription again
    r.mqtt.up = false;
    r.clock.advance(MqttLink::kBackoffMaxMs);
    r.link.pump();
    TEST_ASSERT_TRUE(r.mqtt.up);
    TEST_ASSERT_EQUAL(2, (int)r.mqtt.subscriptions.size());
}

void test_a_subscription_that_cannot_be_sent_is_a_failed_connection() {
    LinkRig r;
    r.mqtt.failSubscribe = true;
    r.link.pump();
    TEST_ASSERT_FALSE(r.mqtt.up);
    TEST_ASSERT_EQUAL(1, (int)r.link.publishFailures());
}

void test_without_a_channel_the_link_never_subscribes() {
    FakeClock clock;
    FakeMqtt mqtt;
    FakeWall wall;
    OfflineQueue queue;
    wall.epoch = kNow;
    MqttLink link{clock, mqtt, queue, wall, "hub-a1b2c3d4e5f6", 7};
    link.pump();
    TEST_ASSERT_TRUE(mqtt.up);
    TEST_ASSERT_EQUAL(0, (int)mqtt.subscriptions.size());
}

void test_the_topics_follow_the_device_id_rule() {
    char out[96];
    TEST_ASSERT_EQUAL(37, (int)commandTopicFor(out, sizeof out, "hub-a1b2c3d4e5f6"));
    TEST_ASSERT_EQUAL_STRING("melophos/hub-a1b2c3d4e5f6/cmd/profile", out);
    TEST_ASSERT_EQUAL(29, (int)ackTopicFor(out, sizeof out, "hub-a1b2c3d4e5f6"));
    TEST_ASSERT_EQUAL(0, (int)commandTopicFor(out, sizeof out, "Hub/+"));  // the server would refuse the id
    TEST_ASSERT_EQUAL(0, (int)ackTopicFor(out, 10, "hub-a1b2c3d4e5f6"));
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_the_line_is_parsed_exactly);
    RUN_TEST(test_freshness_needs_a_clock_and_a_window_of_120_seconds);
    RUN_TEST(test_the_ack_is_the_id_and_the_reply_as_it_came);
    RUN_TEST(test_seen_ids_forget_the_oldest_after_sixteen);
    RUN_TEST(test_the_mailbox_holds_one_of_each);
    RUN_TEST(test_the_runner_runs_a_command_once_and_answers_with_its_id);
    RUN_TEST(test_the_runner_refuses_expired_far_ahead_and_unclocked_commands);
    RUN_TEST(test_a_reply_waiting_to_go_out_drops_the_next_ones_ack);
    RUN_TEST(test_the_longest_list_fits_in_one_ack);
    RUN_TEST(test_the_link_subscribes_passes_commands_and_publishes_acks);
    RUN_TEST(test_a_subscription_that_cannot_be_sent_is_a_failed_connection);
    RUN_TEST(test_without_a_channel_the_link_never_subscribes);
    RUN_TEST(test_the_topics_follow_the_device_id_rule);
    return UNITY_END();
}
