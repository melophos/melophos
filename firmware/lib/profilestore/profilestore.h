#pragma once

#include <stddef.h>
#include <stdint.h>

#include "hal.h"
#include "profile.h"
#include "recordpair.h"

namespace melophos {

// profiles in flash. Each of up to 8 profiles owns two sectors and each save
// goes to the sector that does NOT hold the current copy, so a power cut at
// any point leaves the old copy intact. A record is only believed when its
// magic, format version and CRC-32 all check out.
//
//   sectors 0..15  profile slots (profile i uses 2i and 2i+1)
//   sectors 16,17  the active-profile pointer: an append-only log (see AppendLog), 511 switches per erase
//
// Wear, with the limits that bound a hostile sender (a loop of commands from a phone):
//   switch  one 8 byte append and an erase every 511, over two sectors: one erase per 1022 switches.
//           Limited to one every 2 s, so at worst 43 200 a day, 42 erases a day on a sector, 2400
//           days (6.5 years) to the 100 000 cycles. Removing the active profile appends too, but each such
//           remove needs a put and a switch before it, so about 720 a day (722 in test_store's day, which starts
//           with the whole burst): about 43 920 appends, 43 erases a day on a sector, about 2300 days (6.4 years)
//   save    one erase of one of the profile's two sectors (a remove is a save of a removal record). Limited to
//           8 back to back, then one a minute, so 1440 a day in the long run (at most 1448 in a day that starts
//           with the whole burst, 1447 in test_profile's day), 720 on each sector of that profile, 139 days to
//           100 000 cycles
//   ordinary day: 3 saves and 10 switches is 3 erases and about 0 for switches
class ProfileStore {
   public:
    static const int kMaxProfiles = 8;
    static const uint32_t kSectorsNeeded = kMaxProfiles * 2 + 2;
    static const uint16_t kFormat = 1;
    // the active pointer: an AppendLog over this sector and the next, with this magic ("ACTV")
    static const uint32_t kPointerSector = kMaxProfiles * 2;
    static const uint32_t kPointerMagic = 0x41435456;
    // the rate limits. Saves and removes come in a burst of up to kSaveBurst back to back (so every profile can be
    // put at once) and one more is earned every kSaveRefillMs, so the long-run
    // rate is one a minute. A switch waits kSwitchGapMs after the last one
    static const uint32_t kSaveBurst = kMaxProfiles;
    static const uint32_t kSaveRefillMs = 60000;
    static const uint32_t kSwitchGapMs = 2000;

    // Unreadable: the profile is listed but its record no longer reads back (it went bad after start-up).
    // Refused: the profile's last save passes its checksum but this build refuses it (an earlier build saved it)
    enum Status : uint8_t { Ok, BadFlash, Full, NotFound, WriteFailed, Invalid, TooSoon, Unreadable, Refused };

    // the rate limits apply only with a clock. The board passes its own. Without one (host tests of other
    // features) every save and switch is allowed
    explicit ProfileStore(Flash &flash, Clock *clock = nullptr)
        : flash_(flash), clock_(clock), activeLog_(flash, kPointerSector, kPointerSector + 1, kPointerMagic) {}

    // scans flash; a chip that is too small or unreadable reports BadFlash. A pointer that names a profile this
    // build cannot read is cleared here (see takeUnreadableActive). A profile whose last save this build refuses
    // keeps its place, marked refused, so its earlier save never stands in for it: it is not listed, load and
    // setActive answer Refused and a save or remove of its id goes in its place and carries on its sequence
    Status begin();
    // validates by round trip before touching flash
    Status save(const Profile &p);
    // clears the active pointer first when the profile is the active one: if that fails, nothing is removed
    Status remove(const char *id);
    Status load(const char *id, Profile &out) const;
    Status setActive(const char *id);

    int count() const;
    bool idAt(int position, char *out, size_t cap) const;
    // the active profile or the built-in default when none is set or the
    // chosen one has gone missing. The console applies what this returns, so an active profile that no longer
    // reads back here is remembered and keysProfileId stops naming it
    Profile activeOrDefault() const;
    // from memory: the pointer is read from flash at begin() and kept up to date by every write after that
    bool activeId(char *out, size_t cap) const;
    // the profile the keys run, from memory so the main loop can ask on every pass: the active profile when it is a
    // keyboard that read back the last time it was applied, otherwise the built-in piano-88. Writes the id and
    // returns true only for a stored profile, so the status names piano-88 where the list says "": both come from
    // here and cannot disagree
    bool keysProfileId(char *out, size_t cap) const;
    // true once after begin() found the pointer naming a profile this build cannot read (one an older build saved
    // that this build refuses or one removed while the pointer stayed) and cleared it. Also true once after it found
    // the pointer's log damaged and started it again. The console says so
    bool takeUnreadableActive();
    // once per loop pass: brings the rate limits up to date so their time stamps never fall far behind the clock.
    // Writes nothing
    void tick();

    static const char *message(Status s);
    // what a refusal means in words, into out. For TooSoon it says which limit and how many seconds to wait
    void describe(Status s, char *out, size_t cap) const;

   private:
    struct Slot {
        bool valid;
        bool tombstone;
        uint32_t seq;
        char id[limits::kIdMax + 1];
        ProfileType type;          // from the record, read at begin() or written since
        mutable bool unreadable;  // the record failed to read back when activeOrDefault last read it
        bool refused;             // the record passes its checksum but this build refuses it (see begin)
    };
    struct Entry {
        Slot slot[2];
    };

    Flash &flash_;
    Entry entries_[kMaxProfiles] = {};
    Clock *clock_;
    AppendLog activeLog_;
    uint32_t active_ = 0;  // the log's last value: 0 for none, otherwise the profile index plus one
    bool unreadableActive_ = false;
    bool appendActive(uint32_t value);
    bool restartPointerLog();
    bool liveAt(uint32_t pointer) const;

    // the limits are checked before a write and spent only on a write that is attempted: a refusal that touches no
    // flash (an unknown id, a full store, the profile already active) leaves them as they were. All time arithmetic
    // is unsigned differences, so a time stamp left for a whole 49.7 day wrap of the millisecond counter would make
    // a long quiet spell look short. tick() on every loop pass keeps every stamp minutes old at most
    uint32_t saveTokens_ = kSaveBurst;
    uint32_t saveEarnFromMs_ = 0;  // below a full burst: when the minute that earns the next save began
    uint32_t lastSwitchMs_ = 0;
    bool switched_ = false;
    uint32_t waitMs_ = 0;  // what the last TooSoon asked the sender to wait
    bool waitForSave_ = false;
    uint32_t now() const { return clock_ ? clock_->nowMs() : 0; }
    void refill(uint32_t nowMs);
    bool saveAllowed(uint32_t nowMs);
    void spendSave(uint32_t nowMs);
    bool switchAllowed(uint32_t nowMs);
    bool ready_ = false;

    bool readRecord(uint32_t sector, uint8_t *payload, size_t cap, size_t &length, uint32_t &seq,
                    bool &tombstone) const;
    Status writeRecord(uint32_t sector, const uint8_t *payload, size_t length, uint32_t seq, bool tombstone);
    int findEntry(const char *id) const;
    int newest(const Entry &e) const;
    Status writeProfileRecord(const Profile &p, bool tombstone);
};

}  // namespace melophos
