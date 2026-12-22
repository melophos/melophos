// direct tests for the bounded JSON reader: every limit at its edge, the refusals and hostile input.
// Documents are copied into heap buffers of their exact length (no terminator), so a read past the end
// is caught by AddressSanitizer under native-sanitize.
#include <unity.h>

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include <string>
#include <vector>

#include "jsonlite.h"

using namespace melophos;

// Unity is built without double support, so doubles are compared here
#define EXPECT_EXACT(want, got) TEST_ASSERT_TRUE_MESSAGE((double)(got) == (double)(want), #got)
#define EXPECT_WITHIN(tol, want, got) TEST_ASSERT_TRUE_MESSAGE(fabs((double)(got) - (double)(want)) <= (tol), #got)

namespace {

struct Leaf {
    std::string path;
    JsonKind kind;
    std::string text;
    double number;
    bool flag;
};

struct Collect : public JsonSink {
    std::vector<Leaf> leaves;
    std::vector<std::string> containers;  // "path list|object empty|full" for each container, in order
    int refuseAt = -1;                     // refuse the leaf with this index
    bool refuseContainers = false;
    bool leaf(const char *path, JsonKind kind, const char *text, double number, bool flag) override {
        if ((int)leaves.size() == refuseAt) {
            return false;
        }
        leaves.push_back(Leaf{path, kind, text, number, flag});
        return true;
    }
    bool container(const char *path, bool list, bool empty) override {
        containers.push_back(std::string(path) + (list ? " list" : " object") + (empty ? " empty" : " full"));
        return !refuseContainers;
    }
};

const JsonLimits kWide{4096, 8, 79, 16};

// walks a copy of doc held in a buffer of exactly its length
JsonResult walk(const std::string &doc, Collect &sink, const JsonLimits &limits = kWide) {
    if (doc.empty()) {
        return jsonWalk(nullptr, 0, limits, sink);
    }
    char *buf = (char *)malloc(doc.size());
    memcpy(buf, doc.data(), doc.size());
    JsonResult r = jsonWalk(buf, doc.size(), limits, sink);
    free(buf);
    return r;
}

bool accepted(const std::string &doc, const JsonLimits &limits = kWide) {
    Collect c;
    return walk(doc, c, limits).ok;
}

std::string refusal(const std::string &doc, const JsonLimits &limits = kWide) {
    Collect c;
    JsonResult r = walk(doc, c, limits);
    TEST_ASSERT_FALSE_MESSAGE(r.ok, doc.c_str());
    return r.message;
}

double numberOf(const std::string &doc) {
    Collect c;
    JsonResult r = walk(doc, c);
    TEST_ASSERT_TRUE_MESSAGE(r.ok, doc.c_str());
    TEST_ASSERT_EQUAL_INT(1, (int)c.leaves.size());
    TEST_ASSERT_TRUE(c.leaves[0].kind == JsonKind::Number);
    return c.leaves[0].number;
}

}  // namespace

void setUp() {}
void tearDown() {}

void test_leaves_carry_flat_paths_and_kinds() {
    Collect c;
    JsonResult r = walk("{\"a\":{\"b\":[1,\"x\",true,false,null]},\"c\":-2.5}", c);
    TEST_ASSERT_TRUE(r.ok);
    TEST_ASSERT_EQUAL_INT(6, (int)c.leaves.size());
    TEST_ASSERT_EQUAL_STRING("a.b[0]", c.leaves[0].path.c_str());
    EXPECT_EXACT(1, c.leaves[0].number);
    TEST_ASSERT_EQUAL_STRING("a.b[1]", c.leaves[1].path.c_str());
    TEST_ASSERT_TRUE(c.leaves[1].kind == JsonKind::String);
    TEST_ASSERT_EQUAL_STRING("x", c.leaves[1].text.c_str());
    TEST_ASSERT_TRUE(c.leaves[2].kind == JsonKind::Bool && c.leaves[2].flag);
    TEST_ASSERT_TRUE(c.leaves[3].kind == JsonKind::Bool && !c.leaves[3].flag);
    TEST_ASSERT_TRUE(c.leaves[4].kind == JsonKind::Null);
    TEST_ASSERT_EQUAL_STRING("c", c.leaves[5].path.c_str());
    EXPECT_EXACT(-2.5, c.leaves[5].number);
}

void test_a_bare_value_has_an_empty_path() {
    Collect c;
    TEST_ASSERT_TRUE(walk(" \t\r\n\"hi\" \n", c).ok);
    TEST_ASSERT_EQUAL_STRING("", c.leaves[0].path.c_str());
    TEST_ASSERT_TRUE(accepted("{}"));
    TEST_ASSERT_TRUE(accepted("[]"));
    TEST_ASSERT_TRUE(accepted("{ }"));
    TEST_ASSERT_TRUE(accepted("[ ]"));
}

void test_empty_and_null_input_are_refused() {
    Collect c;
    JsonResult r = jsonWalk(nullptr, 5, kWide, c);
    TEST_ASSERT_FALSE(r.ok);
    TEST_ASSERT_EQUAL_STRING("the document is empty", r.message);
    TEST_ASSERT_EQUAL_STRING("the document is empty", refusal("").c_str());
    TEST_ASSERT_EQUAL_STRING("the document ends too early", refusal("   ").c_str());
}

void test_document_size_limit_is_exact() {
    JsonLimits lim{10, 4, 79, 4};
    TEST_ASSERT_TRUE(accepted("\"12345678\"", lim));  // 10 bytes
    TEST_ASSERT_EQUAL_STRING("the document is too large", refusal("\"123456789\"", lim).c_str());
}

void test_string_length_limit_is_exact() {
    JsonLimits lim{4096, 4, 5, 4};
    TEST_ASSERT_TRUE(accepted("\"abcde\"", lim));
    TEST_ASSERT_EQUAL_STRING("a string is too long", refusal("\"abcdef\"", lim).c_str());
    // the hub's 79 byte limit (pairing): 79 accepted, 80 refused
    TEST_ASSERT_TRUE(accepted("\"" + std::string(79, 'a') + "\""));
    TEST_ASSERT_EQUAL_STRING("a string is too long", refusal("\"" + std::string(80, 'a') + "\"").c_str());
}

void test_the_scratch_buffer_caps_a_wider_string_limit() {
    // the reader holds a value in 96 bytes, so a caller's limit above 95 is cut to 95 rather than overrun
    JsonLimits lim{4096, 4, 500, 4};
    TEST_ASSERT_TRUE(accepted("\"" + std::string(95, 'a') + "\"", lim));
    TEST_ASSERT_EQUAL_STRING("a string is too long", refusal("\"" + std::string(96, 'a') + "\"", lim).c_str());
}

void test_key_length_is_bounded() {
    JsonLimits lim{4096, 4, 200, 4};
    // a key is held in 48 bytes: 47 characters fit
    TEST_ASSERT_TRUE(accepted("{\"" + std::string(47, 'k') + "\":1}", lim));
    TEST_ASSERT_EQUAL_STRING("a string is too long", refusal("{\"" + std::string(48, 'k') + "\":1}", lim).c_str());
}

void test_path_length_is_bounded() {
    // 63 characters of path fit in 64 bytes
    std::string a(40, 'a'), b(22, 'b');
    Collect c;
    TEST_ASSERT_TRUE(walk("{\"" + a + "\":{\"" + b + "\":1}}", c).ok);
    TEST_ASSERT_EQUAL_INT(63, (int)c.leaves[0].path.size());
    TEST_ASSERT_EQUAL_STRING("a field name path is too long", refusal("{\"" + a + "\":{\"" + b + "b\":1}}").c_str());
    // an array index counts towards the path too
    std::string c40(40, 'c'), d20(20, 'd');  // a path of 61 characters, then "[0]" makes 64
    TEST_ASSERT_EQUAL_STRING("a field name path is too long", refusal("{\"" + c40 + "\":{\"" + d20 + "\":[1]}}").c_str());
}

void test_escapes_and_control_characters_are_refused() {
    TEST_ASSERT_EQUAL_STRING("string escapes are not supported", refusal("\"a\\\"b\"").c_str());
    TEST_ASSERT_EQUAL_STRING("string escapes are not supported", refusal("\"\\u0041\"").c_str());
    TEST_ASSERT_EQUAL_STRING("string escapes are not supported", refusal("{\"a\\nb\":1}").c_str());
    TEST_ASSERT_EQUAL_STRING("control character inside a string", refusal("\"a\tb\"").c_str());
    TEST_ASSERT_EQUAL_STRING("control character inside a string", refusal("\"a\nb\"").c_str());
    TEST_ASSERT_EQUAL_STRING("control character inside a string", refusal("\"a\x1f" "b\"").c_str());
    TEST_ASSERT_TRUE(accepted("\"a b\""));  // a space, 0x20, is the first character allowed
    TEST_ASSERT_EQUAL_STRING("control character inside a string", refusal(std::string("\"a\0b\"", 5)).c_str());
    TEST_ASSERT_EQUAL_STRING("a string is not closed", refusal("\"abc").c_str());
}

void test_utf8_and_delete_pass_through_untouched() {
    Collect c;
    TEST_ASSERT_TRUE(walk("\"caf\xc3\xa9 \x7f\"", c).ok);
    TEST_ASSERT_EQUAL_STRING("caf\xc3\xa9 \x7f", c.leaves[0].text.c_str());
}

void test_a_key_cannot_pose_as_a_path() {
    // {"leds.layout":1} must not reach a sink as the nested path leds.layout
    TEST_ASSERT_EQUAL_STRING("a field name has a character that is not allowed", refusal("{\"leds.layout\":1}").c_str());
    TEST_ASSERT_EQUAL_STRING("a field name has a character that is not allowed", refusal("{\"strings[2]\":1}").c_str());
    TEST_ASSERT_EQUAL_STRING("a field name has a character that is not allowed", refusal("{\"a]\":1}").c_str());
    // an empty key adds nothing to the path, so {"":{"id":"x"}} would reach a sink as id
    TEST_ASSERT_EQUAL_STRING("a field name is empty", refusal("{\"\":{\"id\":\"x\"}}").c_str());
    TEST_ASSERT_EQUAL_STRING("a field name is empty", refusal("{\"a\":{\"\":1}}").c_str());
    TEST_ASSERT_TRUE(accepted("{\"strings\":[1,2,3]}"));
    // a dot inside a string value is fine
    TEST_ASSERT_TRUE(accepted("{\"v\":\"1.2.3\"}"));
}

void test_nesting_limit_is_exact() {
    JsonLimits lim{4096, 3, 79, 4};
    TEST_ASSERT_TRUE(accepted("[[[1]]]", lim));
    TEST_ASSERT_TRUE(accepted("{\"a\":{\"b\":{\"c\":1}}}", lim));
    TEST_ASSERT_EQUAL_STRING("the document is nested too deeply", refusal("[[[[1]]]]", lim).c_str());
    TEST_ASSERT_EQUAL_STRING("the document is nested too deeply", refusal("{\"a\":{\"b\":{\"c\":{\"d\":1}}}}", lim).c_str());
    // a container one level past the limit is refused before it is entered, even when empty
    TEST_ASSERT_TRUE(accepted("[[[[]]]]", lim));
    TEST_ASSERT_EQUAL_STRING("the document is nested too deeply", refusal("[[[[[]]]]]", lim).c_str());
}

void test_hostile_deep_nesting_stops_at_the_limit() {
    // ten thousand open brackets must not recurse ten thousand times
    std::string deep(10000, '[');
    TEST_ASSERT_EQUAL_STRING("the document is nested too deeply", refusal(deep, JsonLimits{20000, 8, 79, 4}).c_str());
    std::string objects;
    for (int i = 0; i < 3000; i++) {
        objects += "{\"a\":";
    }
    TEST_ASSERT_EQUAL_STRING("the document is nested too deeply", refusal(objects, JsonLimits{20000, 8, 79, 4}).c_str());
}

void test_array_length_limit_is_exact() {
    JsonLimits lim{4096, 4, 79, 4};
    TEST_ASSERT_TRUE(accepted("[1,2,3,4]", lim));
    TEST_ASSERT_EQUAL_STRING("an array has too many items", refusal("[1,2,3,4,5]", lim).c_str());
    Collect c;
    TEST_ASSERT_TRUE(walk("{\"s\":[[1,2],[3]]}", c, lim).ok);
    TEST_ASSERT_EQUAL_STRING("s[1][0]", c.leaves[2].path.c_str());
}

void test_numbers_at_their_limits() {
    EXPECT_EXACT(0, numberOf("0"));
    TEST_ASSERT_TRUE(signbit(numberOf("-0")));
    EXPECT_EXACT(127, numberOf("127"));
    EXPECT_EXACT(-127, numberOf("-127"));
    EXPECT_EXACT(1.5, numberOf("1.5"));
    EXPECT_WITHIN(1e-12, 0.123456, numberOf("0.123456"));  // six places
    TEST_ASSERT_EQUAL_STRING("a number has too many decimal places", refusal("0.1234567").c_str());
    // whole numbers up to 2^53, the range a double holds exactly and the server's counter limit
    EXPECT_EXACT(999999999999.0, numberOf("999999999999"));
    EXPECT_EXACT(1766300000.0, numberOf("1766300000"));  // a server_time
    EXPECT_EXACT(9007199254740991.0, numberOf("9007199254740991"));
    EXPECT_EXACT(9007199254740992.0, numberOf("9007199254740992"));
    EXPECT_EXACT(-9007199254740992.0, numberOf("-9007199254740992"));
    TEST_ASSERT_EQUAL_STRING("a number is too large", refusal("9007199254740993").c_str());
    TEST_ASSERT_EQUAL_STRING("a number is too large", refusal("9999999999999999").c_str());
    TEST_ASSERT_EQUAL_STRING("a number is too large", refusal("12345678901234567890").c_str());
    TEST_ASSERT_EQUAL_STRING("a number is too large", refusal(std::string(5000, '9'), JsonLimits{8000, 4, 79, 4}).c_str());
}

void test_number_forms_json_does_not_allow_are_refused() {
    TEST_ASSERT_EQUAL_STRING("exponent numbers are not supported", refusal("1e3").c_str());
    TEST_ASSERT_EQUAL_STRING("exponent numbers are not supported", refusal("1.5E-2").c_str());
    TEST_ASSERT_FALSE(accepted("1."));
    TEST_ASSERT_FALSE(accepted(".5"));
    TEST_ASSERT_FALSE(accepted("-"));
    TEST_ASSERT_FALSE(accepted("--1"));
    TEST_ASSERT_FALSE(accepted("+1"));
    TEST_ASSERT_FALSE(accepted("0x10"));
    TEST_ASSERT_FALSE(accepted("NaN"));
    // a leading zero: JSON has no octal and no padding
    TEST_ASSERT_EQUAL_STRING("not valid JSON", refusal("01").c_str());
    TEST_ASSERT_EQUAL_STRING("not valid JSON", refusal("-01").c_str());
    TEST_ASSERT_EQUAL_STRING("not valid JSON", refusal("09").c_str());
    TEST_ASSERT_EQUAL_STRING("not valid JSON", refusal("007.5").c_str());
    TEST_ASSERT_EQUAL_STRING("not valid JSON", refusal("{\"frets\":0000000000000012}").c_str());
    EXPECT_EXACT(0, numberOf("0"));
    EXPECT_EXACT(0.5, numberOf("0.5"));
    EXPECT_EXACT(-0.5, numberOf("-0.5"));
    EXPECT_EXACT(100, numberOf("100"));
    TEST_ASSERT_FALSE(accepted("Infinity"));
    TEST_ASSERT_FALSE(accepted("-Infinity"));
}

void test_literals_must_be_whole() {
    TEST_ASSERT_FALSE(accepted("tru"));
    TEST_ASSERT_FALSE(accepted("fals"));
    TEST_ASSERT_FALSE(accepted("nul"));
    TEST_ASSERT_FALSE(accepted("True"));
    TEST_ASSERT_EQUAL_STRING("extra content after the document", refusal("truex").c_str());
    TEST_ASSERT_EQUAL_STRING("extra content after the document", refusal("{} {}").c_str());
    TEST_ASSERT_EQUAL_STRING("extra content after the document", refusal("1 2").c_str());
}

void test_structural_errors_are_named() {
    TEST_ASSERT_EQUAL_STRING("an object key is missing", refusal("{1:2}").c_str());
    TEST_ASSERT_EQUAL_STRING("an object key is missing", refusal("{\"a\":1,}").c_str());
    TEST_ASSERT_EQUAL_STRING("a colon is missing", refusal("{\"a\" 1}").c_str());
    TEST_ASSERT_EQUAL_STRING("an object is not closed", refusal("{\"a\":1 \"b\":2}").c_str());
    TEST_ASSERT_EQUAL_STRING("an array is not closed", refusal("[1 2]").c_str());
    TEST_ASSERT_FALSE(accepted("[1,]"));
    TEST_ASSERT_FALSE(accepted("[,1]"));
    TEST_ASSERT_FALSE(accepted("}"));
    TEST_ASSERT_FALSE(accepted("]"));
}

void test_every_truncation_of_a_document_is_refused() {
    // each prefix ends inside a container, so none is a whole document. Exact-length buffers let the
    // sanitizer catch any read past the end
    const std::string doc =
        "{\"device_id\":\"hub-0123456789\",\"paired\":true,\"server_time\":1766300000,"
        "\"server_time_synced\":null,\"last_boot\":12,\"list\":[1.25,-3,false],\"claimed_by\":\"a***@example.org\"}";
    TEST_ASSERT_TRUE(accepted(doc));
    for (size_t n = 1; n < doc.size(); n++) {
        Collect c;
        JsonResult r = walk(doc.substr(0, n), c);
        TEST_ASSERT_FALSE_MESSAGE(r.ok, doc.substr(0, n).c_str());
        TEST_ASSERT_TRUE(strlen(r.message) > 0 && strlen(r.message) < sizeof r.message);
    }
}

void test_a_refused_leaf_stops_the_walk() {
    Collect c;
    c.refuseAt = 1;
    JsonResult r = walk("[1,2,3]", c);
    TEST_ASSERT_FALSE(r.ok);
    TEST_ASSERT_EQUAL_STRING("the value was refused", r.message);
    TEST_ASSERT_EQUAL_INT(1, (int)c.leaves.size());
}

// readers differ on which of two equal keys wins, so a key given twice in one object is refused at any depth,
// whatever its value. Equal names in different objects are different fields
void test_a_key_given_twice_is_refused_at_any_depth() {
    TEST_ASSERT_EQUAL_STRING("a appears twice", refusal("{\"a\":1,\"a\":2}").c_str());
    TEST_ASSERT_EQUAL_STRING("o.x appears twice", refusal("{\"o\":{\"x\":1,\"y\":2,\"x\":3}}").c_str());
    TEST_ASSERT_EQUAL_STRING("a appears twice", refusal("{\"a\":{\"b\":1},\"a\":{\"c\":2}}").c_str());
    TEST_ASSERT_EQUAL_STRING("a appears twice", refusal("{\"a\":[],\"a\":[1]}").c_str());
    TEST_ASSERT_EQUAL_STRING("a appears twice", refusal("{\"a\":{},\"b\":2,\"a\":3}").c_str());
    TEST_ASSERT_EQUAL_STRING("a appears twice", refusal("{\"x\":[1],\"a\":1,\"a\":2}").c_str());
    TEST_ASSERT_EQUAL_STRING("a appears twice", refusal("{\"x\":{\"y\":1},\"a\":1,\"a\":2}").c_str());
    TEST_ASSERT_TRUE(accepted("{\"x\":{\"b\":0,\"a\":1},\"a\":2}"));
    TEST_ASSERT_EQUAL_STRING("l[1].k appears twice", refusal("{\"l\":[{\"k\":1},{\"k\":2,\"k\":3}]}").c_str());
    // brackets, commas and colons inside a string are text, not structure
    TEST_ASSERT_EQUAL_STRING("s appears twice", refusal("{\"s\":\"[,{:\",\"t\":1,\"s\":2}").c_str());
    TEST_ASSERT_TRUE(accepted("{\"s\":\"[,{\",\"a\":1,\"b\":\"a\"}"));
    TEST_ASSERT_TRUE(accepted("{\"l\":[{\"k\":1},{\"k\":2}]}"));
    TEST_ASSERT_TRUE(accepted("{\"a\":{\"a\":{\"a\":1}}}"));
    TEST_ASSERT_TRUE(accepted("{\"ab\":1,\"a\":2,\"b\":\"ab\"}"));
    TEST_ASSERT_TRUE(accepted("{\"a\":\"b\",\"b\":\"a\"}"));
}

// every object and list is reported before its contents, with its own path and whether it is empty
void test_containers_are_reported_with_their_paths() {
    Collect c;
    TEST_ASSERT_TRUE(walk("{\"a\":{},\"b\":[ ],\"c\":{\"d\":[1,[]]}}", c).ok);
    const char *want[] = {" object full", "a object empty", "b list empty", "c object full", "c.d list full",
                          "c.d[1] list empty"};
    TEST_ASSERT_EQUAL_INT(6, (int)c.containers.size());
    for (int i = 0; i < 6; i++) {
        TEST_ASSERT_EQUAL_STRING(want[i], c.containers[i].c_str());
    }
    TEST_ASSERT_EQUAL_INT(1, (int)c.leaves.size());
    Collect top;
    TEST_ASSERT_TRUE(walk("[]", top).ok);
    TEST_ASSERT_EQUAL_INT(1, (int)top.containers.size());
    TEST_ASSERT_EQUAL_STRING(" list empty", top.containers[0].c_str());
    Collect scalar;
    TEST_ASSERT_TRUE(walk("5", scalar).ok);
    TEST_ASSERT_EQUAL_INT(0, (int)scalar.containers.size());
    // a sink that refuses a container stops the walk before anything inside it
    Collect refusing;
    refusing.refuseContainers = true;
    JsonResult r = walk("{\"a\":1}", refusing);
    TEST_ASSERT_FALSE(r.ok);
    TEST_ASSERT_EQUAL_STRING("the value was refused", r.message);
    TEST_ASSERT_EQUAL_INT(0, (int)refusing.leaves.size());
}

void test_random_bytes_never_crash() {
    // a fixed seed, so a failure repeats. Under native-sanitize any overrun aborts the run
    uint32_t state = 0x2545f491u;
    const char alphabet[] = "{}[]\":,.-0123456789eEtrufalsn \\\x01\xff";
    for (int round = 0; round < 20000; round++) {
        size_t n = 1 + (state % 40);
        std::string s;
        for (size_t i = 0; i < n; i++) {
            state ^= state << 13;
            state ^= state >> 17;
            state ^= state << 5;
            s.push_back(alphabet[state % (sizeof alphabet - 1)]);
        }
        Collect c;
        JsonResult r = walk(s, c, JsonLimits{64, 3, 8, 3});
        TEST_ASSERT_TRUE(strlen(r.message) < sizeof r.message);
    }
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_leaves_carry_flat_paths_and_kinds);
    RUN_TEST(test_a_bare_value_has_an_empty_path);
    RUN_TEST(test_empty_and_null_input_are_refused);
    RUN_TEST(test_document_size_limit_is_exact);
    RUN_TEST(test_string_length_limit_is_exact);
    RUN_TEST(test_the_scratch_buffer_caps_a_wider_string_limit);
    RUN_TEST(test_key_length_is_bounded);
    RUN_TEST(test_path_length_is_bounded);
    RUN_TEST(test_escapes_and_control_characters_are_refused);
    RUN_TEST(test_utf8_and_delete_pass_through_untouched);
    RUN_TEST(test_a_key_cannot_pose_as_a_path);
    RUN_TEST(test_nesting_limit_is_exact);
    RUN_TEST(test_hostile_deep_nesting_stops_at_the_limit);
    RUN_TEST(test_array_length_limit_is_exact);
    RUN_TEST(test_numbers_at_their_limits);
    RUN_TEST(test_number_forms_json_does_not_allow_are_refused);
    RUN_TEST(test_literals_must_be_whole);
    RUN_TEST(test_structural_errors_are_named);
    RUN_TEST(test_every_truncation_of_a_document_is_refused);
    RUN_TEST(test_a_refused_leaf_stops_the_walk);
    RUN_TEST(test_a_key_given_twice_is_refused_at_any_depth);
    RUN_TEST(test_containers_are_reported_with_their_paths);
    RUN_TEST(test_random_bytes_never_crash);
    return UNITY_END();
}
