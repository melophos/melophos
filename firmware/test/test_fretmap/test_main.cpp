#include <stdio.h>
#include <string.h>
#include <unity.h>

#include <string>
#include <vector>

#include "fretmap.h"
#include "profile.h"

using namespace melophos;

void setUp() {}
void tearDown() {}

// six strings in standard tuning (E2 A2 D3 G3 B3 E4) and 22 frets, as profiles/guitar-6-standard.json
static FretProfile guitar(bool serpentine = true, bool reversed = false, uint8_t offset = 0) {
    return FretProfile{6, {40, 45, 50, 55, 59, 64}, 22, offset, reversed, serpentine};
}

static std::string slurp(const char *path) {
    std::string s;
    FILE *f = fopen(path, "rb");
    if (!f) {
        return s;
    }
    char buf[512];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) {
        s.append(buf, n);
    }
    fclose(f);
    return s;
}

void test_the_shipped_guitar_profile_maps_through_the_parser() {
    std::string text = slurp("../profiles/guitar-6-standard.json");
    TEST_ASSERT_FALSE(text.empty());
    Profile p;
    ProfileResult r = parseProfile(text.data(), text.size(), p);
    TEST_ASSERT_TRUE_MESSAGE(r.ok, r.message);
    FretProfile f = toFretProfile(p);
    TEST_ASSERT_EQUAL(6, f.stringCount);
    TEST_ASSERT_EQUAL(40, f.strings[0]);
    TEST_ASSERT_EQUAL(64, f.strings[5]);
    TEST_ASSERT_EQUAL(22, f.frets);
    TEST_ASSERT_TRUE(f.serpentine);
    TEST_ASSERT_FALSE(f.reversed);
    TEST_ASSERT_EQUAL(132, fretLedCount(f));
    TEST_ASSERT_EQUAL(132, profileLedCount(p));
}

void test_rows_run_along_each_string_and_serpentine_turns_every_second_one() {
    FretProfile g = guitar();
    TEST_ASSERT_EQUAL(0, fretLedIndex(g, 0, 1));
    TEST_ASSERT_EQUAL(21, fretLedIndex(g, 0, 22));
    TEST_ASSERT_EQUAL(43, fretLedIndex(g, 1, 1));  // the second string runs back
    TEST_ASSERT_EQUAL(22, fretLedIndex(g, 1, 22));
    TEST_ASSERT_EQUAL(44, fretLedIndex(g, 2, 1));
    TEST_ASSERT_EQUAL(131, fretLedIndex(g, 5, 1));
    FretProfile straight = guitar(false);
    TEST_ASSERT_EQUAL(22, fretLedIndex(straight, 1, 1));
    TEST_ASSERT_EQUAL(131, fretLedIndex(straight, 5, 22));
}

void test_reversed_mirrors_the_grid_and_the_offset_stays_first() {
    FretProfile r = guitar(true, true);
    TEST_ASSERT_EQUAL(131, fretLedIndex(r, 0, 1));
    TEST_ASSERT_EQUAL(0, fretLedIndex(r, 5, 1));
    FretProfile o = guitar(true, true, 3);
    TEST_ASSERT_EQUAL(135, fretLedCount(o));
    TEST_ASSERT_EQUAL(134, fretLedIndex(o, 0, 1));
    TEST_ASSERT_EQUAL(3, fretLedIndex(o, 5, 1));
    FretProfile f = guitar(false, false, 3);
    TEST_ASSERT_EQUAL(3, fretLedIndex(f, 0, 1));
}

// every LED of the grid belongs to exactly one string and fret, in every wiring
void test_every_wiring_uses_each_led_once() {
    for (int w = 0; w < 8; w++) {
        FretProfile g = guitar(w & 1, (w & 2) != 0, (w & 4) ? 5 : 0);
        std::vector<int> seen(fretLedCount(g), 0);
        for (uint8_t s = 0; s < g.stringCount; s++) {
            for (uint8_t fret = 1; fret <= g.frets; fret++) {
                int i = fretLedIndex(g, s, fret);
                TEST_ASSERT_TRUE(i >= g.offset && i < fretLedCount(g));
                seen[i]++;
            }
        }
        for (int i = 0; i < (int)seen.size(); i++) {
            TEST_ASSERT_EQUAL(i < g.offset ? 0 : 1, seen[i]);
        }
    }
}

void test_a_note_lists_every_position_and_an_open_string_lights_nothing() {
    FretProfile g = guitar();
    FretPosition pos[kMaxFretPositions];
    size_t n = fretPositions(g, 64, pos, kMaxFretPositions);  // E4
    TEST_ASSERT_EQUAL(5, n);  // the low E string would need fret 24
    const uint8_t strings[] = {1, 2, 3, 4, 5};
    const uint8_t frets[] = {19, 14, 9, 5, 0};
    const int leds[] = {25, 57, 79, 92, -1};
    for (size_t i = 0; i < n; i++) {
        TEST_ASSERT_EQUAL(strings[i], pos[i].string);
        TEST_ASSERT_EQUAL(frets[i], pos[i].fret);
        TEST_ASSERT_EQUAL(leds[i], pos[i].led);
    }
    TEST_ASSERT_EQUAL(-1, fretLedIndex(g, 0, 0));
    n = fretPositions(g, 86, pos, kMaxFretPositions);  // the top of the neck: one place
    TEST_ASSERT_EQUAL(1, n);
    TEST_ASSERT_EQUAL(5, pos[0].string);
    TEST_ASSERT_EQUAL(22, pos[0].fret);
    TEST_ASSERT_EQUAL(110, pos[0].led);
}

void test_notes_off_the_neck_and_bad_positions_give_nothing() {
    FretProfile g = guitar();
    FretPosition pos[kMaxFretPositions];
    TEST_ASSERT_EQUAL(0, fretPositions(g, 39, pos, kMaxFretPositions));
    TEST_ASSERT_EQUAL(0, fretPositions(g, 87, pos, kMaxFretPositions));
    TEST_ASSERT_EQUAL(0, fretPositions(g, 200, pos, kMaxFretPositions));
    TEST_ASSERT_EQUAL(-1, fretLedIndex(g, 6, 1));
    TEST_ASSERT_EQUAL(-1, fretLedIndex(g, 0, 23));
    // the cap is honoured
    TEST_ASSERT_EQUAL(2, fretPositions(g, 64, pos, 2));
    FretProfile empty{};
    TEST_ASSERT_EQUAL(0, fretLedCount(empty));
    TEST_ASSERT_EQUAL(-1, fretLedIndex(empty, 0, 1));
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_the_shipped_guitar_profile_maps_through_the_parser);
    RUN_TEST(test_rows_run_along_each_string_and_serpentine_turns_every_second_one);
    RUN_TEST(test_reversed_mirrors_the_grid_and_the_offset_stays_first);
    RUN_TEST(test_every_wiring_uses_each_led_once);
    RUN_TEST(test_a_note_lists_every_position_and_an_open_string_lights_nothing);
    RUN_TEST(test_notes_off_the_neck_and_bad_positions_give_nothing);
    return UNITY_END();
}
