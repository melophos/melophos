#include <stdio.h>
#include <string.h>
#include <unity.h>

#include <dirent.h>

#include <map>
#include <string>

#include "keymap.h"
#include "profile.h"

using namespace melophos;

static KeyboardProfile piano88PerKey() {
    return KeyboardProfile{21, 108, 23.5f, LedLayout::PerKey, 0.0f, 0, false};
}

static KeyboardProfile piano88Strip144() {
    return KeyboardProfile{21, 108, 23.5f, LedLayout::Strip, 144.0f, 0, false};
}

void setUp() {}
void tearDown() {}

void test_black_keys() {
    TEST_ASSERT_FALSE(isBlackKey(60));  // C4
    TEST_ASSERT_TRUE(isBlackKey(61));   // C#4
    TEST_ASSERT_FALSE(isBlackKey(64));  // E4
    TEST_ASSERT_TRUE(isBlackKey(70));   // A#4
}

void test_per_key_maps_every_key_once() {
    KeyboardProfile p = piano88PerKey();
    TEST_ASSERT_EQUAL(88, ledCount(p));
    TEST_ASSERT_EQUAL(0, ledIndexForNote(p, 21));
    TEST_ASSERT_EQUAL(39, ledIndexForNote(p, 60));
    TEST_ASSERT_EQUAL(87, ledIndexForNote(p, 108));
}

void test_out_of_range_notes_are_rejected() {
    KeyboardProfile p = piano88PerKey();
    TEST_ASSERT_EQUAL(-1, ledIndexForNote(p, 20));
    TEST_ASSERT_EQUAL(-1, ledIndexForNote(p, 109));
}

void test_strip_144_spans_the_keybed() {
    KeyboardProfile p = piano88Strip144();
    // 52 white keys x 23.5 mm = 1222 mm, at 6.94 mm per LED that is 176 LEDs
    TEST_ASSERT_EQUAL(176, ledCount(p));
    TEST_ASSERT_EQUAL(1, ledIndexForNote(p, 21));
    TEST_ASSERT_EQUAL(174, ledIndexForNote(p, 108));
}

void test_strip_indexes_rise_with_pitch() {
    KeyboardProfile p = piano88Strip144();
    int previous = -1;
    for (int note = 21; note <= 108; note++) {
        int index = ledIndexForNote(p, (uint8_t)note);
        TEST_ASSERT_TRUE(index > previous);
        previous = index;
    }
}

void test_reversed_mirrors_the_bar() {
    KeyboardProfile p = piano88PerKey();
    p.reversed = true;
    TEST_ASSERT_EQUAL(87, ledIndexForNote(p, 21));
    TEST_ASSERT_EQUAL(0, ledIndexForNote(p, 108));
}

void test_an_offset_moves_every_key_up_and_counts_in_the_length() {
    KeyboardProfile p{36, 96, 23.5f, LedLayout::PerKey, 0.0f, 3, false};  // piano-61 with three LEDs skipped
    TEST_ASSERT_EQUAL(64, ledCount(p));
    TEST_ASSERT_EQUAL(3, ledIndexForNote(p, 36));
    TEST_ASSERT_EQUAL(63, ledIndexForNote(p, 96));
}

// reversed mirrors the bar inside its own LEDs: the offset LEDs stay first, at the data line's end
void test_reversed_with_an_offset_keeps_the_offset_first() {
    KeyboardProfile p{36, 96, 23.5f, LedLayout::PerKey, 0.0f, 3, true};
    TEST_ASSERT_EQUAL(63, ledIndexForNote(p, 36));
    TEST_ASSERT_EQUAL(3, ledIndexForNote(p, 96));
    for (int note = 36; note <= 96; note++) {
        int i = ledIndexForNote(p, (uint8_t)note);
        TEST_ASSERT_TRUE(i >= 3 && i < ledCount(p));
    }
}

void test_a_reversed_strip_mirrors_the_strip() {
    KeyboardProfile p = piano88Strip144();
    p.reversed = true;
    TEST_ASSERT_EQUAL(176, ledCount(p));
    TEST_ASSERT_EQUAL(174, ledIndexForNote(p, 21));
    TEST_ASSERT_EQUAL(1, ledIndexForNote(p, 108));
    int previous = 176;
    for (int note = 21; note <= 108; note++) {
        int index = ledIndexForNote(p, (uint8_t)note);
        TEST_ASSERT_TRUE(index < previous);
        previous = index;
    }
}

// a custom profile may start or end on a black key. The two ends are not treated alike, on purpose: the strip
// starts half a white key below a black lowest key (so that key's centre is 11.75 mm in, where a white lowest key's
// would be) and ends on the centre line of a black highest key, with no margin above it. The width here is 5.5
// white keys, 129.25 mm and 19 LEDs, where a symmetric half key above would make it 6, 141 mm and 21. The LED count is
// part of every stored profile's check (the 180 limit is applied again when a record is read back), so a margin added
// now would change which stored profiles still load. The top black key takes the last LED and the clamp in
// ledIndexForNote covers a centre that lands exactly on the end (see the clamp test below)
void test_a_black_lowest_key() {
    KeyboardProfile perKey{22, 30, 23.5f, LedLayout::PerKey, 0.0f, 0, false};  // A#0 to F#1
    TEST_ASSERT_EQUAL(9, ledCount(perKey));
    TEST_ASSERT_EQUAL(0, ledIndexForNote(perKey, 22));
    TEST_ASSERT_EQUAL(8, ledIndexForNote(perKey, 30));
    KeyboardProfile strip{22, 30, 23.5f, LedLayout::Strip, 144.0f, 0, false};
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 11.75f, keyCentreMm(strip, 22));  // half a white key from the edge
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 23.5f, keyCentreMm(strip, 23));   // B0, a whole white key in
    TEST_ASSERT_EQUAL(19, ledCount(strip));                            // 5.5 white keys, 129.25 mm: see above
    TEST_ASSERT_EQUAL(1, ledIndexForNote(strip, 22));
    TEST_ASSERT_EQUAL(3, ledIndexForNote(strip, 23));
    TEST_ASSERT_EQUAL(18, ledIndexForNote(strip, 30));                 // F#1's centre is the strip's end: the last LED
}

// an offset on a strip moves every key up by that many LEDs and adds them to the count. Reversed, the bar mirrors
// inside its own LEDs and the offset LEDs stay first
void test_an_offset_on_a_strip_moves_every_key_and_counts_in_the_length() {
    KeyboardProfile p{21, 108, 23.5f, LedLayout::Strip, 144.0f, 3, false};
    TEST_ASSERT_EQUAL(179, ledCount(p));         // 176 + 3
    TEST_ASSERT_EQUAL(4, ledIndexForNote(p, 21));    // A0: 11.75 mm, LED 1, plus 3
    TEST_ASSERT_EQUAL(82, ledIndexForNote(p, 60));   // C4: 552.25 mm, LED 79, plus 3
    TEST_ASSERT_EQUAL(177, ledIndexForNote(p, 108)); // C8: 1210.25 mm, LED 174, plus 3
    p.reversed = true;
    TEST_ASSERT_EQUAL(179, ledCount(p));
    TEST_ASSERT_EQUAL(177, ledIndexForNote(p, 21));
    TEST_ASSERT_EQUAL(4, ledIndexForNote(p, 108));
    for (int note = 21; note <= 108; note++) {
        int i = ledIndexForNote(p, (uint8_t)note);
        TEST_ASSERT_TRUE(i >= 3 && i < ledCount(p));
    }
}

// middle C on each strip and the black keys next to the ends of the 88 key strip
void test_middle_c_and_the_black_keys_by_the_ends_on_a_strip() {
    KeyboardProfile p88{21, 108, 23.5f, LedLayout::Strip, 144.0f, 0, false};
    KeyboardProfile p61{36, 96, 23.5f, LedLayout::Strip, 144.0f, 0, false};
    KeyboardProfile p76{28, 103, 23.5f, LedLayout::Strip, 144.0f, 0, false};
    TEST_ASSERT_EQUAL(79, ledIndexForNote(p88, 60));   // 23.5 white keys in: 552.25 mm
    TEST_ASSERT_EQUAL(49, ledIndexForNote(p61, 60));   // 14.5: 340.75 mm
    TEST_ASSERT_EQUAL(65, ledIndexForNote(p76, 60));   // 19.5: 458.25 mm
    TEST_ASSERT_EQUAL(3, ledIndexForNote(p88, 22));    // A#0 on the A0-B0 line: 23.5 mm
    TEST_ASSERT_EQUAL(169, ledIndexForNote(p88, 106)); // A#7 on the A7-B7 line: 1175 mm
}

// a black highest key whose centre falls exactly on the end of the strip would round onto the LED after the last
// one: the clamp keeps it on the last LED, which a reversed bar then mirrors to LED 0. 25 mm keys at 40 LEDs a metre
// put one LED under each white key and A#1's centre 8 white keys (200 mm) from the left edge of A0
void test_a_black_highest_key_on_the_end_of_the_strip_takes_the_last_led() {
    KeyboardProfile p{21, 34, 25.0f, LedLayout::Strip, 40.0f, 0, false};
    TEST_ASSERT_EQUAL(8, ledCount(p));
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 200.0f, keyCentreMm(p, 34));
    TEST_ASSERT_EQUAL(7, ledIndexForNote(p, 34));
    TEST_ASSERT_EQUAL(0, ledIndexForNote(p, 21));
    p.reversed = true;
    TEST_ASSERT_EQUAL(0, ledIndexForNote(p, 34));
    TEST_ASSERT_EQUAL(7, ledIndexForNote(p, 21));
    for (int note = 21; note <= 34; note++) {
        int i = ledIndexForNote(p, (uint8_t)note);
        TEST_ASSERT_TRUE(i >= 0 && i < ledCount(p));
    }
}

// profiles/piano-61.json and piano-76.json, laid on a 144 LED per metre strip
void test_the_61_and_76_key_profiles_on_a_strip() {
    KeyboardProfile p61{36, 96, 23.5f, LedLayout::Strip, 144.0f, 0, false};
    TEST_ASSERT_EQUAL(122, ledCount(p61));  // 36 white keys, 846 mm
    TEST_ASSERT_EQUAL(1, ledIndexForNote(p61, 36));
    TEST_ASSERT_EQUAL(120, ledIndexForNote(p61, 96));
    KeyboardProfile p76{28, 103, 23.5f, LedLayout::Strip, 144.0f, 0, false};
    TEST_ASSERT_EQUAL(153, ledCount(p76));  // 45 white keys, 1057.5 mm
    TEST_ASSERT_EQUAL(1, ledIndexForNote(p76, 28));
    TEST_ASSERT_EQUAL(150, ledIndexForNote(p76, 103));
    const KeyboardProfile both[] = {p61, p76};
    for (const KeyboardProfile &p : both) {
        int previous = -1;
        for (int note = p.lowest; note <= p.highest; note++) {
            int index = ledIndexForNote(p, (uint8_t)note);
            TEST_ASSERT_TRUE(index > previous && index < ledCount(p));
            previous = index;
        }
    }
}

// profiles/piano-76.json and piano-61.json as shipped: one LED a key, no offset
void test_the_76_and_61_key_profiles_per_key() {
    KeyboardProfile p76{28, 103, 23.5f, LedLayout::PerKey, 0.0f, 0, false};
    TEST_ASSERT_EQUAL(76, ledCount(p76));
    TEST_ASSERT_EQUAL(0, ledIndexForNote(p76, 28));   // E1
    TEST_ASSERT_EQUAL(32, ledIndexForNote(p76, 60));  // C4
    TEST_ASSERT_EQUAL(75, ledIndexForNote(p76, 103)); // G7
    TEST_ASSERT_EQUAL(-1, ledIndexForNote(p76, 27));
    TEST_ASSERT_EQUAL(-1, ledIndexForNote(p76, 104));
    KeyboardProfile p61{36, 96, 23.5f, LedLayout::PerKey, 0.0f, 0, false};
    TEST_ASSERT_EQUAL(61, ledCount(p61));
    TEST_ASSERT_EQUAL(0, ledIndexForNote(p61, 36));   // C2
    TEST_ASSERT_EQUAL(24, ledIndexForNote(p61, 60));  // C4
    TEST_ASSERT_EQUAL(60, ledIndexForNote(p61, 96));  // C7
}

static std::string slurp(const std::string &path) {
    std::string s;
    FILE *f = fopen(path.c_str(), "rb");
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

// every keyboard profile in profiles/, read through the hub's own parser, needs the LEDs it says and maps every key
// in its range to its own LED inside the bar. A new keyboard profile fails here until it has a line in the table
void test_every_shipped_keyboard_profile_maps_through_the_parser() {
    const std::map<std::string, int> expected = {
        {"piano-88", 88}, {"piano-88-strip-144", 176}, {"piano-76", 76}, {"piano-61", 61}};
    DIR *dir = opendir("../profiles");
    TEST_ASSERT_NOT_NULL(dir);
    size_t keyboards = 0;
    while (struct dirent *entry = readdir(dir)) {
        std::string name = entry->d_name;
        if (name.size() < 6 || name.compare(name.size() - 5, 5, ".json") != 0 || name == "schema.json") {
            continue;
        }
        std::string text = slurp("../profiles/" + name);
        Profile p;
        ProfileResult r = parseProfile(text.data(), text.size(), p);
        TEST_ASSERT_TRUE_MESSAGE(r.ok, (name + ": " + r.message).c_str());
        if (p.type != ProfileType::Keyboard) {
            continue;
        }
        keyboards++;
        std::string stem = name.substr(0, name.size() - 5);
        TEST_ASSERT_TRUE_MESSAGE(expected.count(stem) == 1, ("no expected LED count for " + name).c_str());
        KeyboardProfile k = toKeyboardProfile(p);
        TEST_ASSERT_EQUAL_MESSAGE(expected.at(stem), ledCount(k), name.c_str());
        TEST_ASSERT_EQUAL_MESSAGE(expected.at(stem), profileLedCount(p), name.c_str());
        int previous = -1;
        for (int note = k.lowest; note <= k.highest; note++) {
            int i = ledIndexForNote(k, (uint8_t)note);
            TEST_ASSERT_TRUE_MESSAGE(i > previous && i >= k.offset && i < ledCount(k), name.c_str());
            previous = i;
        }
    }
    closedir(dir);
    TEST_ASSERT_EQUAL(expected.size(), keyboards);
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_black_keys);
    RUN_TEST(test_per_key_maps_every_key_once);
    RUN_TEST(test_out_of_range_notes_are_rejected);
    RUN_TEST(test_strip_144_spans_the_keybed);
    RUN_TEST(test_strip_indexes_rise_with_pitch);
    RUN_TEST(test_reversed_mirrors_the_bar);
    RUN_TEST(test_an_offset_moves_every_key_up_and_counts_in_the_length);
    RUN_TEST(test_reversed_with_an_offset_keeps_the_offset_first);
    RUN_TEST(test_a_reversed_strip_mirrors_the_strip);
    RUN_TEST(test_a_black_lowest_key);
    RUN_TEST(test_the_61_and_76_key_profiles_on_a_strip);
    RUN_TEST(test_an_offset_on_a_strip_moves_every_key_and_counts_in_the_length);
    RUN_TEST(test_middle_c_and_the_black_keys_by_the_ends_on_a_strip);
    RUN_TEST(test_a_black_highest_key_on_the_end_of_the_strip_takes_the_last_led);
    RUN_TEST(test_the_76_and_61_key_profiles_per_key);
    RUN_TEST(test_every_shipped_keyboard_profile_maps_through_the_parser);
    return UNITY_END();
}
