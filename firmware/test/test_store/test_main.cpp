#include <stdio.h>
#include <string.h>
#include <unity.h>

#include <algorithm>
#include <string>
#include <vector>

#include "../support/fakes.h"
#include "profile.h"
#include "profilecmd.h"
#include "profilestore.h"
#include "recordpair.h"

using namespace melophos;

void setUp() {}
void tearDown() {}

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

static const char *kFrets =
    "{\"id\":\"guitar\",\"name\":\"Guitar\",\"type\":\"fretboard\",\"strings\":[40,45,50,55,59,64],\"frets\":22,"
    "\"leds\":{\"layout\":\"grid\",\"serpentine\":true}}";

static bool command(ProfileStore &s, const std::string &msg, char *reply, size_t cap, bool *changed = nullptr) {
    return handleProfileCommand(s, msg.data(), msg.size(), reply, cap, changed);
}

// passes everything to a FakeFlash, except that while armed it refuses every erase and program in the sectors from
// `from` up to `to`: a worn sector, a failing pointer append or a failing profile write
class RefusingFlash : public Flash {
   public:
    explicit RefusingFlash(FakeFlash &inner) : inner_(inner) {}
    void refuse(uint32_t from, uint32_t to) {
        from_ = from;
        to_ = to;
        armed_ = true;
    }
    void allow() { armed_ = false; }
    uint32_t sectorSize() const override { return inner_.sectorSize(); }
    uint32_t sectorCount() const override { return inner_.sectorCount(); }
    bool erase(uint32_t sector) override { return !refused(sector) && inner_.erase(sector); }
    bool read(uint32_t address, void *out, size_t length) const override { return inner_.read(address, out, length); }
    bool program(uint32_t address, const void *data, size_t length) override {
        return !refused(address / inner_.sectorSize()) && inner_.program(address, data, length);
    }

   private:
    bool refused(uint32_t sector) const { return armed_ && sector >= from_ && sector < to_; }
    FakeFlash &inner_;
    uint32_t from_ = 0, to_ = 0;
    bool armed_ = false;
};

// what the pointer log holds in flash, read the way a restart reads it
static uint32_t pointerInFlash(Flash &flash) {
    AppendLog log(flash, ProfileStore::kPointerSector, ProfileStore::kPointerSector + 1, ProfileStore::kPointerMagic);
    uint32_t v = 0;
    return log.last(v) ? v : 0;
}

// rewrites the record in a sector so it still passes its checksum but holds a name this build refuses: the state a
// hub is in when an older build stored something a later rule no longer allows. The byte goes at `at` in the name
static void makeUnreadableByThisBuild(FakeFlash &flash, uint32_t sector, uint8_t byte = 0xC3, size_t at = 0) {
    std::vector<uint8_t> &raw = flash.raw();
    size_t base = (size_t)sector * flash.sectorSize();
    size_t length = (size_t)(raw[base + 12] | (raw[base + 13] << 8));
    raw[base + 20 + 33 + at] = byte;  // not printable ASCII: the first byte of an accented letter or a DEL
    uint8_t header[20];
    memcpy(header, &raw[base], sizeof header);
    memset(header + 16, 0, 4);
    uint32_t crc = crc32(&raw[base + 20], length, crc32(header, sizeof header));
    for (int i = 0; i < 4; i++) {
        raw[base + 16 + i] = (uint8_t)(crc >> (8 * i));
    }
    Profile p;
    TEST_ASSERT_FALSE(decodeProfile(&raw[base + 20], length, p));  // refused by this build, although the CRC holds
}

// ----- the rate limits: what uses a save or a switch and what does not -----

// a remove of an id that is not stored, a save into a full store and a refused save write nothing, so they must not
// use up the limit: before, "remove nope" locked every save out for a minute
void test_refusals_that_write_nothing_leave_the_save_limit_alone() {
    FakeFlash flash;
    FakeClock clock;
    clock.now = 100000;
    ProfileStore s(flash, &clock);
    TEST_ASSERT_EQUAL(ProfileStore::Ok, s.begin());
    for (int i = 0; i < 7; i++) {
        char id[16];
        snprintf(id, sizeof id, "p%d", i);
        TEST_ASSERT_EQUAL(ProfileStore::Ok, s.save(make(id)));
    }
    for (int i = 0; i < 5; i++) {
        TEST_ASSERT_EQUAL(ProfileStore::NotFound, s.remove("nope"));
        TEST_ASSERT_EQUAL(ProfileStore::NotFound, s.remove(""));
    }
    Profile bad = make("bad");
    bad.lowest = 120;  // above highest: the round trip refuses it before any write
    TEST_ASSERT_EQUAL(ProfileStore::Invalid, s.save(bad));
    TEST_ASSERT_EQUAL(ProfileStore::Ok, s.save(make("p7")));  // the eighth save of the burst is still there
    TEST_ASSERT_EQUAL(ProfileStore::TooSoon, s.save(make("p0", 40, 90)));
    // the store is full now: once the burst has come back, a ninth profile is refused as Full without using any of it
    clock.advance(8 * 60000);
    for (int i = 0; i < 5; i++) {
        TEST_ASSERT_EQUAL(ProfileStore::Full, s.save(make("p8")));
    }
    for (int i = 0; i < 8; i++) {
        char id[16];
        snprintf(id, sizeof id, "p%d", i);
        TEST_ASSERT_EQUAL_MESSAGE(ProfileStore::Ok, s.save(make(id, 40, 90)), id);
    }
    TEST_ASSERT_EQUAL(ProfileStore::TooSoon, s.save(make("p0")));
}

// a switch to the profile already active and a switch to an unknown id write nothing and leave the 2 s limit alone.
// A refusal does not restart the wait either
void test_switch_refusals_leave_the_switch_limit_alone() {
    FakeFlash flash;
    FakeClock clock;
    clock.now = 50000;
    ProfileStore s(flash, &clock);
    s.begin();
    s.save(make("a"));
    s.save(make("b"));
    TEST_ASSERT_EQUAL(ProfileStore::Ok, s.setActive("a"));
    clock.advance(1000);
    TEST_ASSERT_EQUAL(ProfileStore::Ok, s.setActive("a"));  // already active: nothing written
    TEST_ASSERT_EQUAL(ProfileStore::NotFound, s.setActive("nope"));
    TEST_ASSERT_EQUAL(ProfileStore::TooSoon, s.setActive("b"));
    clock.advance(1000);
    TEST_ASSERT_EQUAL(ProfileStore::Ok, s.setActive("b"));  // 2 s after the last real switch
}

// a write that is attempted and fails still uses a save, because a failed write may already have erased a sector
void test_a_failed_write_still_uses_a_save() {
    FakeFlash raw;
    RefusingFlash flash(raw);
    FakeClock clock;
    clock.now = 100000;
    ProfileStore s(flash, &clock);
    s.begin();
    flash.refuse(0, 16);  // every profile sector refuses
    for (int i = 0; i < 8; i++) {
        TEST_ASSERT_EQUAL(ProfileStore::WriteFailed, s.save(make("a")));
    }
    flash.allow();
    TEST_ASSERT_EQUAL(ProfileStore::TooSoon, s.save(make("a")));
    clock.advance(60000);
    TEST_ASSERT_EQUAL(ProfileStore::Ok, s.save(make("a")));
}

// ----- the burst: eight back to back, one more a minute -----

// all eight profiles can be put at once. After that the store takes one a minute and the refusal says in words how
// long to wait
void test_saves_come_in_a_burst_of_eight_then_one_a_minute() {
    FakeFlash flash;
    FakeClock clock;
    clock.now = 100000;
    ProfileStore s(flash, &clock);
    s.begin();
    for (int i = 0; i < 8; i++) {
        char id[16];
        snprintf(id, sizeof id, "p%d", i);
        TEST_ASSERT_EQUAL(ProfileStore::Ok, s.save(make(id)));
    }
    TEST_ASSERT_EQUAL(ProfileStore::TooSoon, s.save(make("p0", 40, 90)));
    TEST_ASSERT_EQUAL(ProfileStore::TooSoon, s.remove("p1"));  // a remove draws on the same saves
    char why[200];
    s.describe(ProfileStore::TooSoon, why, sizeof why);
    TEST_ASSERT_EQUAL_STRING(
        "too many profile saves and removes in a row: wait 60 seconds and try again (8 back to back, then one a minute)",
        why);
    clock.advance(59999);
    TEST_ASSERT_EQUAL(ProfileStore::TooSoon, s.save(make("p0", 40, 90)));
    s.describe(ProfileStore::TooSoon, why, sizeof why);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(why, "wait 1 second and"), why);
    clock.advance(1);
    TEST_ASSERT_EQUAL(ProfileStore::Ok, s.save(make("p0", 40, 90)));  // one a minute after the burst
    TEST_ASSERT_EQUAL(ProfileStore::TooSoon, s.save(make("p1", 40, 90)));
    // three minutes bring back three
    clock.advance(3 * 60000);
    for (int i = 1; i <= 3; i++) {
        char id[16];
        snprintf(id, sizeof id, "p%d", i);
        TEST_ASSERT_EQUAL(ProfileStore::Ok, s.save(make(id, 40, 90)));
    }
    TEST_ASSERT_EQUAL(ProfileStore::TooSoon, s.save(make("p4", 40, 90)));
    // and a long quiet spell refills to eight, never more
    clock.advance(60 * 60000);
    for (int i = 0; i < 8; i++) {
        char id[16];
        snprintf(id, sizeof id, "p%d", i);
        TEST_ASSERT_EQUAL(ProfileStore::Ok, s.save(make(id, 36, 96)));
    }
    TEST_ASSERT_EQUAL(ProfileStore::TooSoon, s.save(make("p0")));
}

// switches keep their own limit of one every 2 seconds and say how long to wait as well
void test_switches_keep_their_two_second_limit() {
    FakeFlash flash;
    FakeClock clock;
    clock.now = 100000;
    ProfileStore s(flash, &clock);
    s.begin();
    s.save(make("a"));
    s.save(make("b"));
    TEST_ASSERT_EQUAL(ProfileStore::Ok, s.setActive("a"));
    clock.advance(1);
    TEST_ASSERT_EQUAL(ProfileStore::TooSoon, s.setActive("b"));
    char why[200];
    s.describe(ProfileStore::TooSoon, why, sizeof why);
    TEST_ASSERT_EQUAL_STRING("too many profile switches: wait 2 seconds and try again (one every 2 seconds)", why);
    clock.advance(1998);
    TEST_ASSERT_EQUAL(ProfileStore::TooSoon, s.setActive("b"));
    s.describe(ProfileStore::TooSoon, why, sizeof why);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(why, "wait 1 second and"), why);
    clock.advance(1);
    TEST_ASSERT_EQUAL(ProfileStore::Ok, s.setActive("b"));
    // the saves were not touched by the switches: the rest of the burst is still there
    for (int i = 0; i < 6; i++) {
        TEST_ASSERT_EQUAL(ProfileStore::Ok, s.save(make("a", 30 + i, 90)));
    }
}

// the Studio gets the wait in the reply
void test_the_reply_to_a_put_too_soon_says_how_long_to_wait() {
    FakeFlash flash;
    FakeClock clock;
    clock.now = 100000;
    ProfileStore s(flash, &clock);
    s.begin();
    char reply[400];
    for (int i = 0; i < 8; i++) {
        char json[300];
        snprintf(json, sizeof json,
                 "put {\"id\":\"p%d\",\"name\":\"P\",\"type\":\"keyboard\",\"notes\":{\"lowest\":36,\"highest\":96},"
                 "\"geometry\":{\"white_key_mm\":23.5},\"leds\":{\"layout\":\"per-key\"}}",
                 i);
        TEST_ASSERT_TRUE_MESSAGE(command(s, json, reply, sizeof reply), reply);
    }
    clock.advance(15000);
    TEST_ASSERT_FALSE(command(s, "remove p0", reply, sizeof reply));
    TEST_ASSERT_EQUAL_STRING(
        "{\"ok\":false,\"message\":\"too many profile saves and removes in a row: wait 45 seconds and try again (8 back to "
        "back, then one a minute)\"}",
        reply);
    TEST_ASSERT_TRUE(command(s, "switch p0", reply, sizeof reply));
    TEST_ASSERT_FALSE(command(s, "switch p1", reply, sizeof reply));
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(reply, "too many profile switches: wait 2 seconds"), reply);
}

// ----- the 49.7 day wrap of the millisecond counter -----

// a limit whose window crosses the wrap holds on both sides of it. A compare such as now < last + limit passes the
// first check by mistake and a refill that only counts forward from the last stamp fails the last one
void test_the_limits_hold_across_the_millisecond_wrap() {
    FakeFlash flash;
    FakeClock clock;
    clock.now = 0xFFFFFFFFu - 999u;  // one second before the wrap
    ProfileStore s(flash, &clock);
    s.begin();
    TEST_ASSERT_EQUAL(ProfileStore::Ok, s.save(make("a")));
    TEST_ASSERT_EQUAL(ProfileStore::Ok, s.save(make("b")));
    TEST_ASSERT_EQUAL(ProfileStore::Ok, s.setActive("a"));
    clock.advance(500);  // still before the wrap
    TEST_ASSERT_EQUAL(ProfileStore::TooSoon, s.setActive("b"));
    clock.advance(1000);  // 500 ms after the wrap, 1.5 s after the switch
    TEST_ASSERT_TRUE(clock.now < 1000);
    TEST_ASSERT_EQUAL(ProfileStore::TooSoon, s.setActive("b"));
    clock.advance(499);
    TEST_ASSERT_EQUAL(ProfileStore::TooSoon, s.setActive("b"));
    clock.advance(1);
    TEST_ASSERT_EQUAL(ProfileStore::Ok, s.setActive("b"));

    // saves: the burst is spent 30 s before the wrap and the next save comes a minute later, after it
    FakeFlash flash2;
    clock.now = 0xFFFFFFFFu - 29999u;
    ProfileStore t(flash2, &clock);
    t.begin();
    for (int i = 0; i < 8; i++) {
        TEST_ASSERT_EQUAL(ProfileStore::Ok, t.save(make("a", 30 + i, 90)));
    }
    clock.advance(29999);  // the last millisecond before the wrap
    TEST_ASSERT_EQUAL(ProfileStore::TooSoon, t.save(make("a")));
    clock.advance(2);  // just after it
    TEST_ASSERT_EQUAL(ProfileStore::TooSoon, t.save(make("a")));
    char why[200];
    t.describe(ProfileStore::TooSoon, why, sizeof why);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(why, "wait 30 seconds"), why);
    clock.advance(29998);  // a minute after the burst, less a millisecond
    TEST_ASSERT_EQUAL(ProfileStore::TooSoon, t.save(make("a")));
    clock.advance(1);
    TEST_ASSERT_EQUAL(ProfileStore::Ok, t.save(make("a")));
    TEST_ASSERT_EQUAL(ProfileStore::TooSoon, t.save(make("a", 40, 90)));
}

// ----- the active pointer -----

// removing the active profile clears the pointer first. If that append fails the remove fails too and the profile
// stays, so the pointer can never be left on an index a later put would reuse
void test_a_remove_whose_pointer_clear_fails_keeps_the_profile() {
    FakeFlash raw;
    RefusingFlash flash(raw);
    ProfileStore s(flash);
    s.begin();
    TEST_ASSERT_EQUAL(ProfileStore::Ok, s.save(make("a")));
    TEST_ASSERT_EQUAL(ProfileStore::Ok, s.setActive("a"));
    flash.refuse(ProfileStore::kPointerSector, ProfileStore::kPointerSector + 2);
    TEST_ASSERT_EQUAL(ProfileStore::WriteFailed, s.remove("a"));
    flash.allow();
    char id[40] = "";
    TEST_ASSERT_EQUAL(1, s.count());
    Profile p;
    TEST_ASSERT_EQUAL(ProfileStore::Ok, s.load("a", p));
    TEST_ASSERT_TRUE(s.activeId(id, sizeof id));
    TEST_ASSERT_EQUAL_STRING("a", id);
    TEST_ASSERT_EQUAL(ProfileStore::Ok, s.save(make("b")));
    TEST_ASSERT_TRUE(s.activeId(id, sizeof id));
    TEST_ASSERT_EQUAL_STRING("a", id);  // b took another index and is not active
    ProfileStore again(flash);  // and a restart agrees
    again.begin();
    TEST_ASSERT_EQUAL(2, again.count());
    TEST_ASSERT_TRUE(again.activeId(id, sizeof id));
    TEST_ASSERT_EQUAL_STRING("a", id);
    // with the pointer writable again the remove goes through and the pointer is cleared
    TEST_ASSERT_EQUAL(ProfileStore::Ok, s.remove("a"));
    TEST_ASSERT_FALSE(s.activeId(id, sizeof id));
    TEST_ASSERT_EQUAL(0u, pointerInFlash(flash));
}

// the reply to a failed remove of the active profile is in words and the hub's keys follow the store
void test_a_failed_remove_of_the_active_profile_says_so() {
    FakeFlash raw;
    RefusingFlash flash(raw);
    ProfileStore s(flash);
    s.begin();
    char reply[400];
    bool changed = true;
    s.save(make("a"));
    s.setActive("a");
    flash.refuse(ProfileStore::kPointerSector, ProfileStore::kPointerSector + 2);
    TEST_ASSERT_FALSE(command(s, "remove a", reply, sizeof reply, &changed));
    TEST_ASSERT_EQUAL_STRING("{\"ok\":false,\"message\":\"the flash write failed: the previous profile is unchanged\"}", reply);
    TEST_ASSERT_FALSE(changed);  // a is still stored and still active
    // the pointer cleared but the profile's own write refused: the hub has fallen back to piano-88 and must say so
    flash.refuse(0, 2);
    TEST_ASSERT_FALSE(command(s, "remove a", reply, sizeof reply, &changed));
    TEST_ASSERT_TRUE(changed);
    char id[40];
    TEST_ASSERT_FALSE(s.activeId(id, sizeof id));
    TEST_ASSERT_EQUAL(1, s.count());
}

// a pointer that names an index this build cannot read (a record an older build saved that this build refuses)
// is cleared at start-up. Otherwise a later put that reuses the index would become active unchecked, a fretboard
// included
void test_a_pointer_to_a_profile_this_build_cannot_read_is_cleared_at_start_up() {
    FakeFlash flash;
    {
        ProfileStore old(flash);
        old.begin();
        old.save(make("a"));
        old.setActive("a");
    }
    makeUnreadableByThisBuild(flash, 0);
    TEST_ASSERT_EQUAL(1u, pointerInFlash(flash));
    ProfileStore s(flash);
    TEST_ASSERT_EQUAL(ProfileStore::Ok, s.begin());
    TEST_ASSERT_TRUE(s.takeUnreadableActive());
    TEST_ASSERT_FALSE(s.takeUnreadableActive());  // said once
    TEST_ASSERT_EQUAL(0u, pointerInFlash(flash));
    char id[40];
    TEST_ASSERT_FALSE(s.activeId(id, sizeof id));
    TEST_ASSERT_EQUAL(0, s.count());
    // the freed index is reused and the profile put there is not active
    char reply[400];
    TEST_ASSERT_TRUE(command(s, std::string("put ") + kFrets, reply, sizeof reply));
    TEST_ASSERT_FALSE(s.activeId(id, sizeof id));
    TEST_ASSERT_TRUE(command(s, "put {\"id\":\"b\",\"name\":\"B\",\"type\":\"keyboard\",\"notes\":{\"lowest\":36,\"highest\":96},"
                                "\"geometry\":{\"white_key_mm\":23.5},\"leds\":{\"layout\":\"per-key\"}}",
                             reply, sizeof reply));
    TEST_ASSERT_FALSE(s.activeId(id, sizeof id));
    TEST_ASSERT_EQUAL_STRING("piano-88", s.activeOrDefault().id);
    // the next start finds nothing to clear and writes nothing
    flash.resetCounters();
    ProfileStore next(flash);
    TEST_ASSERT_EQUAL(ProfileStore::Ok, next.begin());
    TEST_ASSERT_FALSE(next.takeUnreadableActive());
    TEST_ASSERT_EQUAL(0, flash.steps());
}

// the same for a pointer left on a removed profile, the state the remove above could leave on an older build
void test_a_pointer_to_a_removed_profile_is_cleared_at_start_up() {
    FakeFlash flash;
    {
        ProfileStore old(flash);
        old.begin();
        old.save(make("a"));
        old.remove("a");
    }
    AppendLog pointer(flash, ProfileStore::kPointerSector, ProfileStore::kPointerSector + 1, ProfileStore::kPointerMagic);
    TEST_ASSERT_TRUE(pointer.append(1));  // the pointer still names index 0, whose newest record is the removal
    ProfileStore s(flash);
    s.begin();
    TEST_ASSERT_TRUE(s.takeUnreadableActive());
    TEST_ASSERT_EQUAL(0u, pointerInFlash(flash));
    TEST_ASSERT_EQUAL(ProfileStore::Ok, s.save(make("b")));
    char id[40];
    TEST_ASSERT_FALSE(s.activeId(id, sizeof id));
}

// and for a pointer to an index that holds no record at all: a factory reset erases the profile sectors before the
// pointer's, so a power cut part way through one leaves this. A pointer past the last profile is treated the same way
void test_a_pointer_to_an_index_with_no_record_is_cleared_at_start_up() {
    FakeFlash flash;
    AppendLog pointer(flash, ProfileStore::kPointerSector, ProfileStore::kPointerSector + 1, ProfileStore::kPointerMagic);
    TEST_ASSERT_TRUE(pointer.append(3));  // index 2, never written
    ProfileStore s(flash);
    TEST_ASSERT_EQUAL(ProfileStore::Ok, s.begin());
    TEST_ASSERT_TRUE(s.takeUnreadableActive());
    TEST_ASSERT_EQUAL(0u, pointerInFlash(flash));
    TEST_ASSERT_EQUAL_STRING("piano-88", s.activeOrDefault().id);
    TEST_ASSERT_TRUE(pointer.append(9));
    ProfileStore t(flash);
    TEST_ASSERT_EQUAL(ProfileStore::Ok, t.begin());
    TEST_ASSERT_TRUE(t.takeUnreadableActive());
    TEST_ASSERT_EQUAL(0u, pointerInFlash(flash));
}

// if even that clear fails, a put into the index the pointer names clears it first and fails without it, so the
// stale pointer still cannot make the new profile active. The index is left empty here, as by an erase that stopped
// before the pointer sectors: a record this build refuses keeps its place (see test_a_refused_place_goes_to_a_new_
// profile_only_when_no_other_is_free), so a new profile would go to another index
void test_a_stale_pointer_that_cannot_be_cleared_never_activates_a_new_profile() {
    FakeFlash raw;
    {
        ProfileStore old(raw);
        old.begin();
        old.save(make("a"));
        old.setActive("a");
    }
    raw.erase(0);
    RefusingFlash flash(raw);
    flash.refuse(ProfileStore::kPointerSector, ProfileStore::kPointerSector + 2);
    ProfileStore s(flash);
    TEST_ASSERT_EQUAL(ProfileStore::Ok, s.begin());
    TEST_ASSERT_EQUAL(1u, pointerInFlash(flash));  // the clear was refused
    TEST_ASSERT_EQUAL(ProfileStore::WriteFailed, s.save(make("b")));
    char id[40];
    TEST_ASSERT_FALSE(s.activeId(id, sizeof id));
    flash.allow();
    TEST_ASSERT_EQUAL(ProfileStore::Ok, s.save(make("b")));
    TEST_ASSERT_FALSE(s.activeId(id, sizeof id));
    TEST_ASSERT_EQUAL(0u, pointerInFlash(flash));
    ProfileStore again(flash);
    again.begin();
    TEST_ASSERT_FALSE(again.activeId(id, sizeof id));
    TEST_ASSERT_EQUAL(1, again.count());
}

// a day of switches as fast as allowed, with the active profile removed and put back as often as the saves allow:
// every removal of the active profile appends to the pointer log as well. The log still wears no faster than
// 43 erases a day on a sector (about 2300 days to 100 000 cycles)
void test_a_day_of_switches_and_removals_stays_inside_the_log_figure() {
    FakeFlash flash;
    FakeClock clock;
    clock.now = 100000;
    ProfileStore s(flash, &clock);
    s.begin();
    TEST_ASSERT_EQUAL(ProfileStore::Ok, s.save(make("a")));
    TEST_ASSERT_EQUAL(ProfileStore::Ok, s.save(make("b")));
    TEST_ASSERT_EQUAL(ProfileStore::Ok, s.save(make("c")));
    long switches = 0, clears = 0;
    bool aStored = true;
    for (long t = 0; t < 86400; t += 2) {
        clock.advance(2000);
        char active[40] = "";
        s.activeId(active, sizeof active);
        // a is removed whenever it is active and a save is free. It is put back the next time one is
        if (aStored && !strcmp(active, "a")) {
            if (s.remove("a") == ProfileStore::Ok) {
                clears++;
                aStored = false;
                active[0] = '\0';
            }
        } else if (!aStored && s.save(make("a")) == ProfileStore::Ok) {
            aStored = true;
        }
        // and every 2 seconds the hub is switched to a profile that is not the active one
        const char *next = aStored && strcmp(active, "a") ? "a" : (!strcmp(active, "b") ? "c" : "b");
        switches += s.setActive(next) == ProfileStore::Ok;
    }
    uint32_t logWear = std::max(flash.wear(ProfileStore::kPointerSector), flash.wear(ProfileStore::kPointerSector + 1));
    // the figures the docs quote, printed for a verbose run
    TEST_MESSAGE(("switches " + std::to_string(switches) + ", removes of the active profile " + std::to_string(clears) +
                  ", erases of the busier log sector " + std::to_string(logWear))
                     .c_str());
    TEST_ASSERT_EQUAL(43200, switches);
    TEST_ASSERT_TRUE_MESSAGE(clears >= 700 && clears <= 728, std::to_string(clears).c_str());  // each needs a remove and a put
    TEST_ASSERT_TRUE_MESSAGE(logWear <= 43, std::to_string(logWear).c_str());
}

// ----- the profile commands -----

// a switch goes ahead only when the profile can be read now. An entry whose record has gone bad since start-up used
// to skip the fretboard check and become active
void test_a_switch_to_a_profile_that_cannot_be_read_is_refused_in_words() {
    FakeFlash flash;
    ProfileStore s(flash);
    s.begin();
    char reply[400];
    bool changed = true;
    s.save(make("a"));
    flash.raw()[30] ^= 0x01;  // a flipped bit in a's record, after the store has started
    TEST_ASSERT_FALSE(command(s, "switch a", reply, sizeof reply, &changed));
    TEST_ASSERT_FALSE(changed);
    TEST_ASSERT_EQUAL_STRING(
        "{\"ok\":false,\"message\":\"that profile could not be read from flash: put it again or remove it\"}", reply);
    char id[40];
    TEST_ASSERT_FALSE(s.activeId(id, sizeof id));
    // storage that never started is refused in words too
    FakeFlash small(5);
    ProfileStore none(small);
    none.begin();
    TEST_ASSERT_FALSE(command(none, "switch a", reply, sizeof reply, &changed));
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(reply, "profile storage is missing or too small"), reply);
    TEST_ASSERT_FALSE(command(s, "switch nothere", reply, sizeof reply, &changed));
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(reply, "no profile with that id"), reply);
}

// the list names the active profile only when it is the one the hub is lighting. The keys use the built-in piano-88
// when the stored one is a fretboard an older build made active. They also use it when the stored one cannot be read
// after a restart or a profile change (here the activeOrDefault call the console makes then), so the list says ""
void test_the_list_names_no_active_profile_when_the_hub_runs_piano_88() {
    FakeFlash flash;
    ProfileStore s(flash);
    s.begin();
    char reply[600];
    TEST_ASSERT_TRUE(command(s, std::string("put ") + kFrets, reply, sizeof reply));
    TEST_ASSERT_EQUAL(ProfileStore::Ok, s.save(make("keys")));
    TEST_ASSERT_EQUAL(ProfileStore::Ok, s.setActive("guitar"));  // what an older build allowed
    TEST_ASSERT_TRUE(command(s, "list", reply, sizeof reply));
    TEST_ASSERT_EQUAL_STRING(
        "{\"ok\":true,\"active\":\"\",\"profiles\":[{\"id\":\"guitar\",\"name\":\"Guitar\"},{\"id\":\"keys\",\"name\":\"Profile "
        "keys\"}]}",
        reply);
    TEST_ASSERT_TRUE(command(s, "switch keys", reply, sizeof reply));
    TEST_ASSERT_TRUE(command(s, "list", reply, sizeof reply));
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(reply, "\"active\":\"keys\""), reply);
    // keys' record goes bad: the hub runs piano-88 and the list says so
    flash.raw()[(size_t)2 * flash.sectorSize() + 30] ^= 0x01;
    TEST_ASSERT_EQUAL_STRING("piano-88", s.activeOrDefault().id);
    TEST_ASSERT_TRUE(command(s, "list", reply, sizeof reply));
    TEST_ASSERT_EQUAL_STRING("{\"ok\":true,\"active\":\"\",\"profiles\":[{\"id\":\"guitar\",\"name\":\"Guitar\"}]}", reply);
}

// ----- the profile the keys run: what the status sends and what the list says -----

// the status names the profile the keys run and the list's "active" comes from the same call, so the two cannot
// disagree: a stored keyboard by its id, the built-in keyboard as "piano-88" in the status and "" in the list
static void expectKeys(ProfileStore &s, const char *status, bool stored) {
    char id[limits::kIdMax + 1] = "unset";
    TEST_ASSERT_EQUAL(stored, s.keysProfileId(id, sizeof id));
    TEST_ASSERT_EQUAL_STRING(status, id);
    char reply[1200];
    TEST_ASSERT_TRUE(command(s, "list", reply, sizeof reply));
    std::string listed = std::string("\"active\":\"") + (stored ? status : "") + "\"";
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(reply, listed.c_str()), reply);
}

// the server takes a status only with a profile id of 1 to 32 lowercase letters or digits joined by single dashes,
// so the built-in keyboard is sent as its own id and never as "". A fretboard an older build made active is not
// what the keys run, before or after a restart
void test_the_status_and_the_list_name_the_profile_the_keys_run() {
    FakeFlash flash;
    char reply[600];
    {
        ProfileStore s(flash);
        s.begin();
        expectKeys(s, "piano-88", false);  // nothing active
        TEST_ASSERT_TRUE(command(s, std::string("put ") + kFrets, reply, sizeof reply));
        TEST_ASSERT_EQUAL(ProfileStore::Ok, s.save(make("keys")));
        TEST_ASSERT_EQUAL(ProfileStore::Ok, s.setActive("guitar"));  // what an older build allowed
        expectKeys(s, "piano-88", false);
    }
    {
        ProfileStore s(flash);
        s.begin();
        expectKeys(s, "piano-88", false);  // the type is read back at start-up
        TEST_ASSERT_TRUE(command(s, "switch keys", reply, sizeof reply));
        expectKeys(s, "keys", true);
    }
    ProfileStore s(flash);
    s.begin();
    expectKeys(s, "keys", true);
    // keys' record goes bad after start-up. The keys go on with the copy read when it was applied, so the status
    // names it until the console applies the active profile again and gets the built-in one
    flash.raw()[(size_t)2 * flash.sectorSize() + 30] ^= 0x01;
    expectKeys(s, "keys", true);
    TEST_ASSERT_EQUAL_STRING("piano-88", s.activeOrDefault().id);
    expectKeys(s, "piano-88", false);
    TEST_ASSERT_EQUAL(ProfileStore::Ok, s.save(make("keys")));  // put again: a new record that reads back
    expectKeys(s, "keys", true);
    // once more, so the next record lands in the sector that went bad: the mark went with the old record
    TEST_ASSERT_EQUAL(ProfileStore::Ok, s.save(make("keys")));
    expectKeys(s, "keys", true);
    TEST_ASSERT_EQUAL_STRING("keys", s.activeOrDefault().id);
    expectKeys(s, "keys", true);
    TEST_ASSERT_EQUAL(ProfileStore::Ok, s.remove("keys"));
    expectKeys(s, "piano-88", false);
    // storage that never started
    FakeFlash small(5);
    ProfileStore none(small);
    TEST_ASSERT_EQUAL(ProfileStore::BadFlash, none.begin());
    expectKeys(none, "piano-88", false);
}

// passes everything to a FakeFlash and counts the reads
class CountingFlash : public Flash {
   public:
    explicit CountingFlash(FakeFlash &inner) : inner_(inner) {}
    uint32_t sectorSize() const override { return inner_.sectorSize(); }
    uint32_t sectorCount() const override { return inner_.sectorCount(); }
    bool erase(uint32_t sector) override { return inner_.erase(sector); }
    bool read(uint32_t address, void *out, size_t length) const override {
        reads++;
        return inner_.read(address, out, length);
    }
    bool program(uint32_t address, const void *data, size_t length) override {
        return inner_.program(address, data, length);
    }
    mutable long reads = 0;

   private:
    FakeFlash &inner_;
};

// the main loop asks for the status's profile id on every pass, so the answer comes from memory
void test_the_status_profile_id_reads_no_flash() {
    FakeFlash inner;
    CountingFlash flash(inner);
    ProfileStore s(flash);
    s.begin();
    TEST_ASSERT_EQUAL(ProfileStore::Ok, s.save(make("keys")));
    TEST_ASSERT_EQUAL(ProfileStore::Ok, s.setActive("keys"));
    char id[limits::kIdMax + 1];
    flash.reads = 0;
    for (int i = 0; i < 1000; i++) {
        TEST_ASSERT_TRUE(s.keysProfileId(id, sizeof id));
    }
    TEST_ASSERT_EQUAL_STRING("keys", id);
    TEST_ASSERT_EQUAL(0, flash.reads);
    TEST_ASSERT_EQUAL(ProfileStore::Ok, s.remove("keys"));
    flash.reads = 0;
    TEST_ASSERT_FALSE(s.keysProfileId(id, sizeof id));
    TEST_ASSERT_EQUAL_STRING("piano-88", id);
    TEST_ASSERT_EQUAL(0, flash.reads);
}

// ----- the pointer and the limits over a long run -----

// the pointer holds the index plus one, so the eighth profile is 8: a check of 8 or more would clear it at every
// start-up of a hub with eight profiles and the eighth active
void test_the_eighth_profile_stays_active_across_a_restart() {
    FakeFlash flash;
    {
        ProfileStore s(flash);
        s.begin();
        for (int i = 1; i <= 8; i++) {
            char id[16];
            snprintf(id, sizeof id, "p%d", i);
            TEST_ASSERT_EQUAL(ProfileStore::Ok, s.save(make(id)));
        }
        TEST_ASSERT_EQUAL(ProfileStore::Ok, s.setActive("p8"));
    }
    TEST_ASSERT_EQUAL(8, (int)pointerInFlash(flash));
    ProfileStore s(flash);
    s.begin();
    TEST_ASSERT_FALSE(s.takeUnreadableActive());
    TEST_ASSERT_EQUAL(8, (int)pointerInFlash(flash));
    char id[40];
    TEST_ASSERT_TRUE(s.activeId(id, sizeof id));
    TEST_ASSERT_EQUAL_STRING("p8", id);
    TEST_ASSERT_EQUAL_STRING("p8", s.activeOrDefault().id);
}

// lets the clock run for ms with the main loop's tick() every 10 minutes of it
static void quietSpell(ProfileStore &s, FakeClock &clock, uint64_t ms) {
    const uint32_t kStep = 600000;
    while (ms > 0) {
        uint32_t step = ms > kStep ? kStep : (uint32_t)ms;
        clock.advance(step);
        ms -= step;
        s.tick();
    }
}

// the limits measure time as unsigned differences of the millisecond counter, which wraps every 2^32 ms. tick() on
// every loop pass keeps their time stamps fresh, so a quiet spell that ends just past a whole wrap is not taken for a
// short one: one save then 2^32 ms and 10 s gave back 7 of the 8 saves, the whole burst then the same spell gave back
// none and a switch 2^32 ms and half a second after the last was refused once
void test_a_quiet_spell_of_a_whole_wrap_gives_back_the_full_limits() {
    const uint64_t kWrap = 1ull << 32;
    for (int spent = 1; spent <= 8; spent += 7) {
        FakeFlash flash;
        FakeClock clock;
        clock.now = 5000;
        ProfileStore s(flash, &clock);
        s.begin();
        for (int i = 0; i < spent; i++) {
            TEST_ASSERT_EQUAL(ProfileStore::Ok, s.save(make("a", 30 + i, 90)));
        }
        quietSpell(s, clock, kWrap + 10000);
        for (int i = 0; i < 8; i++) {
            TEST_ASSERT_EQUAL_MESSAGE(ProfileStore::Ok, s.save(make("a", 40 + i, 90)), "the burst came back short");
        }
        TEST_ASSERT_EQUAL(ProfileStore::TooSoon, s.save(make("a")));
    }
    FakeFlash flash;
    FakeClock clock;
    ProfileStore s(flash, &clock);
    s.begin();
    TEST_ASSERT_EQUAL(ProfileStore::Ok, s.save(make("a")));
    TEST_ASSERT_EQUAL(ProfileStore::Ok, s.save(make("b")));
    TEST_ASSERT_EQUAL(ProfileStore::Ok, s.setActive("a"));
    quietSpell(s, clock, kWrap + 500);
    TEST_ASSERT_EQUAL(ProfileStore::Ok, s.setActive("b"));
    TEST_ASSERT_EQUAL(ProfileStore::TooSoon, s.setActive("a"));  // the gap still holds after it
    // tick() writes nothing
    long steps = flash.steps();
    quietSpell(s, clock, 3600000);
    TEST_ASSERT_EQUAL(steps, flash.steps());
}

// a and b stored, then switches between them, then one flipped bit (bit 0 of byte 2) in a pointer sector's header.
// Two switches leave every record in sector 16. 520 fill sector 16 and go on in sector 17, whose header is then hit
// while sector 16 still holds older choices
static void damagedPointerLog(FakeFlash &flash, int switches, uint32_t sector) {
    ProfileStore s(flash);
    s.begin();
    TEST_ASSERT_EQUAL(ProfileStore::Ok, s.save(make("a")));
    TEST_ASSERT_EQUAL(ProfileStore::Ok, s.save(make("b")));
    for (int i = 0; i < switches; i++) {
        TEST_ASSERT_EQUAL(ProfileStore::Ok, s.setActive(i % 2 ? "b" : "a"));
    }
    flash.raw()[(size_t)sector * flash.sectorSize() + 2] ^= 0x01;
    AppendLog log(flash, ProfileStore::kPointerSector, ProfileStore::kPointerSector + 1, ProfileStore::kPointerMagic);
    TEST_ASSERT_TRUE(log.damaged());
}

// a damaged pointer log refuses every read and write, so every switch failed (after a restart too) and the earlier
// choice went without a word. The store starts the log again: no profile is active, the console says so once and a
// switch works and is still there after a restart
void test_a_damaged_pointer_log_is_started_again() {
    const int switches[] = {2, 520};
    const uint32_t sectors[] = {ProfileStore::kPointerSector, ProfileStore::kPointerSector + 1};
    for (int c = 0; c < 2; c++) {
        FakeFlash flash;
        damagedPointerLog(flash, switches[c], sectors[c]);
        ProfileStore s(flash);
        TEST_ASSERT_EQUAL(ProfileStore::Ok, s.begin());
        TEST_ASSERT_TRUE(s.takeUnreadableActive());  // the console says the active profile could not be read
        TEST_ASSERT_FALSE(s.takeUnreadableActive());
        char id[40];
        TEST_ASSERT_FALSE(s.activeId(id, sizeof id));
        TEST_ASSERT_EQUAL_STRING("piano-88", s.activeOrDefault().id);
        TEST_ASSERT_EQUAL(0, (int)pointerInFlash(flash));
        TEST_ASSERT_EQUAL(ProfileStore::Ok, s.setActive("a"));
        ProfileStore again(flash);
        again.begin();
        TEST_ASSERT_FALSE(again.takeUnreadableActive());
        TEST_ASSERT_TRUE(again.activeId(id, sizeof id));
        TEST_ASSERT_EQUAL_STRING("a", id);
        TEST_ASSERT_EQUAL(ProfileStore::Ok, again.setActive("b"));
    }
}

// a power cut at every step of that recovery: the next start finishes it or finds it done, no older choice ever comes
// back as the active profile and a switch afterwards works and survives a restart
void test_a_power_cut_at_every_step_of_the_pointer_log_recovery() {
    const int switches[] = {2, 520};
    const uint32_t sectors[] = {ProfileStore::kPointerSector, ProfileStore::kPointerSector + 1};
    for (int c = 0; c < 2; c++) {
        long full = -1;
        int cuts = 0, said = 0;
        for (long cut = 0; full < 0 || cut <= full; cut++) {
            FakeFlash flash;
            damagedPointerLog(flash, switches[c], sectors[c]);
            flash.resetCounters();
            flash.cutAfter(cut);
            {
                ProfileStore s(flash);
                s.begin();
            }
            flash.restorePower();
            if (full < 0 && flash.steps() < cut) {
                full = flash.steps();  // the recovery's own steps, with nothing cut
            }
            ProfileStore again(flash);
            TEST_ASSERT_EQUAL(ProfileStore::Ok, again.begin());
            said += again.takeUnreadableActive() ? 1 : 0;
            char id[40];
            TEST_ASSERT_FALSE_MESSAGE(again.activeId(id, sizeof id), "an older choice came back after a cut");
            TEST_ASSERT_EQUAL(ProfileStore::Ok, again.setActive("b"));
            ProfileStore third(flash);
            third.begin();
            TEST_ASSERT_TRUE(third.activeId(id, sizeof id));
            TEST_ASSERT_EQUAL_STRING("b", id);
            cuts++;
            TEST_ASSERT_TRUE(cut < 1000);
        }
        char line[100];
        snprintf(line, sizeof line, "pointer log recovery (%d switches): %ld steps, %d cuts, said again after %d", switches[c],
                 full, cuts, said);
        TEST_MESSAGE(line);
        TEST_ASSERT_TRUE(full >= 4);  // two erases of two steps each
    }
}

// ----- a profile an earlier build saved that this build refuses -----

// keys saved twice by an earlier build that took names this build refuses: notes 36 to 96 first, then 21 to 108 with
// such a name, the save the owner made last. With otherActive a second profile is stored and made active in its place
static void savedTwiceWithTheSecondRefused(FakeFlash &flash, uint8_t byte, size_t at, bool otherActive) {
    ProfileStore s(flash);
    s.begin();
    TEST_ASSERT_EQUAL(ProfileStore::Ok, s.save(make("keys", 36, 96)));
    TEST_ASSERT_EQUAL(ProfileStore::Ok, s.save(make("keys", 21, 108)));  // into keys' second sector
    if (otherActive) {
        TEST_ASSERT_EQUAL(ProfileStore::Ok, s.save(make("other", 48, 72)));
    }
    TEST_ASSERT_EQUAL(ProfileStore::Ok, s.setActive(otherActive ? "other" : "keys"));
    makeUnreadableByThisBuild(flash, 1, byte, at);
}

static const char *kRefusedReply =
    "{\"ok\":false,\"message\":\"that profile was saved by earlier firmware and this firmware refuses it: put it again "
    "or remove it\"}";
static const char *kPutKeysAgain =
    "put {\"id\":\"keys\",\"name\":\"Keys again\",\"type\":\"keyboard\",\"notes\":{\"lowest\":48,\"highest\":84},"
    "\"geometry\":{\"white_key_mm\":23.5},\"leds\":{\"layout\":\"per-key\"}}";

// with keys active, an accented letter (s2) or a DEL (s5) in its last save: the pointer is cleared, the start-up line
// is said and the keys use piano-88. Nothing names keys and its first save never comes back in its place
void test_a_refused_last_save_never_brings_back_the_first() {
    const uint8_t bytes[] = {0xC3, 0x7F};
    for (int b = 0; b < 2; b++) {
        FakeFlash flash;
        savedTwiceWithTheSecondRefused(flash, bytes[b], (size_t)b, false);
        ProfileStore s(flash);
        TEST_ASSERT_EQUAL(ProfileStore::Ok, s.begin());
        TEST_ASSERT_TRUE(s.takeUnreadableActive());  // the console says the active profile could not be read
        TEST_ASSERT_EQUAL(0, (int)pointerInFlash(flash));
        TEST_ASSERT_EQUAL(0, s.count());
        TEST_ASSERT_EQUAL_STRING("piano-88", s.activeOrDefault().id);
        expectKeys(s, "piano-88", false);
        char reply[600];
        TEST_ASSERT_TRUE(command(s, "list", reply, sizeof reply));
        TEST_ASSERT_EQUAL_STRING("{\"ok\":true,\"active\":\"\",\"profiles\":[]}", reply);
        Profile p;
        TEST_ASSERT_NOT_EQUAL(ProfileStore::Ok, s.load("keys", p));
        bool changed = true;
        TEST_ASSERT_FALSE(command(s, "switch keys", reply, sizeof reply, &changed));
        TEST_ASSERT_EQUAL_STRING(kRefusedReply, reply);
        TEST_ASSERT_FALSE(changed);
        TEST_ASSERT_EQUAL_STRING("piano-88", s.activeOrDefault().id);
    }
}

// keys not active (s3): the list leaves it out and a switch to it is refused, so its first save cannot become active
// either, before or after a restart
void test_a_refused_profile_that_is_not_active_is_not_listed_or_switched_to() {
    FakeFlash flash;
    savedTwiceWithTheSecondRefused(flash, 0xC3, 0, true);
    for (int restart = 0; restart < 2; restart++) {
        ProfileStore s(flash);
        s.begin();
        TEST_ASSERT_FALSE(s.takeUnreadableActive());
        char reply[600];
        TEST_ASSERT_TRUE(command(s, "list", reply, sizeof reply));
        TEST_ASSERT_EQUAL_STRING(
            "{\"ok\":true,\"active\":\"other\",\"profiles\":[{\"id\":\"other\",\"name\":\"Profile other\"}]}", reply);
        bool changed = true;
        TEST_ASSERT_FALSE(command(s, "switch keys", reply, sizeof reply, &changed));
        TEST_ASSERT_EQUAL_STRING(kRefusedReply, reply);
        TEST_ASSERT_FALSE(changed);
        TEST_ASSERT_NOT_EQUAL(ProfileStore::Ok, s.setActive("keys"));
        TEST_ASSERT_EQUAL_STRING("other", s.activeOrDefault().id);
        expectKeys(s, "other", true);
    }
}

// the owner can save it again or remove it. The put goes in its place and carries on its sequence, so it is the save
// a restart reads. A later put lands on the refused record's sector. The remove leaves nothing to list or switch to
// and a put after it starts afresh
void test_a_refused_profile_can_be_put_again_or_removed() {
    {
        FakeFlash flash;
        savedTwiceWithTheSecondRefused(flash, 0xC3, 0, false);
        ProfileStore s(flash);
        s.begin();
        char reply[600];
        TEST_ASSERT_TRUE_MESSAGE(command(s, kPutKeysAgain, reply, sizeof reply), reply);
        TEST_ASSERT_TRUE_MESSAGE(command(s, "switch keys", reply, sizeof reply), reply);
        for (int round = 0; round < 2; round++) {
            ProfileStore again(flash);
            again.begin();
            TEST_ASSERT_FALSE(again.takeUnreadableActive());
            Profile p;
            TEST_ASSERT_EQUAL(ProfileStore::Ok, again.load("keys", p));
            TEST_ASSERT_EQUAL(48, p.lowest);
            TEST_ASSERT_EQUAL(84, p.highest);
            TEST_ASSERT_EQUAL(1, again.count());
            expectKeys(again, "keys", true);
            TEST_ASSERT_TRUE(command(again, kPutKeysAgain, reply, sizeof reply));  // the next one
        }
    }
    FakeFlash flash;
    savedTwiceWithTheSecondRefused(flash, 0x7F, 1, false);
    ProfileStore s(flash);
    s.begin();
    char reply[600];
    TEST_ASSERT_TRUE_MESSAGE(command(s, "remove keys", reply, sizeof reply), reply);
    TEST_ASSERT_EQUAL_STRING("{\"ok\":true}", reply);
    ProfileStore again(flash);
    again.begin();
    TEST_ASSERT_EQUAL(0, again.count());
    TEST_ASSERT_FALSE(command(again, "switch keys", reply, sizeof reply));
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(reply, "no profile with that id"), reply);
    TEST_ASSERT_FALSE(command(again, "remove keys", reply, sizeof reply));
    TEST_ASSERT_TRUE_MESSAGE(command(again, kPutKeysAgain, reply, sizeof reply), reply);
    ProfileStore third(flash);
    third.begin();
    Profile p;
    TEST_ASSERT_EQUAL(ProfileStore::Ok, third.load("keys", p));
    TEST_ASSERT_EQUAL(48, p.lowest);
}

// a refused profile keeps its place, so its owner can still put it again or remove it, until a new profile finds no
// other place: then the new one takes it
void test_a_refused_place_goes_to_a_new_profile_only_when_no_other_is_free() {
    FakeFlash flash;
    savedTwiceWithTheSecondRefused(flash, 0xC3, 0, false);
    ProfileStore s(flash);
    s.begin();
    char reply[600];
    for (int i = 1; i <= 7; i++) {
        char id[16];
        snprintf(id, sizeof id, "p%d", i);
        TEST_ASSERT_EQUAL(ProfileStore::Ok, s.save(make(id)));
        TEST_ASSERT_FALSE(command(s, "switch keys", reply, sizeof reply));
        TEST_ASSERT_EQUAL_STRING_MESSAGE(kRefusedReply, reply, id);  // keys is still there
    }
    TEST_ASSERT_EQUAL(7, s.count());
    TEST_ASSERT_EQUAL(ProfileStore::Ok, s.save(make("p8")));  // no free place left: it takes keys'
    TEST_ASSERT_EQUAL(8, s.count());
    TEST_ASSERT_FALSE(command(s, "switch keys", reply, sizeof reply));
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(reply, "no profile with that id"), reply);
    ProfileStore again(flash);
    again.begin();
    TEST_ASSERT_EQUAL(8, again.count());
    Profile p;
    TEST_ASSERT_EQUAL(ProfileStore::Ok, again.load("p8", p));
    TEST_ASSERT_EQUAL(ProfileStore::Full, again.save(make("p9")));
}

// a power cut at every step of that put: after the restart keys is the new save or still refused, never the first
void test_a_power_cut_at_every_step_of_a_put_over_a_refused_profile() {
    int cut = 0, refused = 0, saved = 0;
    for (bool done = false; !done; cut++) {
        FakeFlash flash;
        savedTwiceWithTheSecondRefused(flash, 0xC3, 0, false);
        {
            ProfileStore s(flash);
            s.begin();
            flash.cutAfter(cut);
            char reply[600];
            done = command(s, kPutKeysAgain, reply, sizeof reply);
            flash.restorePower();
        }
        ProfileStore again(flash);
        again.begin();
        Profile p;
        char reply[600];
        if (again.load("keys", p) == ProfileStore::Ok) {
            TEST_ASSERT_EQUAL_MESSAGE(48, p.lowest, "the first save came back after a cut");
            TEST_ASSERT_EQUAL(1, again.count());
            saved++;
        } else {
            TEST_ASSERT_EQUAL(0, again.count());
            TEST_ASSERT_FALSE(command(again, "switch keys", reply, sizeof reply));
            TEST_ASSERT_EQUAL_STRING(kRefusedReply, reply);
            refused++;
        }
        TEST_ASSERT_TRUE(cut < 100000);
    }
    char line[80];
    snprintf(line, sizeof line, "put over a refused profile: %d cuts, %d still refused, %d saved", cut, refused, saved);
    TEST_MESSAGE(line);
    TEST_ASSERT_TRUE(cut > 100);  // the put really took many steps
    TEST_ASSERT_TRUE(refused > 100);
    TEST_ASSERT_TRUE(saved >= 1);
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_refusals_that_write_nothing_leave_the_save_limit_alone);
    RUN_TEST(test_switch_refusals_leave_the_switch_limit_alone);
    RUN_TEST(test_a_failed_write_still_uses_a_save);
    RUN_TEST(test_saves_come_in_a_burst_of_eight_then_one_a_minute);
    RUN_TEST(test_switches_keep_their_two_second_limit);
    RUN_TEST(test_the_reply_to_a_put_too_soon_says_how_long_to_wait);
    RUN_TEST(test_the_limits_hold_across_the_millisecond_wrap);
    RUN_TEST(test_a_remove_whose_pointer_clear_fails_keeps_the_profile);
    RUN_TEST(test_a_failed_remove_of_the_active_profile_says_so);
    RUN_TEST(test_a_pointer_to_a_profile_this_build_cannot_read_is_cleared_at_start_up);
    RUN_TEST(test_a_pointer_to_a_removed_profile_is_cleared_at_start_up);
    RUN_TEST(test_a_pointer_to_an_index_with_no_record_is_cleared_at_start_up);
    RUN_TEST(test_a_stale_pointer_that_cannot_be_cleared_never_activates_a_new_profile);
    RUN_TEST(test_a_day_of_switches_and_removals_stays_inside_the_log_figure);
    RUN_TEST(test_a_switch_to_a_profile_that_cannot_be_read_is_refused_in_words);
    RUN_TEST(test_the_list_names_no_active_profile_when_the_hub_runs_piano_88);
    RUN_TEST(test_the_status_and_the_list_name_the_profile_the_keys_run);
    RUN_TEST(test_the_status_profile_id_reads_no_flash);
    RUN_TEST(test_the_eighth_profile_stays_active_across_a_restart);
    RUN_TEST(test_a_quiet_spell_of_a_whole_wrap_gives_back_the_full_limits);
    RUN_TEST(test_a_damaged_pointer_log_is_started_again);
    RUN_TEST(test_a_power_cut_at_every_step_of_the_pointer_log_recovery);
    RUN_TEST(test_a_refused_last_save_never_brings_back_the_first);
    RUN_TEST(test_a_refused_profile_that_is_not_active_is_not_listed_or_switched_to);
    RUN_TEST(test_a_refused_profile_can_be_put_again_or_removed);
    RUN_TEST(test_a_refused_place_goes_to_a_new_profile_only_when_no_other_is_free);
    RUN_TEST(test_a_power_cut_at_every_step_of_a_put_over_a_refused_profile);
    return UNITY_END();
}
