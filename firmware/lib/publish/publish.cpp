#include "publish.h"

#include <stdio.h>
#include <new>
#include <string.h>

namespace melophos {

bool validDeviceId(const char *id) {
    if (id == nullptr) {
        return false;
    }
    size_t n = strlen(id);
    if (n < 3 || n > 64) {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        char c = id[i];
        bool alnum = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
        if (!(alnum || (c == '-' && i > 0))) {
            return false;
        }
    }
    return true;
}

size_t topicFor(char *out, size_t cap, const char *deviceId, Kind kind) {
    if (!validDeviceId(deviceId) || (uint8_t)kind > (uint8_t)Kind::Status) {
        return 0;  // a kind that is not one of the three would index the sequence table out of bounds
    }
    const char *k = kind == Kind::Notes ? "notes" : kind == Kind::Session ? "session" : "status";
    int n = snprintf(out, cap, "melophos/%s/%s", deviceId, k);
    return (n > 0 && (size_t)n < cap) ? (size_t)n : 0;
}

bool formatIso8601(int64_t t, char out[21]) {
    if (t < 1577836800 || t >= 4102444800) {  // 2020-01-01 to 2100-01-01
        return false;
    }
    int64_t days = t / 86400;
    int64_t rem = t % 86400;
    // civil from days (proleptic Gregorian), after Howard Hinnant
    days += 719468;
    int64_t era = days / 146097;
    int64_t doe = days - era * 146097;
    int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t y = yoe + era * 400;
    int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    int64_t mp = (5 * doy + 2) / 153;
    int64_t d = doy - (153 * mp + 2) / 5 + 1;
    int64_t m = mp < 10 ? mp + 3 : mp - 9;
    if (m <= 2) {
        y++;
    }
    // the range check above bounds every field, but the compiler cannot see through the date arithmetic: a wide
    // scratch buffer keeps the build free of truncation warnings without changing the 20 characters written
    char tmp[64];
    snprintf(tmp, sizeof tmp, "%04d-%02d-%02dT%02d:%02d:%02dZ", (int)y, (int)m, (int)d, (int)(rem / 3600), (int)(rem % 3600 / 60),
             (int)(rem % 60));
    memcpy(out, tmp, 20);
    out[20] = '\0';
    return true;
}

// ---------- queue ----------

Lock OfflineQueue::nullLock_;

QueueEntry OfflineQueue::view(const Slot &slot) const {
    const SessionInfo &s = sessions_[slot.session];
    QueueEntry e{};
    e.id = slot.id;
    e.kind = slot.kind;
    e.boot = slot.boot;
    e.seq = slot.seq;
    memcpy(e.ref, s.ref, sizeof e.ref);
    memcpy(e.profile, s.profile, sizeof e.profile);
    memcpy(e.mode, s.mode, sizeof e.mode);
    e.startMono = s.startMono;
    e.startWall = slot.startWall;
    e.queuedMs = slot.queuedMs;
    e.eventStart = slot.eventStart;
    e.eventCount = slot.eventCount;
    return e;
}

bool OfflineQueue::sameSession(const SessionInfo &s, const QueueEntry &e) const {
    return s.users > 0 && s.startMono == e.startMono && strncmp(s.ref, e.ref, sizeof s.ref) == 0 &&
           strncmp(s.profile, e.profile, sizeof s.profile) == 0 && strncmp(s.mode, e.mode, sizeof s.mode) == 0;
}

int OfflineQueue::findSession(const QueueEntry &e) const {
    for (size_t i = 0; i < kMaxSessions; i++) {
        if (sameSession(sessions_[i], e)) {
            return (int)i;
        }
    }
    return -1;
}

int OfflineQueue::freeSession() const {
    for (size_t i = 0; i < kMaxSessions; i++) {
        if (sessions_[i].users == 0) {
            return (int)i;
        }
    }
    return -1;
}

void OfflineQueue::countDrop(const Slot &slot) {
    bool watched = watched_[0] != '\0' && strncmp(sessions_[slot.session].ref, watched_, sizeof watched_) == 0;
    if (inFlight_ != 0 && slot.id == inFlight_) {
        // handed to the broker already: counted only if its PUBACK never comes (settleInFlight)
        inFlightDropped_ = true;
        inFlightEvents_ = slot.eventCount;
        inFlightWatched_ = watched;
        return;
    }
    droppedMessages_++;
    droppedEvents_ += slot.eventCount;
    if (watched) {
        watchedLost_ = true;  // the outbox's session lost a message unsent: its record stays for the next boot
    }
}

void OfflineQueue::dropOldest() {
    if (count_ == 0) {
        return;
    }
    countDrop(slots_[head_]);
    popFrontLocked();
}

void OfflineQueue::dropAt(size_t k) {
    if (k == 0) {
        dropOldest();
        return;
    }
    // every message between the front and this one holds no events, so its events follow the front's in the ring.
    // The front's (at most 32) move up over them and the ring stays one run, oldest first
    Slot gone = slots_[(head_ + k) % kMaxMessages];
    countDrop(gone);
    Slot &front = slots_[head_];
    size_t a = gone.eventCount;
    for (size_t i = front.eventCount; i > 0 && a > 0; i--) {  // back to front: the two runs may overlap
        ring_[(ringHead_ + a + i - 1) % kMaxEvents] = ring_[(ringHead_ + i - 1) % kMaxEvents];
    }
    ringHead_ = (ringHead_ + a) % kMaxEvents;
    if (front.eventCount > 0) {
        front.eventStart = (uint16_t)ringHead_;
    }
    used_ -= a;
    sessions_[gone.session].users--;
    // the ones in front move up one place. The front keeps its id, so the network task's pop by id still finds it
    for (size_t i = k; i > 0; i--) {
        slots_[(head_ + i) % kMaxMessages] = slots_[(head_ + i - 1) % kMaxMessages];
    }
    head_ = (head_ + 1) % kMaxMessages;
    count_--;
}

size_t OfflineQueue::firstDroppable() const {
    // a stamped front was handed to the broker at least once and its PUBACK has not come back: the broker may have
    // it. It is never dropped to make room (the next goes instead), so a drop always counts events that are lost
    return count_ >= 2 && slots_[head_].seq != 0 ? 1 : 0;
}

void OfflineQueue::dropForRoom() {
    if (count_ > 0) {
        dropAt(firstDroppable());
    }
}

void OfflineQueue::dropOldestWithEvents() {
    size_t k = firstDroppable();
    while (k < count_ && slots_[(head_ + k) % kMaxMessages].eventCount == 0) {
        k++;  // end messages hold no events and stay: the server still learns that the session ended
    }
    if (k < count_) {
        dropAt(k);
    }
}

uint32_t OfflineQueue::steadyMs(uint32_t nowMs) {
    // a note's own time can be a little behind the tick that pushed before it (it arrived first and was read
    // after). A time up to a minute behind the latest one is taken as the latest: a time that went back would
    // wrap the age check to 49 days and drop what is queued
    if (timeSeen_ && nowMs != latestMs_ && (uint32_t)(latestMs_ - nowMs) <= kBackStepMs) {
        return latestMs_;
    }
    timeSeen_ = true;
    latestMs_ = nowMs;
    return nowMs;
}

bool OfflineQueue::tooOld(const Slot &slot, uint32_t nowMs) const {
    // spanS is at most 65 535 s, so the sum stays far inside 32 bits
    return (uint32_t)(nowMs - slot.queuedMs) > kMaxAgeMs + (uint32_t)slot.spanS * 1000u;
}

void OfflineQueue::watch(const char *ref) {
    LockGuard g(*lock_);
    strncpy(watched_, ref, sizeof watched_ - 1);
    watched_[sizeof watched_ - 1] = '\0';
    watchedLost_ = false;
    inFlightWatched_ = false;  // a drop still waiting on a PUBACK belonged to what was watched before
}

bool OfflineQueue::frontForSend(uint32_t id, QueueEntry &out, StoredEvent *events, size_t cap) {
    LockGuard g(*lock_);
    if (count_ == 0 || slots_[head_].id != id) {
        return false;
    }
    out = view(slots_[head_]);
    for (size_t i = 0; i < out.eventCount && i < cap; i++) {
        events[i] = ring_[(out.eventStart + i) % kMaxEvents];
    }
    inFlight_ = id;
    inFlightDropped_ = false;
    inFlightWatched_ = false;
    inFlightEvents_ = 0;
    return true;
}

void OfflineQueue::settleInFlight(bool delivered) {
    LockGuard g(*lock_);
    if (inFlightDropped_ && !delivered) {
        droppedMessages_++;
        droppedEvents_ += inFlightEvents_;
        if (inFlightWatched_) {
            watchedLost_ = true;
        }
    }
    inFlight_ = 0;
    inFlightDropped_ = false;
    inFlightWatched_ = false;
    inFlightEvents_ = 0;
}

OfflineQueue::Fate OfflineQueue::watchedFate(const char *ref) const {
    LockGuard g(*lock_);
    if (watched_[0] == '\0' || strncmp(watched_, ref, sizeof watched_) != 0 || watchedLost_) {
        return Fate::Lost;
    }
    // a message dropped while in flight is gone from the queue but not yet known to be lost or delivered
    if (hasSessionLocked(ref) || (inFlightDropped_ && inFlightWatched_)) {
        return Fate::Waiting;
    }
    return Fate::Delivered;
}

bool OfflineQueue::popFrontIf(uint32_t id) {
    LockGuard g(*lock_);
    if (count_ == 0 || slots_[head_].id != id) {
        return false;
    }
    popFrontLocked();
    return true;
}

void OfflineQueue::popFront() {
    LockGuard g(*lock_);
    popFrontLocked();
}

void OfflineQueue::popFrontLocked() {
    if (count_ == 0) {
        return;
    }
    const Slot &slot = slots_[head_];
    size_t n = slot.eventCount;
    ringHead_ = (ringHead_ + n) % kMaxEvents;
    used_ -= n;
    sessions_[slot.session].users--;
    head_ = (head_ + 1) % kMaxMessages;
    count_--;
}

void OfflineQueue::putEvents(const StoredEvent *events, size_t count) {
    size_t at = (ringHead_ + used_) % kMaxEvents;
    for (size_t i = 0; i < count; i++) {
        ring_[(at + i) % kMaxEvents] = events[i];
    }
    used_ += count;
}

bool OfflineQueue::push(const QueueEntry &entry, const StoredEvent *events, size_t count, uint32_t nowMs) {
    if (count > kBatchMax || (count > 0 && events == nullptr)) {
        return false;
    }
    LockGuard g(*lock_);
    nowMs = steadyMs(nowMs);
    while (count_ > 0 && tooOld(slots_[head_], nowMs)) {
        dropOldest();
    }
    while (used_ + count > kMaxEvents) {
        dropOldestWithEvents();
    }
    // a batch that follows an unsent batch of the same session fills that message up to 32 events and only the
    // rest starts a new one. Never the oldest message (count_ of 2 or more): the network task may have copied it to
    // send and events added now would leave the queue with its acknowledgement
    if (entry.kind == Kind::Notes && count > 0 && count_ >= 2) {
        Slot &tail = slots_[(head_ + count_ - 1) % kMaxMessages];
        if (tail.kind == Kind::Notes && tail.seq == 0 && entry.seq == 0 && tail.boot == entry.boot &&
            tail.startWall == entry.startWall && tail.eventCount < kBatchMax && sameSession(sessions_[tail.session], entry)) {
            size_t take = kBatchMax - tail.eventCount;
            take = take < count ? take : count;
            putEvents(events, take);  // the tail's events end where the ring's free space begins, so they stay in one run
            tail.eventCount = (uint16_t)(tail.eventCount + take);
            // the age limit counts from this batch now: rounded up, so it never comes early for these events
            uint32_t sinceMs = nowMs - tail.queuedMs;
            uint32_t span = sinceMs / 1000u + (sinceMs % 1000u != 0 ? 1u : 0u);
            span = span > 0xFFFFu ? 0xFFFFu : span;
            if (span > tail.spanS) {
                tail.spanS = (uint16_t)span;
            }
            events += take;
            count -= take;
            if (count == 0) {
                return true;
            }
        }
    }
    while (count_ == kMaxMessages) {
        dropForRoom();
    }
    int session = findSession(entry);
    if (session < 0) {
        session = freeSession();
        while (session < 0 && count_ > 0) {
            dropForRoom();  // every session slot is taken by older messages: the oldest go until one is free
            session = freeSession();
        }
        SessionInfo &s = sessions_[session];
        memset(&s, 0, sizeof s);
        strncpy(s.ref, entry.ref, sizeof s.ref - 1);
        strncpy(s.profile, entry.profile, sizeof s.profile - 1);
        strncpy(s.mode, entry.mode, sizeof s.mode - 1);
        s.startMono = entry.startMono;
    }
    sessions_[session].users++;
    Slot &slot = slots_[(head_ + count_) % kMaxMessages];
    slot.id = nextId_++;
    slot.kind = entry.kind;
    slot.boot = entry.boot;
    slot.seq = entry.seq;
    slot.queuedMs = nowMs;
    slot.startWall = entry.startWall;
    slot.session = (uint8_t)session;
    slot.eventStart = (uint16_t)((ringHead_ + used_) % kMaxEvents);
    slot.eventCount = (uint16_t)count;
    slot.spanS = 0;
    putEvents(events, count);
    count_++;
    return true;
}

void OfflineQueue::expire(uint32_t nowMs) {
    LockGuard g(*lock_);
    nowMs = steadyMs(nowMs);
    while (count_ > 0 && tooOld(slots_[head_], nowMs)) {
        dropOldest();
    }
}

bool OfflineQueue::front(QueueEntry &out) const {
    LockGuard g(*lock_);
    if (count_ == 0) {
        return false;
    }
    out = view(slots_[head_]);
    return true;
}

size_t OfflineQueue::size() const {
    LockGuard g(*lock_);
    return count_;
}

size_t OfflineQueue::events() const {
    LockGuard g(*lock_);
    return used_;
}

uint32_t OfflineQueue::droppedMessages() const {
    LockGuard g(*lock_);
    return droppedMessages_;
}

uint32_t OfflineQueue::droppedEvents() const {
    LockGuard g(*lock_);
    return droppedEvents_;
}

void OfflineQueue::addDroppedEvents(uint32_t n) {
    LockGuard g(*lock_);
    droppedEvents_ += n;
}

void OfflineQueue::stampFront(uint32_t boot, uint32_t seq) {
    LockGuard g(*lock_);
    if (count_ > 0 && slots_[head_].seq == 0) {
        slots_[head_].boot = boot;
        slots_[head_].seq = seq;
    }
}

bool OfflineQueue::stampFrontIf(uint32_t id, uint32_t boot, uint32_t seq) {
    LockGuard g(*lock_);
    if (count_ == 0 || slots_[head_].id != id) {
        return false;
    }
    if (slots_[head_].seq == 0) {
        slots_[head_].boot = boot;
        slots_[head_].seq = seq;
    }
    return true;
}

void OfflineQueue::redate(int64_t delta, uint32_t sinceMs) {
    LockGuard g(*lock_);
    for (size_t i = 0; i < count_; i++) {
        Slot &e = slots_[(head_ + i) % kMaxMessages];
        if (e.startWall != 0 && e.seq == 0 && (int32_t)(e.queuedMs - sinceMs) >= 0) {
            e.startWall += delta;
        }
    }
}

void SessionPublisher::redate(int64_t delta, uint32_t sinceMs) {
    if (active_ && startWall_ != 0 && (int32_t)(startMono_ - sinceMs) >= 0) {
        startWall_ += delta;
    }
}

void OfflineQueue::resolveTimes(int64_t wallNow, uint32_t monoNow) {
    if (wallNow == 0) {
        return;
    }
    LockGuard g(*lock_);
    for (size_t i = 0; i < count_; i++) {
        Slot &e = slots_[(head_ + i) % kMaxMessages];
        if (e.startWall == 0) {
            e.startWall = wallNow - (int64_t)((uint32_t)(monoNow - sessions_[e.session].startMono) / 1000u);
        }
    }
}

bool OfflineQueue::frontWithEvents(QueueEntry &out, StoredEvent *events, size_t cap) const {
    LockGuard g(*lock_);
    if (count_ == 0) {
        return false;
    }
    out = view(slots_[head_]);
    for (size_t i = 0; i < out.eventCount && i < cap; i++) {
        events[i] = ring_[(out.eventStart + i) % kMaxEvents];
    }
    return true;
}

size_t OfflineQueue::copyEvents(const QueueEntry &entry, StoredEvent *out, size_t cap) const {
    LockGuard g(*lock_);
    size_t n = 0;
    for (size_t i = 0; i < entry.eventCount && n < cap; i++) {
        out[n++] = ring_[(entry.eventStart + i) % kMaxEvents];
    }
    return n;
}

bool OfflineQueue::hasSession(const char *ref) const {
    LockGuard g(*lock_);
    return hasSessionLocked(ref);
}

bool OfflineQueue::hasSessionLocked(const char *ref) const {
    for (size_t i = 0; i < kMaxSessions; i++) {
        if (sessions_[i].users > 0 && strncmp(sessions_[i].ref, ref, sizeof sessions_[i].ref) == 0) {
            return true;
        }
    }
    return false;
}

size_t OfflineQueue::collectSession(const char *ref, StoredEvent *out, size_t cap, size_t *total) const {
    LockGuard g(*lock_);
    size_t all = 0;
    for (size_t i = 0; i < count_; i++) {
        const Slot &e = slots_[(head_ + i) % kMaxMessages];
        if (strncmp(sessions_[e.session].ref, ref, sizeof sessions_[e.session].ref) == 0) {
            all += e.eventCount;
        }
    }
    if (total != nullptr) {
        *total = all;
    }
    size_t skip = all > cap ? all - cap : 0;  // the oldest go: the newest are the ones a learner just played
    size_t n = 0;
    for (size_t i = 0; i < count_; i++) {
        const Slot &e = slots_[(head_ + i) % kMaxMessages];
        if (strncmp(sessions_[e.session].ref, ref, sizeof sessions_[e.session].ref) != 0) {
            continue;
        }
        for (size_t k = 0; k < e.eventCount; k++) {
            if (skip > 0) {
                skip--;
                continue;
            }
            out[n++] = ring_[(e.eventStart + k) % kMaxEvents];
        }
    }
    return n;
}

// ---------- encoding ----------

namespace {

// batches small writes so the radio sees a few hundred bytes at a time
class Chunked {
   public:
    explicit Chunked(ChunkSink &sink) : sink_(sink) {}
    void raw(const char *s) {
        size_t n = strlen(s);
        while (n > 0 && ok_) {
            size_t room = sizeof buf_ - used_;
            size_t take = n < room ? n : room;
            memcpy(buf_ + used_, s, take);
            used_ += take;
            s += take;
            n -= take;
            if (used_ == sizeof buf_) {
                flush();
            }
        }
    }
    void str(const char *s) {
        raw("\"");
        for (; *s; s++) {
            char c[7];
            unsigned char u = (unsigned char)*s;
            if (u == '"' || u == '\\') {
                snprintf(c, sizeof c, "\\%c", u);
            } else if (u < 0x20) {
                snprintf(c, sizeof c, "\\u%04x", u);
            } else {
                c[0] = (char)u;
                c[1] = 0;
            }
            raw(c);
        }
        raw("\"");
    }
    void num(long long v) {
        char t[24];
        snprintf(t, sizeof t, "%lld", v);
        raw(t);
    }
    bool finish() {
        flush();
        return ok_;
    }

   private:
    void flush() {
        if (used_ && ok_) {
            ok_ = sink_.write(buf_, used_);
        }
        used_ = 0;
    }
    ChunkSink &sink_;
    char buf_[96];
    size_t used_ = 0;
    bool ok_ = true;
};

const char *sourceName(uint8_t s) {
    switch ((NoteSource)s) {
        case NoteSource::UsbMidi:
            return "usb_midi";
        case NoteSource::BleMidi:
            return "ble_midi";
        case NoteSource::MidiJack:
            return "midi_jack";
        case NoteSource::Audio:
            return "audio";
        default:
            return "network";
    }
}

void stamp(Chunked &j, uint32_t boot, uint32_t seq) {
    j.raw("{\"boot\":");
    j.num(boot);
    j.raw(",\"seq\":");
    j.num(seq);
}

}  // namespace

bool encodeEntry(const OfflineQueue &queue, const QueueEntry &e, int64_t wallNow, uint32_t monoNow, ChunkSink &sink) {
    StoredEvent events[kBatchMax];
    queue.copyEvents(e, events, kBatchMax);
    return encodeEntry(e, events, wallNow, monoNow, sink);
}

bool encodeEntry(const QueueEntry &e, const StoredEvent *events, int64_t wallNow, uint32_t monoNow, ChunkSink &sink) {
    (void)wallNow;
    (void)monoNow;
    int64_t start = e.startWall;
    if (start == 0 || e.seq == 0) {
        return false;  // not dated or not stamped yet: a message is never built from a guess
    }
    char iso[21];
    if (!formatIso8601(start, iso)) {
        return false;
    }
    Chunked j(sink);
    stamp(j, e.boot, e.seq);
    j.raw(",\"session_ref\":");
    j.str(e.ref);
    j.raw(",\"started_at\":");
    j.str(iso);
    j.raw(",\"profile_id\":");
    j.str(e.profile);
    if (e.kind == Kind::Session) {
        if (e.mode[0]) {
            j.raw(",\"mode\":");
            j.str(e.mode);
        }
        j.raw(",\"events\":[]}");
        return j.finish();
    }
    j.raw(",\"events\":[");
    for (size_t i = 0; i < e.eventCount; i++) {
        const StoredEvent &ev = events[i];
        if (i) {
            j.raw(",");
        }
        j.raw("{\"t_ms\":");
        uint32_t t = ev.timeMs - e.startMono;
        j.num(t > kMaxEventMs ? kMaxEventMs : t);
        j.raw(",\"note\":");
        j.num(ev.note);
        j.raw(",\"velocity\":");
        j.num(ev.velocity);
        j.raw(",\"channel\":");
        j.num(ev.channel);
        j.raw(",\"source\":");
        j.str(sourceName(ev.source));
        j.raw("}");
    }
    j.raw("]}");
    return j.finish();
}

bool encodeStatus(uint32_t boot, uint32_t seq, const StatusInfo &s, ChunkSink &sink) {
    Chunked j(sink);
    stamp(j, boot, seq);
    j.raw(",\"firmware\":");
    j.str(s.firmware);
    if (s.profileId[0]) {
        j.raw(",\"profile_id\":");
        j.str(s.profileId);
    }
    j.raw(",\"inputs\":[");
    bool first = true;
    auto add = [&](bool on, const char *name) {
        if (on) {
            if (!first) {
                j.raw(",");
            }
            j.str(name);
            first = false;
        }
    };
    add(s.usbMidi, "usb_midi");
    add(s.bleMidi, "ble_midi");
    add(s.midiJack, "midi_jack");
    add(s.audio, "audio");
    j.raw("],\"dropped_events\":");
    j.num(s.droppedEvents);
    j.raw("}");
    return j.finish();
}

// ---------- session publisher ----------

void SessionPublisher::setProfile(const char *id) {
    if (id && strlen(id) <= 32 && id[0]) {
        strcpy(profile_, id);
    }
}

void SessionPublisher::setMode(const char *mode) {
    if (mode && (!strcmp(mode, "melody") || !strcmp(mode, "rhythm") || !strcmp(mode, "listen") || !strcmp(mode, "free"))) {
        strcpy(mode_, mode);
    }
}

QueueEntry SessionPublisher::makeEntry(Kind kind, uint32_t nowMs) {
    QueueEntry e{};
    e.kind = kind;
    e.boot = 0;  // boot and seq are fixed when the message is first sent
    e.seq = 0;
    strcpy(e.ref, ref_);
    strcpy(e.profile, profile_);
    strcpy(e.mode, mode_);
    e.startMono = startMono_;
    e.startWall = startWall_;
    e.queuedMs = nowMs;
    return e;
}

void SessionPublisher::flush(uint32_t nowMs) {
    if (pendingCount_ == 0) {
        return;
    }
    queue_.push(makeEntry(Kind::Notes, nowMs), pending_, pendingCount_, nowMs);
    sent_ += (uint32_t)pendingCount_;
    pendingCount_ = 0;
    lastFlushMs_ = nowMs;
}

void SessionPublisher::finish(uint32_t nowMs) {
    flush(nowMs);
    QueueEntry session = makeEntry(Kind::Session, nowMs);
    queue_.push(session, nullptr, 0, nowMs);
    active_ = false;
    if (endListener_) {
        // what is still unsent now would be lost to a power cut: the listener may keep it
        // on the heap for the length of the call: 8 kB is too much to hold as static data on the classic ESP32
        StoredEvent *unsent = new (std::nothrow) StoredEvent[1000];
        if (unsent != nullptr) {
            size_t total = 0;
            size_t n = queue_.collectSession(ref_, unsent, 1000, &total);
            session.startWall = startWall_;
            endListener_->sessionEnded(session, unsent, n, total - n);
            delete[] unsent;
        }
    }
}

void SessionPublisher::restore(const char *ref, const char *profile, const char *mode, int64_t startWall,
                               const StoredEvent *events, size_t count, uint32_t nowMs, size_t lost) {
    if (lost > 0) {
        queue_.addDroppedEvents(lost > 0xFFFFFFFFu ? 0xFFFFFFFFu : (uint32_t)lost);  // gone with the power cut: reported as dropped
    }
    QueueEntry e{};
    e.kind = Kind::Notes;
    strncpy(e.ref, ref, kRefMax);
    strncpy(e.profile, profile, 32);
    strncpy(e.mode, mode, 7);
    e.startWall = startWall;
    e.startMono = 0;  // the saved events carry their offset from the session start, not a time on this boot's clock
    for (size_t at = 0; at < count; at += kBatchMax) {
        queue_.push(e, events + at, count - at < kBatchMax ? count - at : kBatchMax, nowMs);
    }
    e.kind = Kind::Session;
    queue_.push(e, nullptr, 0, nowMs);
}

void SessionPublisher::onNote(const NoteEvent &event) {
    if (active_ && (uint32_t)(event.timeMs - startMono_) >= kMaxEventMs - 1000) {
        finish(event.timeMs);
    }
    if (active_ && sent_ + pendingCount_ >= kMaxSessionEvents) {
        finish(event.timeMs);
    }
    if (!active_) {
        if (event.velocity == 0) {
            return;  // a release with no session open is a leftover from the last one
        }
        // the server takes at most 120 new sessions an hour from a hub: the 121st is not started
        size_t recent = 0;
        for (size_t i = 0; i < startCount_; i++) {
            recent += (uint32_t)(event.timeMs - starts_[i]) < 3600000u;
        }
        if (recent >= kMaxSessionsPerHour) {
            refusedSessions_++;
            return;
        }
        if (startCount_ == kMaxSessionsPerHour) {
            memmove(starts_, starts_ + 1, sizeof(uint32_t) * (kMaxSessionsPerHour - 1));
            startCount_--;
        }
        starts_[startCount_++] = event.timeMs;
        active_ = true;
        sessionCount_++;
        if (runId_ == 0) {
            snprintf(ref_, sizeof ref_, "b%lu-s%lu", (unsigned long)boot_, (unsigned long)sessionCount_);
        } else {
            // a wide scratch buffer, then a bounded copy: the reference is cut to its capacity exactly as before
            char tmp[48];
            snprintf(tmp, sizeof tmp, "b%lu-%08lx-s%lu", (unsigned long)boot_, (unsigned long)runId_, (unsigned long)sessionCount_);
            memcpy(ref_, tmp, sizeof ref_ - 1);
            ref_[sizeof ref_ - 1] = '\0';
        }
        startMono_ = event.timeMs;
        startWall_ = wall_.datingSeconds();
        sent_ = 0;
        pendingCount_ = 0;
        lastFlushMs_ = event.timeMs;
    }
    lastNoteMs_ = event.timeMs;
    if (pendingCount_ == kBatchMax) {
        flush(event.timeMs);
    }
    pending_[pendingCount_++] = StoredEvent{event.timeMs, event.note, event.velocity, event.channel, (uint8_t)event.source};
}

void SessionPublisher::tick(uint32_t nowMs) {
    // the clock may have been set since: date every session that has no date yet
    queue_.resolveTimes(wall_.datingSeconds(), nowMs);
    if (startWall_ == 0 && active_) {
        int64_t w = wall_.datingSeconds();
        if (w != 0) {
            startWall_ = w - (int64_t)((uint32_t)(nowMs - startMono_) / 1000u);
        }
    }
    if (!active_) {
        return;
    }
    if (pendingCount_ > 0 && (uint32_t)(nowMs - lastFlushMs_) >= kBatchEveryMs) {
        flush(nowMs);
    }
    if ((uint32_t)(nowMs - lastNoteMs_) > kIdleGapMs) {
        finish(nowMs);
    }
}

}  // namespace melophos
