// direct tests for the bounded text writer: exact fits, overflow at every size and JSON string escapes.
#include <unity.h>

#include <limits.h>
#include <string.h>

#include <string>

#include "textout.h"

using namespace melophos;

void setUp() {}
void tearDown() {}

void test_an_exact_fit_is_written_and_one_byte_less_is_refused() {
    char buf[6];
    TextOut o(buf, sizeof buf);
    o.raw("hello");  // five characters and the terminator
    TEST_ASSERT_FALSE(o.overflowed());
    TEST_ASSERT_EQUAL_STRING("hello", buf);
    TEST_ASSERT_EQUAL_UINT(5, o.length());

    char small[5];
    TextOut s(small, sizeof small);
    s.raw("ab");
    s.raw("hel");  // would need six bytes
    TEST_ASSERT_TRUE(s.overflowed());
    TEST_ASSERT_EQUAL_STRING("ab", small);  // the earlier text is kept whole
    TEST_ASSERT_EQUAL_UINT(2, s.length());
}

void test_overflow_never_writes_past_the_buffer_at_any_size() {
    const char *parts[] = {"{\"a\":", "\"x\\y\"", "123", "]"};
    for (size_t cap = 1; cap < 40; cap++) {
        char guard[64];
        memset(guard, 0x5a, sizeof guard);
        TextOut o(guard, cap);
        for (const char *p : parts) {
            o.raw(p);
            o.str(p);
            o.num(-1234567);
        }
        TEST_ASSERT_TRUE(o.length() < cap);
        TEST_ASSERT_EQUAL_UINT(o.length(), strlen(guard));
        for (size_t i = cap; i < sizeof guard; i++) {
            TEST_ASSERT_EQUAL_HEX8(0x5a, (uint8_t)guard[i]);
        }
    }
}

void test_a_zero_capacity_buffer_is_never_touched() {
    char byte = 'Q';
    TextOut o(&byte, 0);
    o.raw("");
    o.raw("a");
    o.str("b");
    o.num(7);
    o.rewind(0);
    TEST_ASSERT_TRUE(o.overflowed());
    TEST_ASSERT_EQUAL_CHAR('Q', byte);
    TEST_ASSERT_EQUAL_UINT(0, o.length());
}

void test_strings_are_quoted_and_escaped() {
    char buf[128];
    TextOut o(buf, sizeof buf);
    o.str("say \"hi\" \\ now");
    TEST_ASSERT_EQUAL_STRING("\"say \\\"hi\\\" \\\\ now\"", buf);
    TextOut c(buf, sizeof buf);
    c.str("a\nb\tc\x01\x1f");
    TEST_ASSERT_EQUAL_STRING("\"a\\u000ab\\u0009c\\u0001\\u001f\"", buf);
    TextOut u(buf, sizeof buf);
    u.str("caf\xc3\xa9 \x7f /");  // UTF-8, delete and slash need no escape
    TEST_ASSERT_EQUAL_STRING("\"caf\xc3\xa9 \x7f /\"", buf);
    TextOut e(buf, sizeof buf);
    e.str("");
    TEST_ASSERT_EQUAL_STRING("\"\"", buf);
}

void test_an_escape_is_never_cut_in_half() {
    // room for the opening quote and five more bytes: the six byte escape does not fit and is left out whole
    char buf[7];
    TextOut o(buf, sizeof buf);
    o.str("\x01");
    TEST_ASSERT_TRUE(o.overflowed());
    TEST_ASSERT_NULL(strchr(buf, '\\'));
    char two[3];
    TextOut t(two, sizeof two);
    t.str("\"");  // the quote fits, its two byte escape does not
    TEST_ASSERT_TRUE(t.overflowed());
    TEST_ASSERT_EQUAL_STRING("\"", two);
}

void test_after_an_overflow_the_buffer_is_a_prefix_of_the_whole_text() {
    // a later short write must not fit into the gap a longer one left: "ab" then a lost escape then "cd"
    // would read as "abcd", a plausible but wrong value
    const char *value = "ab\x01" "cd";
    char whole[64];
    TextOut w(whole, sizeof whole);
    w.str(value);
    w.raw(",");
    w.num(42);
    TEST_ASSERT_FALSE(w.overflowed());
    for (size_t cap = 1; cap <= strlen(whole); cap++) {
        char buf[64];
        TextOut o(buf, cap);
        o.str(value);
        o.raw(",");
        o.num(42);
        TEST_ASSERT_TRUE(o.overflowed());
        TEST_ASSERT_EQUAL_INT_MESSAGE(0, strncmp(whole, buf, strlen(buf)), buf);
    }
}

void test_numbers_at_the_limits_of_long_long() {
    char buf[64];
    TextOut o(buf, sizeof buf);
    o.num(LLONG_MIN);
    o.raw(",");
    o.num(LLONG_MAX);
    o.raw(",");
    o.num(0);
    o.raw(",");
    o.num(-1);
    TEST_ASSERT_EQUAL_STRING("-9223372036854775808,9223372036854775807,0,-1", buf);
    char tight[20];  // LLONG_MIN needs 20 characters and a terminator
    TextOut t(tight, sizeof tight);
    t.num(LLONG_MIN);
    TEST_ASSERT_TRUE(t.overflowed());
    TEST_ASSERT_EQUAL_STRING("", tight);
}

void test_rewind_drops_a_tail_and_keeps_the_overflow_mark() {
    char buf[16];
    TextOut o(buf, sizeof buf);
    o.raw("[1,");
    size_t mark = o.length();
    o.raw("2,3");
    o.rewind(mark);
    TEST_ASSERT_EQUAL_STRING("[1,", buf);
    o.rewind(100);  // past the end: ignored
    TEST_ASSERT_EQUAL_STRING("[1,", buf);
    o.raw("this is far too long");
    TEST_ASSERT_TRUE(o.overflowed());
    o.rewind(1);
    TEST_ASSERT_EQUAL_STRING("[", buf);
    TEST_ASSERT_TRUE(o.overflowed());  // a caller that rewound still learns that something was lost
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_an_exact_fit_is_written_and_one_byte_less_is_refused);
    RUN_TEST(test_overflow_never_writes_past_the_buffer_at_any_size);
    RUN_TEST(test_a_zero_capacity_buffer_is_never_touched);
    RUN_TEST(test_strings_are_quoted_and_escaped);
    RUN_TEST(test_an_escape_is_never_cut_in_half);
    RUN_TEST(test_after_an_overflow_the_buffer_is_a_prefix_of_the_whole_text);
    RUN_TEST(test_numbers_at_the_limits_of_long_long);
    RUN_TEST(test_rewind_drops_a_tail_and_keeps_the_overflow_mark);
    return UNITY_END();
}
