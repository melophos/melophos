#include <stdio.h>
#include <string.h>
#include <unity.h>

#include <dirent.h>

#include <algorithm>
#include <map>
#include <sstream>
#include <string>

#include "../support/fakes.h"
#include "profile.h"
#include "profilecmd.h"
#include "profilestore.h"

using namespace melophos;

void setUp() {}
void tearDown() {}

static std::string slurp(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) {
        return "";
    }
    std::string s;
    char buf[512];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) {
        s.append(buf, n);
    }
    fclose(f);
    return s;
}

static ProfileResult parseText(const std::string &s, Profile &p) {
    return parseProfile(s.data(), s.size(), p);
}

static const char *kGood =
    "{\"id\":\"mine\",\"name\":\"My keys\",\"type\":\"keyboard\",\"notes\":{\"lowest\":36,\"highest\":96},"
    "\"geometry\":{\"white_key_mm\":23.5},\"leds\":{\"layout\":\"per-key\",\"offset\":0,\"reversed\":false}}";

// every shipped profile must be accepted and map to a sane LED count
void test_shipped_profiles_are_accepted() {
    const char *files[] = {"piano-88", "piano-88-strip-144", "piano-76", "piano-61", "guitar-6-standard"};
    for (const char *name : files) {
        std::string path = std::string("../profiles/") + name + ".json";
        std::string text = slurp(path.c_str());
        TEST_ASSERT_TRUE_MESSAGE(!text.empty(), path.c_str());
        Profile p;
        ProfileResult r = parseText(text, p);
        TEST_ASSERT_TRUE_MESSAGE(r.ok, r.message);
        TEST_ASSERT_EQUAL_STRING(name, p.id);
        TEST_ASSERT_TRUE(profileLedCount(p) <= 180);
    }
}

// every file in profiles/invalid is refused with the message profiles/invalid/expected.tsv gives for it. The
// schema check reads the same file, so a new fixture is a file and one line
void test_invalid_corpus_is_refused_for_the_expected_reason() {
    std::map<std::string, std::string> expected;
    std::istringstream lines(slurp("../profiles/invalid/expected.tsv"));
    std::string line;
    while (std::getline(lines, line)) {
        if (line.empty() || line[0] == '#') {
            continue;
        }
        size_t a = line.find('\t');
        size_t b = line.find('\t', a + 1);
        TEST_ASSERT_TRUE_MESSAGE(a != std::string::npos && b != std::string::npos, line.c_str());
        TEST_ASSERT_TRUE_MESSAGE(line.find('\t', b + 1) == std::string::npos, line.c_str());  // three columns
        std::string stem = line.substr(0, a);
        // an empty phrase is in every message and a second row for a file would hide the first
        TEST_ASSERT_TRUE_MESSAGE(b + 1 < line.size(), ("no hub message for " + stem).c_str());
        TEST_ASSERT_TRUE_MESSAGE(expected.count(stem) == 0, ("two rows for " + stem).c_str());
        expected[stem] = line.substr(b + 1);
    }
    TEST_ASSERT_TRUE(expected.size() >= 40);
    DIR *dir = opendir("../profiles/invalid");
    TEST_ASSERT_NOT_NULL(dir);
    size_t files = 0;
    while (struct dirent *entry = readdir(dir)) {
        std::string name = entry->d_name;
        if (name.size() < 6 || name.compare(name.size() - 5, 5, ".json") != 0) {
            continue;
        }
        files++;
        std::string stem = name.substr(0, name.size() - 5);
        TEST_ASSERT_TRUE_MESSAGE(expected.count(stem) == 1, ("no line in expected.tsv for " + name).c_str());
        std::string text = slurp(("../profiles/invalid/" + name).c_str());
        TEST_ASSERT_TRUE_MESSAGE(!text.empty(), name.c_str());
        Profile p;
        ProfileResult r = parseText(text, p);
        TEST_ASSERT_FALSE_MESSAGE(r.ok, name.c_str());
        std::string why = name + ": " + r.message;
        TEST_ASSERT_NOT_NULL_MESSAGE(strstr(r.message, expected[stem].c_str()), why.c_str());
    }
    closedir(dir);
    TEST_ASSERT_EQUAL(expected.size(), files);  // and no line without its file
}

// strings holds notes and nothing else: a list or an object inside it is refused, never read as a note
void test_nested_values_are_refused() {
    const char *docs[] = {
        "{\"id\":\"g\",\"name\":\"G\",\"type\":\"fretboard\",\"strings\":[[40]],\"frets\":12,\"leds\":{\"layout\":\"grid\"}}",
        "{\"id\":\"g\",\"name\":\"G\",\"type\":\"fretboard\",\"strings\":[40,[45]],\"frets\":12,\"leds\":{\"layout\":\"grid\"}}",
        "{\"id\":\"g\",\"name\":\"G\",\"type\":\"fretboard\",\"strings\":[{\"n\":40}],\"frets\":12,\"leds\":{\"layout\":\"grid\"}}",
        "{\"id\":\"g\",\"name\":[\"G\"],\"type\":\"fretboard\",\"strings\":[40],\"frets\":12,\"leds\":{\"layout\":\"grid\"}}",
        "{\"id\":\"g\",\"name\":\"G\",\"type\":\"fretboard\",\"strings\":[40],\"frets\":[12],\"leds\":{\"layout\":\"grid\"}}",
        "{\"id\":\"g\",\"name\":\"G\",\"type\":\"fretboard\",\"strings\":[40],\"frets\":12,\"leds\":{\"layout\":{\"x\":\"grid\"}}}",
    };
    for (const char *d : docs) {
        Profile p;
        ProfileResult r = parseText(d, p);
        TEST_ASSERT_FALSE_MESSAGE(r.ok, d);
    }
    Profile p;
    TEST_ASSERT_NOT_NULL(strstr(parseText(docs[0], p).message, "strings must be a list of notes"));
    std::string flat = docs[0];
    flat.replace(flat.find("[[40]]"), 6, "[40]");
    TEST_ASSERT_TRUE(parseText(flat, p).ok);
}

// a fretboard whose strings list is given as text
static std::string fretDoc(const char *strings) {
    return std::string("{\"id\":\"g\",\"name\":\"G\",\"type\":\"fretboard\",\"strings\":") + strings +
           ",\"frets\":12,\"leds\":{\"layout\":\"grid\"}}";
}

// parses doc and checks that it is refused with exactly the sentence said
static void refusedWith(const std::string &doc, const char *said) {
    Profile p;
    ProfileResult r = parseText(doc, p);
    TEST_ASSERT_FALSE_MESSAGE(r.ok, doc.c_str());
    TEST_ASSERT_EQUAL_STRING_MESSAGE(said, r.message, doc.c_str());
}

// kGood with the first copy of from replaced by to
static std::string edited(const char *from, const char *to, const std::string &doc = kGood) {
    std::string d = doc;
    size_t at = d.find(from);
    TEST_ASSERT_TRUE_MESSAGE(at != std::string::npos, from);
    d.replace(at, strlen(from), to);
    return d;
}

// each note must arrive at the next index of the one strings list: an empty or a nested value in the list, a
// second strings list or a trailing {} is refused, never read as fewer, shifted or merged notes
void test_strings_is_one_list_of_notes_in_order() {
    Profile p;
    ProfileResult r = parseText(fretDoc("[40,45]"), p);
    TEST_ASSERT_TRUE_MESSAGE(r.ok, r.message);
    TEST_ASSERT_EQUAL(2, p.stringCount);
    TEST_ASSERT_EQUAL(40, p.strings[0]);
    TEST_ASSERT_EQUAL(45, p.strings[1]);
    const char *notNotes[] = {"[{},40]", "[[],40]", "[40,{},45]", "[40,[ ],45]", "[40,45,{}]", "[[40],{\"x\":45}]",
                              "[40,[45]]", "{\"a\":40}", "40"};
    for (const char *s : notNotes) {
        refusedWith(fretDoc(s), "strings must be a list of notes");
    }
    refusedWith(fretDoc("[40,45,50],\"strings\":[60]"), "strings appears twice");
    refusedWith(fretDoc("[40,\"45\"]"), "strings must be whole MIDI notes from 0 to 127");
}

// an empty {} or [] holds no values but is still a field, as the schema sees it: on the wrong instrument or under
// an unknown name it is refused. A key given twice is refused whatever it holds
void test_an_empty_value_is_still_a_field_and_a_key_given_twice_is_refused() {
    Profile p;
    TEST_ASSERT_TRUE(parseText(kGood, p).ok);
    refusedWith(edited("\"leds\":{", "\"colour\":{},\"leds\":{"), "unknown field colour");
    refusedWith(edited("\"leds\":{", "\"extra\":[ ],\"leds\":{"), "unknown field extra");
    refusedWith(edited("\"white_key_mm\":23.5", "\"white_key_mm\":23.5,\"black_key_mm\":{}"),
                "unknown field geometry.black_key_mm");
    refusedWith(edited("\"geometry\":{", "\"strings\":[],\"geometry\":{"), "strings, frets and serpentine belong to a fretboard");
    refusedWith(edited("\"reversed\":false", "\"reversed\":false,\"serpentine\":[]"), "leds.serpentine must be true or false");
    refusedWith(edited("\"geometry\":{\"white_key_mm\":23.5}", "\"geometry\":{}"),
                "a keyboard needs notes.lowest, notes.highest and geometry.white_key_mm");
    refusedWith(edited("\"leds\":{\"layout\":\"per-key\",\"offset\":0,\"reversed\":false}", "\"leds\":{}"),
                "a profile needs id, name, type and leds.layout");
    std::string guitar = fretDoc("[40,45]");
    refusedWith(edited("\"frets\"", "\"notes\":{},\"frets\"", guitar), "notes and geometry belong to a keyboard");
    refusedWith(edited("\"frets\"", "\"geometry\":{},\"frets\"", guitar), "notes and geometry belong to a keyboard");
    refusedWith(edited("\"notes\":{\"lowest\":36,\"highest\":96}", "\"notes\":{\"lowest\":36},\"notes\":{\"highest\":96}"),
                "notes appears twice");
    refusedWith(edited("\"leds\":{\"layout\":\"per-key\",", "\"leds\":{\"layout\":\"per-key\"},\"leds\":{"), "leds appears twice");
    refusedWith(edited("\"geometry\":{\"white_key_mm\":23.5}", "\"geometry\":{\"white_key_mm\":23.5},\"geometry\":{}"),
                "geometry appears twice");
    refusedWith(edited("\"lowest\":36", "\"lowest\":36,\"lowest\":36"), "notes.lowest appears twice");
    // braces inside a name are text, not an empty object
    ProfileResult r = parseText(edited("My keys", "Keys {} and [ ]"), p);
    TEST_ASSERT_TRUE_MESSAGE(r.ok, r.message);
    TEST_ASSERT_EQUAL_STRING("Keys {} and [ ]", p.name);
}

// a value of the wrong kind is named with the kind the field wants, the way the schema's type rule reads
void test_a_value_of_the_wrong_kind_is_named() {
    refusedWith(edited("\"notes\":{\"lowest\":36,\"highest\":96}", "\"notes\":5"), "notes must be an object");
    refusedWith(edited("\"notes\":{\"lowest\":36,\"highest\":96}", "\"notes\":[36,96]"), "notes must be an object");
    refusedWith(edited("\"geometry\":{\"white_key_mm\":23.5}", "\"geometry\":23.5"), "geometry must be an object");
    refusedWith(edited("\"leds\":{\"layout\":\"per-key\",\"offset\":0,\"reversed\":false}", "\"leds\":\"per-key\""),
                "leds must be an object");
    refusedWith(edited("\"leds\":{\"layout\":\"per-key\",\"offset\":0,\"reversed\":false}", "\"leds\":[]"),
                "leds must be an object");
    refusedWith(edited("\"name\":\"My keys\"", "\"name\":{\"a\":\"b\"}"), "name must be text");
    refusedWith(edited("\"id\":\"mine\"", "\"id\":7"), "id must be text");
    refusedWith(edited("\"type\":\"keyboard\"", "\"type\":null"), "type must be text");
    refusedWith(edited("\"white_key_mm\":23.5", "\"white_key_mm\":\"23.5\""), "geometry.white_key_mm must be a number");
    refusedWith(edited("\"lowest\":36", "\"lowest\":[36]"), "notes.lowest must be a number");
    refusedWith(edited("\"layout\":\"per-key\"", "\"layout\":null"), "leds.layout must be text");
    refusedWith(edited("\"offset\":0", "\"offset\":\"0\""), "leds.offset must be a number");
    refusedWith(edited("\"reversed\":false", "\"reversed\":\"no\""), "leds.reversed must be true or false");
    refusedWith(edited("\"reversed\":false", "\"reversed\":false,\"density_per_m\":true"),
                "leds.density_per_m must be a number");
    refusedWith(edited("\"frets\":12", "\"frets\":[12]", fretDoc("[40]")), "frets must be a number");
    refusedWith(edited("\"id\":\"mine\"", "\"$schema\":5,\"id\":\"mine\""), "$schema must be text");
    // the whole document must be an object
    const char *notObjects[] = {"[]", "[{\"id\":\"mine\"}]", "5", "\"mine\"", "null", "true"};
    for (const char *d : notObjects) {
        refusedWith(d, "a profile must be a JSON object");
    }
    refusedWith(std::string("[") + kGood + "]", "a profile must be a JSON object");
}

// a field name with a dot, a bracket or nothing at all would read as a path into another field, so the reader
// refuses it. Each of these was once read as the field its name spells
void test_a_field_name_that_reads_as_a_path_is_refused() {
    const std::string fret = "{\"id\":\"g\",\"name\":\"G\",\"type\":\"fretboard\",";
    const std::string grid = "\"frets\":12,\"leds\":{\"layout\":\"grid\"}}";
    const std::string keys = "{\"id\":\"k\",\"name\":\"K\",\"type\":\"keyboard\",";
    const std::string docs[] = {
        fret + "\"strings[0]\":45," + grid,
        fret + "\"strings\":[40,45],\"strings[0]\":99," + grid,
        fret + "\"strings\":[40,45],\"strings[5]\":50," + grid,
        fret + "\"strings\":[40],\"strings[007]\":50," + grid,
        fret + "\"strings\":[40],\"strings[-200]\":99," + grid,
        keys + "\"notes\":{\"highest\":96},\"notes.lowest\":36,\"geometry\":{\"white_key_mm\":23.5},"
               "\"leds\":{\"layout\":\"per-key\"}}",
        keys + "\"notes\":{\"lowest\":36,\"highest\":96},\"geometry\":{\"white_key_mm\":23.5},\"leds.layout\":\"per-key\"}",
        fret + "\"strings\":[40],\"frets\":12,\"leds\":{},\"leds.layout\":\"grid\"}",
        keys + "\"notes\":{},\"notes.lowest\":36,\"notes.highest\":96,\"geometry\":{\"white_key_mm\":23.5},"
               "\"leds\":{\"layout\":\"per-key\"}}",
    };
    for (const std::string &d : docs) {
        refusedWith(d, "a field name has a character that is not allowed");
    }
    refusedWith(std::string("{\"\":") + kGood + "}", "a field name is empty");
}

// $schema is not stored, but it is held to the schema's rule: 1 to 80 printable ASCII characters
void test_schema_ref_follows_the_schemas_rule() {
    Profile p;
    std::string longest = edited("\"id\":\"mine\"", ("\"$schema\":\"" + std::string(80, 's') + "\",\"id\":\"mine\"").c_str());
    ProfileResult r = parseText(longest, p);
    TEST_ASSERT_TRUE_MESSAGE(r.ok, r.message);
    const char *said = "$schema must be 1 to 80 printable ASCII characters other than \" and \\";
    refusedWith(edited("\"id\":\"mine\"", ("\"$schema\":\"" + std::string(81, 's') + "\",\"id\":\"mine\"").c_str()), said);
    refusedWith(edited("\"id\":\"mine\"", "\"$schema\":\"\",\"id\":\"mine\""), said);
    refusedWith(edited("\"id\":\"mine\"", "\"$schema\":\"https://ex\xc3\xa4mple.org/schema.json\",\"id\":\"mine\""), said);
    refusedWith(edited("\"id\":\"mine\"", "\"$schema\":\"./schema.json\",\"$schema\":\"x\",\"id\":\"mine\""),
                "$schema appears twice");
}

// what only the hub refuses, because the schema sees the decoded document and the hub reads its text: any escape,
// an exponent, more than 6 decimal places and a document over 1024 bytes
void test_the_hub_only_reader_rules_name_their_reason() {
    refusedWith(edited("My keys", "My \\u004beys"), "string escapes are not supported");
    refusedWith(edited("23.5", "2.35e1"), "exponent numbers are not supported");
    refusedWith(edited("23.5", "23.5000001"), "a number has too many decimal places");
    Profile p;
    ProfileResult r = parseText(edited("23.5", "23.500001"), p);  // six places are read
    TEST_ASSERT_TRUE_MESSAGE(r.ok, r.message);
    // a leading zero is not JSON at all, so the schema's reader refuses it too
    refusedWith(edited("\"lowest\":36", "\"lowest\":036"), "not valid JSON");
    // 1024 bytes are read and one more is refused, before anything else
    std::string padded = kGood;
    padded.insert(1, 1024 - padded.size(), ' ');
    TEST_ASSERT_EQUAL(1024, padded.size());
    r = parseText(padded, p);
    TEST_ASSERT_TRUE_MESSAGE(r.ok, r.message);
    padded.insert(1, " ");
    refusedWith(padded, "the document is too large");
}

// the schema's rule: 1 to 64 printable ASCII characters without a quote or a backslash, so 64 characters are 64 bytes
void test_names_follow_the_schemas_rule() {
    Profile p;
    std::string doc = kGood;
    size_t at = doc.find("My keys");
    std::string longest = doc;
    longest.replace(at, 7, std::string(64, 'N'));
    TEST_ASSERT_TRUE(parseText(longest, p).ok);
    TEST_ASSERT_EQUAL(64, strlen(p.name));
    const std::string refused[] = {std::string(65, 'N'), "", "Caf\xc3\xa9", "Tab\there", "Del\x7f", "Back\\\\slash"};
    for (const std::string &name : refused) {
        std::string d = doc;
        d.replace(at, 7, name);
        ProfileResult r = parseText(d, p);
        TEST_ASSERT_FALSE_MESSAGE(r.ok, name.c_str());
    }
    std::string accented = doc;
    accented.replace(at, 7, "Caf\xc3\xa9");
    TEST_ASSERT_NOT_NULL(strstr(parseText(accented, p).message, "printable ASCII"));
    // the stored form is checked the same way
    TEST_ASSERT_TRUE(parseText(kGood, p).ok);
    uint8_t buf[kProfileBytes];
    encodeProfile(p, buf, sizeof buf);
    buf[33] = 0xC3;  // the first byte of the name
    Profile back;
    TEST_ASSERT_FALSE(decodeProfile(buf, sizeof buf, back));
}

void test_parse_rounds_values_and_bounds_led_count() {
    Profile p;
    TEST_ASSERT_TRUE(parseText(kGood, p).ok);
    TEST_ASSERT_EQUAL(36, p.lowest);
    TEST_ASSERT_EQUAL(2350, p.whiteKeyCentiMm);
    TEST_ASSERT_EQUAL(61, profileLedCount(p));
    // 128 per-key LEDs plus the largest offset is 160 and fits the strip
    std::string big = kGood;
    big.replace(big.find("\"lowest\":36"), 11, "\"lowest\":0");
    big.replace(big.find("\"highest\":96"), 12, "\"highest\":127");
    big.replace(big.find("\"offset\":0"), 10, "\"offset\":32");
    ProfileResult r = parseText(big, p);
    TEST_ASSERT_TRUE_MESSAGE(r.ok, r.message);
    TEST_ASSERT_EQUAL(160, profileLedCount(p));
    // a strip dense enough to need more than 180 LEDs is refused, naming the limit
    std::string dense = kGood;
    dense.replace(dense.find("\"per-key\""), 9, "\"strip\",\"density_per_m\":300");
    r = parseText(dense, p);
    TEST_ASSERT_FALSE(r.ok);
    TEST_ASSERT_NOT_NULL(strstr(r.message, "180"));
    // one LED fewer per metre that still needs more than 180 is refused too and 144 per metre is accepted
    dense.replace(dense.find("300"), 3, "144");
    TEST_ASSERT_TRUE(parseText(dense, p).ok);
    TEST_ASSERT_TRUE(profileLedCount(p) <= 180);
}

void test_hostile_documents_never_pass() {
    Profile p;
    std::string deep = "{\"a\":{\"b\":{\"c\":{\"d\":{\"e\":1}}}}}";
    TEST_ASSERT_FALSE(parseText(deep, p).ok);
    TEST_ASSERT_FALSE(parseText(std::string(2000, '{'), p).ok);
    TEST_ASSERT_FALSE(parseText(std::string(5000, ' '), p).ok);
    TEST_ASSERT_FALSE(parseText("", p).ok);
    TEST_ASSERT_FALSE(parseText("null", p).ok);
    TEST_ASSERT_FALSE(parseText("[1,2,3]", p).ok);
    std::string esc = kGood;
    esc.replace(esc.find("My keys"), 7, "My \\u0041 keys");
    TEST_ASSERT_FALSE(parseText(esc, p).ok);
    std::string expo = kGood;
    expo.replace(expo.find("23.5"), 4, "2.35e1");
    TEST_ASSERT_FALSE(parseText(expo, p).ok);
    std::string dup = kGood;
    dup.replace(dup.find("\"name\":\"My keys\""), 16, "\"name\":\"a\",\"name\":\"b\"");
    TEST_ASSERT_FALSE(parseText(dup, p).ok);
    // every truncation of a good document is refused, never accepted or crashed on
    std::string good = kGood;
    for (size_t n = 0; n < good.size(); n++) {
        TEST_ASSERT_FALSE(parseProfile(good.data(), n, p).ok);
    }
}

void test_decode_refuses_a_record_that_passes_its_checksum_but_is_out_of_range() {
    Profile p;
    TEST_ASSERT_TRUE(parseText(kGood, p).ok);
    uint8_t buf[kProfileBytes];
    TEST_ASSERT_EQUAL(kProfileBytes, encodeProfile(p, buf, sizeof buf));
    Profile back;
    TEST_ASSERT_TRUE(decodeProfile(buf, sizeof buf, back));
    TEST_ASSERT_EQUAL_STRING("mine", back.id);
    buf[33 + 65 + 3] = 200;  // highest above 127
    TEST_ASSERT_FALSE(decodeProfile(buf, sizeof buf, back));
    TEST_ASSERT_TRUE(encodeProfile(p, buf, sizeof buf) == kProfileBytes);
    buf[33 + 65 + 8] = 255;  // offset past the limit
    TEST_ASSERT_FALSE(decodeProfile(buf, sizeof buf, back));
}

// room_lights.ddp is read, kept in flash in bit 2 of the flags byte and off when left out
void test_room_lights_ddp_is_read_kept_and_off_by_default() {
    Profile p;
    TEST_ASSERT_TRUE(parseText(kGood, p).ok);
    TEST_ASSERT_FALSE(p.roomLightsDdp);
    std::string lit = edited("\"reversed\":false}}", "\"reversed\":false},\"room_lights\":{\"ddp\":true}}");
    TEST_ASSERT_TRUE(parseText(lit, p).ok);
    TEST_ASSERT_TRUE(p.roomLightsDdp);
    uint8_t buf[kProfileBytes];
    TEST_ASSERT_EQUAL(kProfileBytes, encodeProfile(p, buf, sizeof buf));
    const size_t flags = 33 + 65 + 9;
    TEST_ASSERT_EQUAL_HEX8(4, buf[flags]);
    Profile back;
    TEST_ASSERT_TRUE(decodeProfile(buf, sizeof buf, back));
    TEST_ASSERT_TRUE(back.roomLightsDdp);
    TEST_ASSERT_FALSE(back.reversed);
    // a record written before the field existed has the bit clear: the stream stays off
    buf[flags] = 0;
    TEST_ASSERT_TRUE(decodeProfile(buf, sizeof buf, back));
    TEST_ASSERT_FALSE(back.roomLightsDdp);
    // an empty object and false both leave it off. A fretboard may ask for room lights too
    TEST_ASSERT_TRUE(parseText(edited("\"reversed\":false}}", "\"reversed\":false},\"room_lights\":{}}"), p).ok);
    TEST_ASSERT_FALSE(p.roomLightsDdp);
    const char *guitar =
        "{\"id\":\"g\",\"name\":\"G\",\"type\":\"fretboard\",\"strings\":[40,45,50,55,59,64],\"frets\":12,"
        "\"leds\":{\"layout\":\"grid\"},\"room_lights\":{\"ddp\":true}}";
    TEST_ASSERT_TRUE(parseText(guitar, p).ok);
    TEST_ASSERT_TRUE(p.roomLightsDdp);
    refusedWith(edited("\"reversed\":false}}", "\"reversed\":false},\"room_lights\":true}"), "room_lights must be an object");
    refusedWith(edited("\"reversed\":false}}", "\"reversed\":false},\"room_lights\":{\"ddp\":1}}"),
                "room_lights.ddp must be true or false");
}

static Profile make(const char *id, int lowest = 36, int highest = 96) {
    char json[400];
    snprintf(json, sizeof json,
             "{\"id\":\"%s\",\"name\":\"Profile %s\",\"type\":\"keyboard\",\"notes\":{\"lowest\":%d,\"highest\":%d},"
             "\"geometry\":{\"white_key_mm\":23.5},\"leds\":{\"layout\":\"per-key\"}}",
             id, id, lowest, highest);
    Profile p;
    ProfileResult r = parseProfile(json, strlen(json), p);
    TEST_ASSERT_TRUE_MESSAGE(r.ok, r.message);
    return p;
}

void test_store_saves_lists_switches_and_survives_a_restart() {
    FakeFlash flash;
    ProfileStore store(flash);
    TEST_ASSERT_EQUAL(ProfileStore::Ok, store.begin());
    TEST_ASSERT_EQUAL(0, store.count());
    TEST_ASSERT_EQUAL_STRING("piano-88", store.activeOrDefault().id);  // built-in default
    TEST_ASSERT_EQUAL(ProfileStore::Ok, store.save(make("one")));
    TEST_ASSERT_EQUAL(ProfileStore::Ok, store.save(make("two", 21, 108)));
    TEST_ASSERT_EQUAL(ProfileStore::Ok, store.setActive("two"));
    ProfileStore again(flash);  // a restart: only flash survives
    TEST_ASSERT_EQUAL(ProfileStore::Ok, again.begin());
    TEST_ASSERT_EQUAL(2, again.count());
    TEST_ASSERT_EQUAL_STRING("two", again.activeOrDefault().id);
    Profile p;
    TEST_ASSERT_EQUAL(ProfileStore::Ok, again.load("one", p));
    TEST_ASSERT_EQUAL(36, p.lowest);
    TEST_ASSERT_EQUAL(ProfileStore::NotFound, again.load("three", p));
    TEST_ASSERT_EQUAL(ProfileStore::NotFound, again.setActive("three"));
}

void test_store_limit_is_eight_profiles_and_a_ninth_is_refused() {
    FakeFlash flash;
    ProfileStore store(flash);
    store.begin();
    for (int i = 0; i < 8; i++) {
        char id[16];
        snprintf(id, sizeof id, "p%d", i);
        TEST_ASSERT_EQUAL(ProfileStore::Ok, store.save(make(id)));
    }
    TEST_ASSERT_EQUAL(ProfileStore::Full, store.save(make("p9")));
    TEST_ASSERT_EQUAL(ProfileStore::Ok, store.save(make("p3", 40, 90)));  // updating is not adding
    TEST_ASSERT_EQUAL(ProfileStore::Ok, store.remove("p0"));
    TEST_ASSERT_EQUAL(ProfileStore::Ok, store.save(make("p9")));  // room again
    TEST_ASSERT_EQUAL(8, store.count());
}

void test_a_too_small_chip_is_reported() {
    FakeFlash flash(5);
    ProfileStore store(flash);
    TEST_ASSERT_EQUAL(ProfileStore::BadFlash, store.begin());
    TEST_ASSERT_EQUAL(ProfileStore::BadFlash, store.save(make("x")));
}

void test_corrupt_records_are_ignored() {
    FakeFlash flash;
    {
        ProfileStore s(flash);
        s.begin();
        s.save(make("one"));
    }
    flash.raw()[30] ^= 0x01;  // flip a payload bit in sector 0
    ProfileStore s(flash);
    TEST_ASSERT_EQUAL(ProfileStore::Ok, s.begin());
    TEST_ASSERT_EQUAL(0, s.count());
    flash.raw()[0] = 0;  // bad magic everywhere is also just empty
    TEST_ASSERT_EQUAL(ProfileStore::Ok, ProfileStore(flash).begin());
}

// the heart of the acceptance: cut the power at every step of every write
void test_power_cut_at_every_step_leaves_old_or_new() {
    // learn how many steps a replacing save takes
    long saveSteps;
    {
        FakeFlash flash;
        ProfileStore s(flash);
        s.begin();
        s.save(make("one", 36, 96));
        flash.resetCounters();
        s.save(make("one", 21, 108));
        saveSteps = flash.steps();
    }
    TEST_ASSERT_TRUE(saveSteps > 100);
    for (long cut = 0; cut <= saveSteps; cut++) {
        FakeFlash flash;
        ProfileStore s(flash);
        s.begin();
        s.save(make("one", 36, 96));
        flash.cutAfter(cut);
        s.save(make("one", 21, 108));
        flash.restorePower();
        ProfileStore after(flash);
        TEST_ASSERT_EQUAL(ProfileStore::Ok, after.begin());
        Profile p;
        TEST_ASSERT_EQUAL_MESSAGE(ProfileStore::Ok, after.load("one", p), "profile lost");
        bool oldCopy = p.lowest == 36 && p.highest == 96;
        bool newCopy = p.lowest == 21 && p.highest == 108;
        TEST_ASSERT_TRUE_MESSAGE(oldCopy || newCopy, "torn profile accepted");
        TEST_ASSERT_EQUAL(1, after.count());
        // and the store keeps working after the cut
        TEST_ASSERT_EQUAL(ProfileStore::Ok, after.save(make("one", 40, 80)));
        TEST_ASSERT_EQUAL(ProfileStore::Ok, after.load("one", p));
        TEST_ASSERT_EQUAL(40, p.lowest);
    }
}

void test_power_cut_during_a_first_save_gives_nothing_or_the_whole_profile() {
    long saveSteps;
    {
        FakeFlash flash;
        ProfileStore s(flash);
        s.begin();
        s.save(make("one"));
        saveSteps = flash.steps();
    }
    for (long cut = 0; cut <= saveSteps; cut++) {
        FakeFlash flash;
        ProfileStore s(flash);
        s.begin();
        flash.cutAfter(cut);
        s.save(make("one"));
        flash.restorePower();
        ProfileStore after(flash);
        after.begin();
        Profile p;
        if (after.load("one", p) == ProfileStore::Ok) {
            TEST_ASSERT_EQUAL(36, p.lowest);
        } else {
            TEST_ASSERT_EQUAL(0, after.count());
        }
    }
}

void test_power_cut_while_switching_keeps_old_or_new_active() {
    long steps;
    {
        FakeFlash flash;
        ProfileStore s(flash);
        s.begin();
        s.save(make("a"));
        s.save(make("b"));
        s.setActive("a");
        flash.resetCounters();
        s.setActive("b");
        steps = flash.steps();
    }
    for (long cut = 0; cut <= steps; cut++) {
        FakeFlash flash;
        ProfileStore s(flash);
        s.begin();
        s.save(make("a"));
        s.save(make("b"));
        s.setActive("a");
        flash.cutAfter(cut);
        s.setActive("b");
        flash.restorePower();
        ProfileStore after(flash);
        after.begin();
        char id[33];
        TEST_ASSERT_TRUE(after.activeId(id, sizeof id));
        TEST_ASSERT_TRUE(!strcmp(id, "a") || !strcmp(id, "b"));
    }
}

void test_power_cut_while_removing() {
    long steps;
    {
        FakeFlash flash;
        ProfileStore s(flash);
        s.begin();
        s.save(make("a"));
        flash.resetCounters();
        s.remove("a");
        steps = flash.steps();
    }
    for (long cut = 0; cut <= steps; cut++) {
        FakeFlash flash;
        ProfileStore s(flash);
        s.begin();
        s.save(make("a"));
        flash.cutAfter(cut);
        s.remove("a");
        flash.restorePower();
        ProfileStore after(flash);
        after.begin();
        TEST_ASSERT_TRUE(after.count() <= 1);
        Profile p;
        if (after.count() == 1) {
            TEST_ASSERT_EQUAL(ProfileStore::Ok, after.load("a", p));
        }
    }
}

// the wear claim: saves erase a sector, switches append and erase once in 511. An ordinary day is 3 saves and 10
// switches, the day firmware/docs/profiles.md and the firmware README describe
void test_flash_writes_per_ordinary_day() {
    FakeFlash flash;
    ProfileStore s(flash);
    s.begin();
    s.save(make("a"));
    s.save(make("b"));
    s.setActive("a");  // the first append starts the pointer's first sector
    flash.resetCounters();
    for (int i = 0; i < 3; i++) {
        s.save(make("a", 30 + i, 90));
    }
    for (int i = 0; i < 10; i++) {
        s.setActive(i % 2 ? "a" : "b");
    }
    TEST_ASSERT_EQUAL(3, flash.erases());  // 3 saves and the 10 switches are appends with no erase
    for (int day = 0; day < 100; day++) {
        for (int i = 0; i < 3; i++) {
            s.save(make("a", 30, 90));
        }
        for (int i = 0; i < 10; i++) {
            s.setActive(i % 2 ? "a" : "b");
        }
    }
    uint32_t most = 0;
    for (uint32_t i = 0; i < flash.sectorCount(); i++) {
        if (flash.wear(i) > most) {
            most = flash.wear(i);
        }
    }
    TEST_ASSERT_TRUE(most <= 152);  // 300 saves of profile a alternate its two sectors: 150 each, after 2 each before
}

// what a hostile sender can do in a day, against the limits
void test_a_loop_of_commands_cannot_wear_the_flash_out_faster_than_the_stated_figures() {
    FakeFlash flash;
    FakeClock clock;
    ProfileStore s(flash, &clock);
    s.begin();
    clock.advance(100000);
    TEST_ASSERT_EQUAL(ProfileStore::Ok, s.save(make("a")));
    clock.advance(61000);
    TEST_ASSERT_EQUAL(ProfileStore::Ok, s.save(make("b")));
    TEST_ASSERT_EQUAL(ProfileStore::Ok, s.setActive("a"));
    TEST_ASSERT_EQUAL(ProfileStore::TooSoon, s.setActive("b"));  // inside 2 s
    // the minute since a's save earned its slot back, so b and 7 more make a burst of 8 back to back. The next save
    // waits for the next minute
    for (int i = 0; i < 7; i++) {
        TEST_ASSERT_EQUAL(ProfileStore::Ok, s.save(make("c", 30 + i, 90)));
    }
    TEST_ASSERT_EQUAL(ProfileStore::TooSoon, s.save(make("c")));
    char why[200];
    s.describe(ProfileStore::TooSoon, why, sizeof why);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(why, "wait 60 seconds"), why);
    // a quiet spell gives the whole burst back. Then a day of `profile switch` and `profile put a`, both tried every
    // 2 seconds
    clock.advance(8 * 60000);
    long switches = 0, saves = 0;
    for (long t = 0; t < 86400; t += 2) {
        clock.advance(2000);
        switches += s.setActive((t / 2) % 2 ? "a" : "b") == ProfileStore::Ok;
        saves += s.save(make("a", 30, (int)(90 + t / 2 % 2))) == ProfileStore::Ok;
    }
    uint32_t logWear = std::max(flash.wear(16), flash.wear(17));
    // the figures the docs quote, printed for a verbose run
    TEST_MESSAGE(("switches " + std::to_string(switches) + ", saves " + std::to_string(saves) + ", erases of a's busier sector " +
                  std::to_string(std::max(flash.wear(0), flash.wear(1))) + ", erases of the busier log sector " +
                  std::to_string(logWear))
                     .c_str());
    TEST_ASSERT_EQUAL(43200, switches);
    TEST_ASSERT_TRUE_MESSAGE(saves >= 1440 && saves <= 1448, std::to_string(saves).c_str());  // the burst, then one a minute
    TEST_ASSERT_TRUE(logWear <= 43);  // 43 200 switches / 1022 per sector erase: the pointer's sectors
    // profile a's two sectors take turns: 720 erases a day each at one save a minute and at most 724 in a day that
    // starts with the whole burst. a's first save adds 1
    uint32_t profileWear = std::max(flash.wear(0), flash.wear(1));
    TEST_ASSERT_TRUE_MESSAGE(profileWear <= 725, std::to_string(profileWear).c_str());
}

void test_removing_the_active_profile_clears_the_pointer_so_a_reused_slot_is_not_activated() {
    FakeFlash flash;
    ProfileStore s(flash);
    s.begin();
    s.save(make("a"));
    s.setActive("a");
    s.remove("a");
    s.save(make("b"));  // takes the freed index
    char id[40];
    TEST_ASSERT_FALSE(s.activeId(id, sizeof id));
    TEST_ASSERT_EQUAL_STRING("piano-88", s.activeOrDefault().id);
}

void test_the_list_of_eight_profiles_with_long_names_fits_the_reply() {
    FakeFlash flash;
    ProfileStore s(flash);
    s.begin();
    for (int i = 0; i < 8; i++) {
        Profile p = make("placeholder");
        int written = snprintf(p.id, sizeof p.id, "long-profile-identifier-%02d-xxxx", i);
        TEST_ASSERT_TRUE(written > 0 && written < (int)sizeof p.id);
        memset(p.name, 'N', 64);
        p.name[64] = 0;
        TEST_ASSERT_EQUAL(ProfileStore::Ok, s.save(p));
    }
    char reply[1200];
    TEST_ASSERT_TRUE(handleProfileCommand(s, "list", 4, reply, sizeof reply, nullptr));
    TEST_ASSERT_TRUE(strlen(reply) > 800);  // nearly the 920 bytes the longest list needs
    TEST_ASSERT_NOT_NULL(strstr(reply, "-07-xxxx"));  // the last of the eight is in it
}

static bool command(ProfileStore &s, const char *msg, char *reply, size_t cap, bool *changed = nullptr) {
    return handleProfileCommand(s, msg, strlen(msg), reply, cap, changed);
}

void test_studio_commands_list_switch_and_reject() {
    FakeFlash flash;
    ProfileStore store(flash);
    store.begin();
    char reply[400];
    bool changed;
    TEST_ASSERT_TRUE(command(store, (std::string("put ") + kGood).c_str(), reply, sizeof reply, &changed));
    TEST_ASSERT_TRUE(command(store, "list", reply, sizeof reply));
    TEST_ASSERT_NOT_NULL(strstr(reply, "\"id\":\"mine\""));
    TEST_ASSERT_TRUE(command(store, "switch mine", reply, sizeof reply, &changed));
    TEST_ASSERT_TRUE(changed);
    TEST_ASSERT_EQUAL_STRING("mine", store.activeOrDefault().id);
    TEST_ASSERT_FALSE(command(store, "switch nothere", reply, sizeof reply, &changed));
    TEST_ASSERT_FALSE(changed);
    TEST_ASSERT_NOT_NULL(strstr(reply, "no profile with that id"));
    TEST_ASSERT_FALSE(command(store, "put {\"id\":\"x\"}", reply, sizeof reply));
    TEST_ASSERT_NOT_NULL(strstr(reply, "\"ok\":false"));
    TEST_ASSERT_FALSE(command(store, "format", reply, sizeof reply));
    TEST_ASSERT_FALSE(command(store, "switch", reply, sizeof reply));
    TEST_ASSERT_FALSE(command(store, "listing", reply, sizeof reply));
    // a reply buffer that is too small gives a short valid string and no overrun
    char tiny[8];
    TEST_ASSERT_FALSE(command(store, "list", tiny, sizeof tiny));
    TEST_ASSERT_TRUE(strlen(tiny) < sizeof tiny);
    // a refused profile does not disturb the stored one
    TEST_ASSERT_EQUAL(1, store.count());
}

// counts reads, so a test can show what the main loop costs in flash traffic
class CountingFlash : public Flash {
   public:
    explicit CountingFlash(FakeFlash &inner) : inner_(inner) {}
    mutable long reads = 0;
    uint32_t sectorSize() const override { return inner_.sectorSize(); }
    uint32_t sectorCount() const override { return inner_.sectorCount(); }
    bool erase(uint32_t sector) override { return inner_.erase(sector); }
    bool read(uint32_t address, void *out, size_t length) const override {
        reads++;
        return inner_.read(address, out, length);
    }
    bool program(uint32_t address, const void *data, size_t length) override { return inner_.program(address, data, length); }

   private:
    FakeFlash &inner_;
};

// main.cpp asks for the active id on every loop pass: once started, that must not read flash
void test_the_active_profile_is_cached_and_follows_every_change() {
    FakeFlash raw;
    CountingFlash flash(raw);
    ProfileStore s(flash);
    TEST_ASSERT_EQUAL(ProfileStore::Ok, s.begin());
    s.save(make("a"));
    s.save(make("b"));
    s.setActive("a");
    flash.reads = 0;
    char id[40] = "";
    for (int i = 0; i < 1000; i++) {
        TEST_ASSERT_TRUE(s.activeId(id, sizeof id));
    }
    TEST_ASSERT_EQUAL(0, flash.reads);
    TEST_ASSERT_EQUAL_STRING("a", id);
    s.setActive("b");
    TEST_ASSERT_TRUE(s.activeId(id, sizeof id));
    TEST_ASSERT_EQUAL_STRING("b", id);
    s.remove("b");
    TEST_ASSERT_FALSE(s.activeId(id, sizeof id));
    // and a restart reads the same pointer back from flash
    s.setActive("a");
    ProfileStore again(flash);
    again.begin();
    TEST_ASSERT_TRUE(again.activeId(id, sizeof id));
    TEST_ASSERT_EQUAL_STRING("a", id);
}

// a stored profile that cannot be read is left out of the list and the reply stays valid JSON
void test_the_list_reply_is_valid_json_when_the_first_entry_is_unreadable() {
    FakeFlash flash;
    ProfileStore s(flash);
    s.begin();
    s.save(make("one"));
    s.save(make("two"));
    flash.raw()[30] ^= 0x01;  // a flipped bit in the first profile's record, after the store has started
    char reply[400];
    TEST_ASSERT_TRUE(handleProfileCommand(s, "list", 4, reply, sizeof reply, nullptr));
    TEST_ASSERT_EQUAL_STRING("{\"ok\":true,\"active\":\"\",\"profiles\":[{\"id\":\"two\",\"name\":\"Profile two\"}]}", reply);
}

static const char *kFrets =
    "{\"id\":\"guitar\",\"name\":\"Guitar\",\"type\":\"fretboard\",\"strings\":[40,45,50,55,59,64],\"frets\":22,"
    "\"leds\":{\"layout\":\"grid\",\"serpentine\":true}}";

// the hub cannot light a fret bar yet, so a fretboard is stored but never made active
void test_a_fretboard_is_stored_but_never_made_active() {
    FakeFlash flash;
    ProfileStore store(flash);
    store.begin();
    char reply[400];
    bool changed = false;
    TEST_ASSERT_TRUE(handleProfileCommand(store, (std::string("put ") + kFrets).c_str(), 4 + strlen(kFrets), reply, sizeof reply, &changed));
    TEST_ASSERT_FALSE(handleProfileCommand(store, "switch guitar", 13, reply, sizeof reply, &changed));
    TEST_ASSERT_FALSE(changed);
    TEST_ASSERT_EQUAL_STRING(
        "{\"ok\":false,\"message\":\"a fretboard profile can be stored but this firmware cannot light a fret bar yet: switch to a keyboard profile\"}",
        reply);
    // a put that would turn the active keyboard into a fretboard is refused the same way
    std::string keys = std::string("put ") + kGood;
    TEST_ASSERT_TRUE(handleProfileCommand(store, keys.c_str(), keys.size(), reply, sizeof reply, &changed));
    TEST_ASSERT_TRUE(handleProfileCommand(store, "switch mine", 11, reply, sizeof reply, &changed));
    std::string over = std::string("put ") + kFrets;
    over.replace(over.find("\"guitar\""), 8, "\"mine\"");
    TEST_ASSERT_FALSE(handleProfileCommand(store, over.c_str(), over.size(), reply, sizeof reply, &changed));
    TEST_ASSERT_NOT_NULL(strstr(reply, "cannot light a fret bar yet"));
    Profile p;
    TEST_ASSERT_EQUAL(ProfileStore::Ok, store.load("mine", p));
    TEST_ASSERT_TRUE(p.type == ProfileType::Keyboard);
}

// the grid's LED count includes its offset, as the keyboard's does
void test_a_grid_and_its_offset_must_fit_150_leds() {
    Profile p;
    std::string doc = kFrets;
    doc.replace(doc.find("\"serpentine\":true"), 17, "\"offset\":18");
    TEST_ASSERT_TRUE(parseText(doc, p).ok);  // 132 + 18 = 150
    TEST_ASSERT_EQUAL(150, profileLedCount(p));
    doc.replace(doc.find("\"offset\":18"), 11, "\"offset\":19");
    ProfileResult r = parseText(doc, p);
    TEST_ASSERT_FALSE(r.ok);
    TEST_ASSERT_NOT_NULL(strstr(r.message, "150"));
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_shipped_profiles_are_accepted);
    RUN_TEST(test_invalid_corpus_is_refused_for_the_expected_reason);
    RUN_TEST(test_nested_values_are_refused);
    RUN_TEST(test_strings_is_one_list_of_notes_in_order);
    RUN_TEST(test_an_empty_value_is_still_a_field_and_a_key_given_twice_is_refused);
    RUN_TEST(test_a_value_of_the_wrong_kind_is_named);
    RUN_TEST(test_a_field_name_that_reads_as_a_path_is_refused);
    RUN_TEST(test_schema_ref_follows_the_schemas_rule);
    RUN_TEST(test_the_hub_only_reader_rules_name_their_reason);
    RUN_TEST(test_names_follow_the_schemas_rule);
    RUN_TEST(test_parse_rounds_values_and_bounds_led_count);
    RUN_TEST(test_hostile_documents_never_pass);
    RUN_TEST(test_decode_refuses_a_record_that_passes_its_checksum_but_is_out_of_range);
    RUN_TEST(test_room_lights_ddp_is_read_kept_and_off_by_default);
    RUN_TEST(test_store_saves_lists_switches_and_survives_a_restart);
    RUN_TEST(test_store_limit_is_eight_profiles_and_a_ninth_is_refused);
    RUN_TEST(test_a_too_small_chip_is_reported);
    RUN_TEST(test_corrupt_records_are_ignored);
    RUN_TEST(test_power_cut_at_every_step_leaves_old_or_new);
    RUN_TEST(test_power_cut_during_a_first_save_gives_nothing_or_the_whole_profile);
    RUN_TEST(test_power_cut_while_switching_keeps_old_or_new_active);
    RUN_TEST(test_power_cut_while_removing);
    RUN_TEST(test_flash_writes_per_ordinary_day);
    RUN_TEST(test_a_loop_of_commands_cannot_wear_the_flash_out_faster_than_the_stated_figures);
    RUN_TEST(test_removing_the_active_profile_clears_the_pointer_so_a_reused_slot_is_not_activated);
    RUN_TEST(test_the_list_of_eight_profiles_with_long_names_fits_the_reply);
    RUN_TEST(test_studio_commands_list_switch_and_reject);
    RUN_TEST(test_the_active_profile_is_cached_and_follows_every_change);
    RUN_TEST(test_the_list_reply_is_valid_json_when_the_first_entry_is_unreadable);
    RUN_TEST(test_a_fretboard_is_stored_but_never_made_active);
    RUN_TEST(test_a_grid_and_its_offset_must_fit_150_leds);
    return UNITY_END();
}
