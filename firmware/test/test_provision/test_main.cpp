#include <stdio.h>
#include <string.h>
#include <unity.h>

#include <map>
#include <string>

#include "../support/fakes.h"
#include "identity.h"
#include "provision.h"

using namespace melophos;

// the provisioning parser's optional words: a port after the broker or api host and a password after the
// Wi-Fi name. Left out, each has a meaning (the default port, an open network). A word that is there but
// cannot be read, because it is longer than the field holds or its quote never closes, must be refused in
// words and must never be taken as left out

void setUp() {}
void tearDown() {}

namespace {

struct Reply {
    bool ok;
    std::string text;
};

Reply run(IdentityStore &store, const std::string &line) {
    char reply[300];
    bool ok = handleProvisionCommand(store, line.data(), line.size(), reply, sizeof reply);
    return {ok, reply};
}

struct Case {
    std::string line;
    const char *says;  // part of the message the reply must carry
};

}  // namespace

void test_a_port_left_out_takes_the_default() {
    FakeKv kv;
    IdentityStore store(kv);
    char host[80];
    uint16_t port = 0;
    TEST_ASSERT_TRUE(run(store, "broker mqtt.home.example").ok);
    TEST_ASSERT_TRUE(store.broker(host, sizeof host, port));
    TEST_ASSERT_EQUAL(8883, port);
    TEST_ASSERT_TRUE(run(store, "api api.home.example").ok);
    TEST_ASSERT_TRUE(store.api(host, sizeof host, port));
    TEST_ASSERT_EQUAL(443, port);
    TEST_ASSERT_TRUE(run(store, "broker mqtt.home.example   ").ok);  // spaces after the host are not a port
    TEST_ASSERT_TRUE(store.broker(host, sizeof host, port));
    TEST_ASSERT_EQUAL(8883, port);
    TEST_ASSERT_TRUE(run(store, "broker mqtt.home.example \"1884\"").ok);  // a quoted port is still a port
    TEST_ASSERT_TRUE(store.broker(host, sizeof host, port));
    TEST_ASSERT_EQUAL(1884, port);
}

// before this was fixed, `broker mqtt.home.example 999999999999` replied {"ok":true} and stored 8883
void test_a_port_too_long_to_read_is_refused_and_never_replaced_by_the_default() {
    const Case cases[] = {
        {"broker mqtt.home.example 999999999999", "port must be a number from 1 to 65535"},
        {"broker mqtt.home.example 000000000008883", "port must be a number from 1 to 65535"},
        {"broker mqtt.home.example \"999999999999\"", "port must be a number from 1 to 65535"},
        {"broker mqtt.home.example " + std::string(500, '9'), "port must be a number from 1 to 65535"},
        {"broker mqtt.home.example \"8883", "no closing quote"},
        {"api api.home.example 444444444444", "port must be a number from 1 to 65535"},
        {"api api.home.example 0000000000000443", "port must be a number from 1 to 65535"},
        {"api api.home.example \"443", "no closing quote"},
    };
    for (const Case &c : cases) {
        FakeKv kv;
        IdentityStore store(kv);
        TEST_ASSERT_TRUE(run(store, "broker old.home.example 8883").ok);
        TEST_ASSERT_TRUE(run(store, "api old.home.example 8443").ok);
        std::map<std::string, std::string> before = kv.data;
        Reply r = run(store, c.line);
        TEST_ASSERT_FALSE_MESSAGE(r.ok, c.line.c_str());
        TEST_ASSERT_NOT_NULL_MESSAGE(strstr(r.text.c_str(), "\"ok\":false"), r.text.c_str());
        TEST_ASSERT_NOT_NULL_MESSAGE(strstr(r.text.c_str(), c.says), r.text.c_str());
        TEST_ASSERT_TRUE_MESSAGE(kv.data == before, c.line.c_str());  // the settings in use are unchanged
    }
}

// the same mistake on the Wi-Fi password: the half-read password was handed on with no end to it
void test_a_wifi_password_too_long_to_read_or_left_open_is_refused() {
    const Case cases[] = {
        {"wifi HomeNet " + std::string(80, 'p'), "8 to 63 printable characters"},
        {"wifi HomeNet " + std::string(300, 'p'), "8 to 63 printable characters"},
        {"wifi HomeNet \"" + std::string(90, 'p') + "\"", "8 to 63 printable characters"},
        {"wifi HomeNet \"correct horse battery", "no closing quote"},
        {"wifi HomeNet \"abcdefghij", "no closing quote"},
    };
    for (const Case &c : cases) {
        FakeKv kv;
        IdentityStore store(kv);
        TEST_ASSERT_TRUE(run(store, "wifi OldNet oldpassword").ok);
        std::map<std::string, std::string> before = kv.data;
        Reply r = run(store, c.line);
        TEST_ASSERT_FALSE_MESSAGE(r.ok, c.line.c_str());
        TEST_ASSERT_NOT_NULL_MESSAGE(strstr(r.text.c_str(), c.says), r.text.c_str());
        TEST_ASSERT_TRUE_MESSAGE(kv.data == before, c.line.c_str());
    }
    // the edges that must still work: the longest password, one with spaces and an open network
    FakeKv kv;
    IdentityStore store(kv);
    char ssid[40], pass[80];
    TEST_ASSERT_TRUE(run(store, "wifi HomeNet " + std::string(63, 'p')).ok);
    TEST_ASSERT_TRUE(store.wifi(ssid, sizeof ssid, pass, sizeof pass));
    TEST_ASSERT_EQUAL_STRING(std::string(63, 'p').c_str(), pass);
    TEST_ASSERT_FALSE(run(store, "wifi HomeNet " + std::string(64, 'p')).ok);
    TEST_ASSERT_TRUE(run(store, "wifi HomeNet \"a long pass phrase\"").ok);
    TEST_ASSERT_TRUE(store.wifi(ssid, sizeof ssid, pass, sizeof pass));
    TEST_ASSERT_EQUAL_STRING("a long pass phrase", pass);
    TEST_ASSERT_TRUE(run(store, "wifi OpenNet").ok);
    TEST_ASSERT_TRUE(kv.data.find("wifi_pass") == kv.data.end());
}

// required words were already refused when too long: they still are and nothing is stored
void test_required_words_too_long_to_read_are_still_refused() {
    const std::string lines[] = {
        "wifi " + std::string(60, 'n') + " password1",
        "broker " + std::string(120, 'h') + " 8883",
        "api " + std::string(120, 'h'),
        "supply " + std::string(20, '3'),
        "device " + std::string(100, 'd') + " abcdefghij0123",
        "clear everything",
        "insecure maybe-not",
    };
    for (const std::string &line : lines) {
        FakeKv kv;
        IdentityStore store(kv);
        Reply r = run(store, line);
        TEST_ASSERT_FALSE_MESSAGE(r.ok, line.c_str());
        TEST_ASSERT_NOT_NULL_MESSAGE(strstr(r.text.c_str(), "\"message\":\""), r.text.c_str());
        TEST_ASSERT_TRUE_MESSAGE(kv.data.empty(), line.c_str());
    }
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_a_port_left_out_takes_the_default);
    RUN_TEST(test_a_port_too_long_to_read_is_refused_and_never_replaced_by_the_default);
    RUN_TEST(test_a_wifi_password_too_long_to_read_or_left_open_is_refused);
    RUN_TEST(test_required_words_too_long_to_read_are_still_refused);
    return UNITY_END();
}
