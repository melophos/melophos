#include "profilestore.h"

#include <stdio.h>
#include <string.h>

namespace melophos {

namespace {

const uint32_t kMagic = 0x52504C4Du;  // "MLPR"
const size_t kHeader = 20;
const size_t kMaxPayload = 128;

void put32(uint8_t *d, uint32_t v) {
    d[0] = (uint8_t)v;
    d[1] = (uint8_t)(v >> 8);
    d[2] = (uint8_t)(v >> 16);
    d[3] = (uint8_t)(v >> 24);
}
uint32_t get32(const uint8_t *d) {
    return d[0] | ((uint32_t)d[1] << 8) | ((uint32_t)d[2] << 16) | ((uint32_t)d[3] << 24);
}

}  // namespace

const char *ProfileStore::message(Status s) {
    switch (s) {
        case Ok:
            return "ok";
        case BadFlash:
            return "profile storage is missing or too small";
        case Full:
            return "profile storage is full: remove a profile first (8 at most)";
        case NotFound:
            return "no profile with that id";
        case WriteFailed:
            return "the flash write failed: the previous profile is unchanged";
        case TooSoon:
            return "too many profile changes: wait a moment and try again";
        case Refused:
            return "that profile was saved by earlier firmware and this firmware refuses it: put it again or remove it";
        case Unreadable:
            return "that profile could not be read from flash: put it again or remove it";
        case Invalid:
        default:
            return "the profile is not valid";
    }
}

void ProfileStore::describe(Status s, char *out, size_t cap) const {
    if (s != TooSoon || waitMs_ == 0) {
        snprintf(out, cap, "%s", message(s));
        return;
    }
    unsigned seconds = (unsigned)((waitMs_ + 999) / 1000);  // rounded up, so waiting that long is always enough
    const char *unit = seconds == 1 ? "second" : "seconds";
    if (waitForSave_) {
        snprintf(out, cap, "too many profile saves and removes in a row: wait %u %s and try again (%u back to back, then one a minute)",
                 seconds, unit, (unsigned)kSaveBurst);
    } else {
        snprintf(out, cap, "too many profile switches: wait %u %s and try again (one every %u seconds)", seconds, unit,
                 (unsigned)(kSwitchGapMs / 1000));
    }
}

// header: magic, format(2), flags(2), seq, length(2), pad(2), crc over the
// header with a zero crc field plus the payload
bool ProfileStore::readRecord(uint32_t sector, uint8_t *payload, size_t cap, size_t &length, uint32_t &seq,
                              bool &tombstone) const {
    uint8_t h[kHeader];
    uint32_t base = sector * flash_.sectorSize();
    if (!flash_.read(base, h, kHeader) || get32(h) != kMagic) {
        return false;
    }
    uint16_t format = (uint16_t)(h[4] | (h[5] << 8));
    uint16_t flags = (uint16_t)(h[6] | (h[7] << 8));
    seq = get32(h + 8);
    length = (size_t)(h[12] | (h[13] << 8));
    uint32_t crc = get32(h + 16);
    if (format != 1 || length > kMaxPayload || length > cap || flags > 1) {
        return false;
    }
    if (length && !flash_.read(base + kHeader, payload, length)) {
        return false;
    }
    uint8_t zeroed[kHeader];
    memcpy(zeroed, h, kHeader);
    put32(zeroed + 16, 0);
    uint32_t actual = crc32(payload, length, crc32(zeroed, kHeader));
    if (actual != crc) {
        return false;
    }
    tombstone = (flags & 1) != 0;
    return true;
}

ProfileStore::Status ProfileStore::writeRecord(uint32_t sector, const uint8_t *payload, size_t length,
                                               uint32_t seq, bool tombstone) {
    uint8_t record[kHeader + kMaxPayload];
    if (length > kMaxPayload) {
        return Invalid;
    }
    put32(record, kMagic);
    record[4] = (uint8_t)kFormat;
    record[5] = 0;
    record[6] = tombstone ? 1 : 0;
    record[7] = 0;
    put32(record + 8, seq);
    record[12] = (uint8_t)length;
    record[13] = (uint8_t)(length >> 8);
    record[14] = record[15] = 0;
    put32(record + 16, 0);
    memcpy(record + kHeader, payload, length);
    put32(record + 16, crc32(record + kHeader, length, crc32(record, kHeader)));

    uint32_t base = sector * flash_.sectorSize();
    if (!flash_.erase(sector)) {
        return WriteFailed;
    }
    // payload first and the magic last: a cut leaves a record whose magic or
    // CRC fails, so it is ignored and the other slot still holds the old copy
    if (!flash_.program(base + 4, record + 4, kHeader + length - 4)) {
        return WriteFailed;
    }
    if (!flash_.program(base, record, 4)) {
        return WriteFailed;
    }
    return Ok;
}

ProfileStore::Status ProfileStore::begin() {
    ready_ = false;
    if (flash_.sectorCount() < kSectorsNeeded || flash_.sectorSize() < kHeader + kMaxPayload) {
        return BadFlash;
    }
    memset(entries_, 0, sizeof entries_);
    for (int i = 0; i < kMaxProfiles; i++) {
        for (int s = 0; s < 2; s++) {
            uint8_t payload[kMaxPayload];
            size_t len;
            uint32_t seq;
            bool tomb;
            Slot &slot = entries_[i].slot[s];
            if (!readRecord((uint32_t)(i * 2 + s), payload, sizeof payload, len, seq, tomb)) {
                continue;
            }
            Profile p;
            if (tomb) {
                if (len == 0 || len > limits::kIdMax) {
                    continue;
                }
                memcpy(slot.id, payload, len);
                slot.id[len] = '\0';
            } else {
                if (decodeProfile(payload, len, p)) {
                    strcpy(slot.id, p.id);
                    slot.type = p.type;
                } else {
                    // it passes its checksum, so an earlier build saved it under rules this build no longer takes.
                    // Skipping it would let the profile's earlier save in the other sector stand in for the one the
                    // owner made last. The id leads the record (see encodeProfile), so a put or remove can find it
                    size_t n = len < limits::kIdMax ? len : limits::kIdMax;
                    memcpy(slot.id, payload, n);
                    slot.id[n] = '\0';
                    slot.refused = true;
                }
            }
            slot.valid = true;
            slot.tombstone = tomb;
            slot.seq = seq;
        }
    }
    uint32_t v = 0;
    if (activeLog_.damaged()) {
        // records behind a pointer sector header that does not check out: the log refuses every read and write (see
        // AppendLog::damaged), so every switch would fail for good. It is started again with no profile active
        restartPointerLog();
        active_ = 0;
        unreadableActive_ = true;
    } else {
        active_ = activeLog_.last(v) ? v : 0;
    }
    ready_ = true;
    if (active_ != 0 && !liveAt(active_)) {
        // the pointer names an index with no profile this build can read: a record an older build saved that this
        // build refuses or a removal whose pointer clear never landed. Left alone, a later put that reuses the index
        // would become active with no check at all, the fretboard refusal included
        appendActive(0);
        unreadableActive_ = true;
    }
    return Ok;
}

bool ProfileStore::liveAt(uint32_t pointer) const {
    if (pointer == 0 || pointer > (uint32_t)kMaxProfiles) {
        return false;
    }
    int n = newest(entries_[pointer - 1]);
    return n >= 0 && !entries_[pointer - 1].slot[n].tombstone && !entries_[pointer - 1].slot[n].refused;
}

// erases both pointer sectors, the one whose header still checks out first: until the damaged one is erased too the
// log still reads as damaged, so a power cut part way never brings back an older choice. A log over the one sector
// named twice is only read, to learn whether that sector is the damaged one. If an erase fails the log stays damaged
// and switches are refused as before
bool ProfileStore::restartPointerLog() {
    uint32_t first = kPointerSector, second = kPointerSector + 1;
    if (AppendLog(flash_, first, first, kPointerMagic).damaged()) {
        first = kPointerSector + 1;
        second = kPointerSector;
    }
    return flash_.erase(first) && flash_.erase(second);
}

bool ProfileStore::takeUnreadableActive() {
    bool was = unreadableActive_;
    unreadableActive_ = false;
    return was;
}

bool ProfileStore::appendActive(uint32_t value) {
    if (activeLog_.append(value)) {
        active_ = value;
        return true;
    }
    uint32_t v = 0;
    active_ = activeLog_.last(v) ? v : 0;  // a failed append may still have landed: believe what flash holds
    return false;
}

int ProfileStore::newest(const Entry &e) const {
    if (e.slot[0].valid && e.slot[1].valid) {
        return e.slot[0].seq >= e.slot[1].seq ? 0 : 1;
    }
    return e.slot[0].valid ? 0 : (e.slot[1].valid ? 1 : -1);
}

int ProfileStore::findEntry(const char *id) const {
    int refused = -1;
    for (int i = 0; i < kMaxProfiles; i++) {
        int n = newest(entries_[i]);
        if (n >= 0 && !entries_[i].slot[n].tombstone && !strcmp(entries_[i].slot[n].id, id)) {
            if (!entries_[i].slot[n].refused) {
                return i;
            }
            refused = refused < 0 ? i : refused;
        }
    }
    return refused;
}

ProfileStore::Status ProfileStore::writeProfileRecord(const Profile &p, bool tombstone) {
    int index = findEntry(p.id);
    if (index < 0) {
        if (tombstone) {
            return NotFound;
        }
        // reuse an index that holds nothing live: never written or removed first, then one whose last save this
        // build refuses, which nothing can use until its owner puts it again
        for (int pass = 0; pass < 2 && index < 0; pass++) {
            for (int i = 0; i < kMaxProfiles && index < 0; i++) {
                int n = newest(entries_[i]);
                bool free = n < 0 || entries_[i].slot[n].tombstone;
                if (pass == 0 ? free : !liveAt((uint32_t)i + 1)) {
                    index = i;
                }
            }
        }
        if (index < 0) {
            return Full;
        }
    }
    // the refusals above wrote nothing and leave the limit alone. From here a write is attempted and it uses a save
    // whether it works or not, since a failed write may already have erased a sector
    uint32_t t = now();
    if (!saveAllowed(t)) {
        return TooSoon;
    }
    spendSave(t);
    // the pointer must never be left on the index: for a remove of the active profile and for a new profile put
    // where a pointer that could not be cleared at start-up still points. It is cleared before anything else, so if
    // that fails nothing changes and a later put cannot become active through it
    if (active_ == (uint32_t)index + 1 && (tombstone || !liveAt(active_)) && !appendActive(0)) {
        return WriteFailed;
    }
    Entry &e = entries_[index];
    int cur = newest(e);
    int target = cur < 0 ? 0 : 1 - cur;
    uint32_t seq = cur < 0 ? 1 : e.slot[cur].seq + 1;
    uint8_t payload[kMaxPayload];
    size_t len;
    if (tombstone) {
        len = strlen(p.id);
        memcpy(payload, p.id, len);
    } else {
        len = encodeProfile(p, payload, sizeof payload);
    }
    Status s = writeRecord((uint32_t)(index * 2 + target), payload, len, seq, tombstone);
    if (s != Ok) {
        begin();  // a failed write may have torn the target: rebuild from what is really there
        return s;
    }
    Slot &slot = e.slot[target];
    slot.valid = true;
    slot.tombstone = tombstone;
    slot.seq = seq;
    strcpy(slot.id, p.id);
    slot.type = p.type;
    slot.unreadable = false;
    slot.refused = false;
    return Ok;
}

ProfileStore::Status ProfileStore::save(const Profile &p) {
    if (!ready_) {
        return BadFlash;
    }
    // the round trip proves the stored form decodes to the same profile
    uint8_t buf[kProfileBytes];
    Profile check;
    if (encodeProfile(p, buf, sizeof buf) != kProfileBytes || !decodeProfile(buf, sizeof buf, check)) {
        return Invalid;
    }
    return writeProfileRecord(p, false);
}

ProfileStore::Status ProfileStore::remove(const char *id) {
    if (!ready_) {
        return BadFlash;
    }
    Profile stub{};
    if (strlen(id) > limits::kIdMax || strlen(id) == 0) {
        return NotFound;
    }
    strcpy(stub.id, id);
    return writeProfileRecord(stub, true);
}

ProfileStore::Status ProfileStore::load(const char *id, Profile &out) const {
    if (!ready_) {
        return BadFlash;
    }
    int index = findEntry(id);
    if (index < 0) {
        return NotFound;
    }
    uint8_t payload[kMaxPayload];
    size_t len;
    uint32_t seq;
    bool tomb;
    int n = newest(entries_[index]);
    if (entries_[index].slot[n].refused) {
        return Refused;
    }
    if (!readRecord((uint32_t)(index * 2 + n), payload, sizeof payload, len, seq, tomb) || tomb ||
        !decodeProfile(payload, len, out)) {
        return Unreadable;  // listed at start-up, but the record has gone bad since
    }
    return Ok;
}

void ProfileStore::refill(uint32_t nowMs) {
    if (saveTokens_ < kSaveBurst) {
        uint32_t earned = (nowMs - saveEarnFromMs_) / kSaveRefillMs;
        if (earned >= kSaveBurst - saveTokens_) {
            saveTokens_ = kSaveBurst;  // full: saveEarnFromMs_ is set again at the next save
        } else {
            saveTokens_ += earned;
            saveEarnFromMs_ += earned * kSaveRefillMs;
        }
    }
}

void ProfileStore::tick() {
    if (clock_ == nullptr) {
        return;
    }
    uint32_t t = clock_->nowMs();
    refill(t);
    if (switched_ && t - lastSwitchMs_ >= kSwitchGapMs) {
        switched_ = false;  // the gap is over, so the old time stamp is no longer needed
    }
}

bool ProfileStore::saveAllowed(uint32_t nowMs) {
    if (clock_ == nullptr) {
        return true;
    }
    refill(nowMs);
    if (saveTokens_ > 0) {
        return true;
    }
    waitMs_ = kSaveRefillMs - (nowMs - saveEarnFromMs_);
    waitForSave_ = true;
    return false;
}

void ProfileStore::spendSave(uint32_t nowMs) {
    if (clock_ == nullptr) {
        return;
    }
    if (saveTokens_ == kSaveBurst) {
        saveEarnFromMs_ = nowMs;  // a full burst earns nothing more: the minute for the next save starts now
    }
    saveTokens_--;
}

bool ProfileStore::switchAllowed(uint32_t nowMs) {
    if (clock_ == nullptr || !switched_) {
        return true;
    }
    uint32_t since = nowMs - lastSwitchMs_;
    if (since >= kSwitchGapMs) {
        return true;
    }
    waitMs_ = kSwitchGapMs - since;
    waitForSave_ = false;
    return false;
}

ProfileStore::Status ProfileStore::setActive(const char *id) {
    if (!ready_) {
        return BadFlash;
    }
    int index = findEntry(id);
    if (index < 0) {
        return NotFound;
    }
    if (!liveAt((uint32_t)index + 1)) {
        return Refused;  // its last save is one this build refuses: never activate it or the save before it
    }
    if (active_ == (uint32_t)index + 1) {
        return Ok;  // already the active one: nothing to write
    }
    uint32_t t = now();
    if (!switchAllowed(t)) {
        return TooSoon;
    }
    switched_ = true;  // a switch attempted uses the 2 s, whether the append works or not
    lastSwitchMs_ = t;
    return appendActive((uint32_t)index + 1) ? Ok : WriteFailed;
}

bool ProfileStore::activeId(char *out, size_t cap) const {
    uint32_t v = active_;
    if (!ready_ || v == 0 || v > (uint32_t)kMaxProfiles) {
        return false;
    }
    int k = newest(entries_[v - 1]);
    if (!liveAt(v) || strlen(entries_[v - 1].slot[k].id) >= cap) {
        return false;
    }
    strcpy(out, entries_[v - 1].slot[k].id);
    return true;
}

Profile ProfileStore::activeOrDefault() const {
    char id[limits::kIdMax + 1];
    Profile p;
    if (activeId(id, sizeof id)) {
        if (load(id, p) == Ok) {
            return p;
        }
        // the record went bad after start-up and the keys get the built-in profile, so keysProfileId must stop
        // naming it. activeId found a live record, so newest() is a slot
        const Entry &e = entries_[active_ - 1];
        e.slot[newest(e)].unreadable = true;
    }
    return defaultProfile();
}

bool ProfileStore::keysProfileId(char *out, size_t cap) const {
    char id[limits::kIdMax + 1];
    if (activeId(id, sizeof id) && strlen(id) < cap) {
        const Entry &e = entries_[active_ - 1];
        const Slot &s = e.slot[newest(e)];
        if (s.type == ProfileType::Keyboard && !s.unreadable) {
            strcpy(out, id);
            return true;
        }
    }
    snprintf(out, cap, "%s", defaultProfile().id);
    return false;
}

int ProfileStore::count() const {
    int n = 0;
    for (int i = 0; i < kMaxProfiles; i++) {
        if (liveAt((uint32_t)i + 1)) {
            n++;
        }
    }
    return n;
}

bool ProfileStore::idAt(int position, char *out, size_t cap) const {
    int n = 0;
    for (int i = 0; i < kMaxProfiles; i++) {
        int k = newest(entries_[i]);
        if (liveAt((uint32_t)i + 1)) {
            if (n++ == position && strlen(entries_[i].slot[k].id) < cap) {
                strcpy(out, entries_[i].slot[k].id);
                return true;
            }
        }
    }
    return false;
}

}  // namespace melophos
