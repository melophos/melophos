#include <stdio.h>
#include <string.h>
#include <unity.h>

#include <algorithm>
#include <deque>
#include <map>
#include <random>
#include <set>
#include <string>
#include <vector>

#include "../support/fakes.h"
#include "publish.h"
#include "recordpair.h"

using namespace melophos;

void setUp() {}
void tearDown() {}

static NoteEvent note(uint32_t t, uint8_t n, uint8_t v = 80, NoteSource s = NoteSource::UsbMidi) {
    return NoteEvent{t, n, v, 0, s};
}

static std::string golden(const char *name) {
    FILE *f = fopen("test/data/mqtt_golden.txt", "rb");
    TEST_ASSERT_NOT_NULL_MESSAGE(f, "test/data/mqtt_golden.txt");
    char line[4096];
    std::string want = std::string(name) + "\t";
    while (fgets(line, sizeof line, f)) {
        std::string l = line;
        while (!l.empty() && (l.back() == '\n' || l.back() == '\r')) {
            l.pop_back();
        }
        if (l.compare(0, want.size(), want) == 0) {
            fclose(f);
            return l.substr(want.size());
        }
    }
    fclose(f);
    TEST_FAIL_MESSAGE("golden line missing");
    return "";
}

void test_topics_follow_the_protocol() {
    char t[96];
    TEST_ASSERT_EQUAL(31, (int)topicFor(t, sizeof t, "hub-a1b2c3d4e5f6", Kind::Notes));
    TEST_ASSERT_EQUAL_STRING("melophos/hub-a1b2c3d4e5f6/notes", t);
    topicFor(t, sizeof t, "hub-1", Kind::Session);
    TEST_ASSERT_EQUAL_STRING("melophos/hub-1/session", t);
    topicFor(t, sizeof t, "hub-1", Kind::Status);
    TEST_ASSERT_EQUAL_STRING("melophos/hub-1/status", t);
}

void test_device_ids_that_the_server_would_refuse_are_never_published_to() {
    const char *bad[] = {"", "ab", "a+b", "hub/x", "hub#", "Hub-1", "-hub", "hub 1", "hub\n1", "héllo-1", "+", "#"};
    char t[96];
    for (const char *id : bad) {
        TEST_ASSERT_FALSE_MESSAGE(validDeviceId(id), id);
        TEST_ASSERT_EQUAL(0, (int)topicFor(t, sizeof t, id, Kind::Notes));
    }
    TEST_ASSERT_FALSE(validDeviceId(std::string(65, 'a').c_str()));
    TEST_ASSERT_TRUE(validDeviceId(std::string(64, 'a').c_str()));
    TEST_ASSERT_FALSE(validDeviceId(nullptr));
    char tiny[10];
    TEST_ASSERT_EQUAL(0, (int)topicFor(tiny, sizeof tiny, "hub-1", Kind::Notes));
}

void test_iso_time_including_a_leap_day_and_the_bounds() {
    char s[21];
    TEST_ASSERT_TRUE(formatIso8601(1767225600, s));
    TEST_ASSERT_EQUAL_STRING("2026-01-01T00:00:00Z", s);
    TEST_ASSERT_TRUE(formatIso8601(1835481599, s));
    TEST_ASSERT_EQUAL_STRING("2028-02-29T23:59:59Z", s);
    TEST_ASSERT_TRUE(formatIso8601(1898000000, s));
    TEST_ASSERT_EQUAL_STRING("2030-02-22T14:13:20Z", s);
    TEST_ASSERT_TRUE(formatIso8601(4102444799LL, s));
    TEST_ASSERT_EQUAL_STRING("2099-12-31T23:59:59Z", s);
    TEST_ASSERT_FALSE(formatIso8601(0, s));
    TEST_ASSERT_FALSE(formatIso8601(1000, s));  // a clock that has not been set
    TEST_ASSERT_FALSE(formatIso8601(4102444800LL, s));
    TEST_ASSERT_FALSE(formatIso8601(-5, s));
}

// the same strings are checked against the server's models by test/contract_check.py
void test_payloads_match_the_golden_files() {
    OfflineQueue q;
    FakeWall wall;
    wall.epoch = 1767225600;
    SessionPublisher pub(q, wall, 7);
    pub.setProfile("piano-88");
    pub.setMode("melody");
    pub.onNote(note(1000, 60, 90));
    pub.onNote(note(1200, 60, 0));
    pub.onNote(NoteEvent{1500, 64, 70, 3, NoteSource::BleMidi});
    pub.tick(1250);  // the first batch leaves at 250 ms
    pub.tick(2000);
    pub.tick(1000 + SessionPublisher::kIdleGapMs + 600);
    TEST_ASSERT_EQUAL(2, (int)q.size());
    QueueEntry e;
    StringSink notes, session, status;
    TEST_ASSERT_TRUE(q.front(e));
    TEST_ASSERT_FALSE(encodeEntry(q, e, wall.epoch, 5000, notes));  // not stamped yet: never built
    q.stampFront(7, 1);
    q.front(e);
    TEST_ASSERT_TRUE(encodeEntry(q, e, wall.epoch, 5000, notes));
    q.popFront();
    q.stampFront(7, 1);
    TEST_ASSERT_TRUE(q.front(e));
    TEST_ASSERT_TRUE(encodeEntry(q, e, wall.epoch, 5000, session));
    StatusInfo info{"0.1.0", "piano-88", true, true, true, false, 12};
    TEST_ASSERT_TRUE(encodeStatus(7, 3, info, status));
    TEST_ASSERT_EQUAL_STRING(golden("notes").c_str(), notes.text.c_str());
    TEST_ASSERT_EQUAL_STRING(golden("session").c_str(), session.text.c_str());
    TEST_ASSERT_EQUAL_STRING(golden("status").c_str(), status.text.c_str());
}

void test_a_session_that_began_before_the_clock_was_set_is_dated_once_it_is() {
    OfflineQueue q;
    FakeWall wall;  // unset
    SessionPublisher pub(q, wall, 1);
    pub.onNote(note(10000, 60));
    pub.tick(10300);
    pub.onNote(note(12000, 62));
    QueueEntry e;
    TEST_ASSERT_TRUE(q.front(e));
    TEST_ASSERT_EQUAL(0, (int)e.startWall);  // nothing to date it with
    q.stampFront(1, 1);
    q.front(e);
    StringSink s;
    TEST_ASSERT_FALSE(encodeEntry(q, e, 0, 20000, s));  // a message with no date is never built
    wall.epoch = 1767225600 + 100;
    pub.tick(20000);  // the clock is set: 10 s since the first note, so it began at epoch + 90
    pub.tick(20300);
    q.front(e);
    TEST_ASSERT_TRUE(encodeEntry(q, e, wall.epoch, 20300, s));
    TEST_ASSERT_NOT_NULL(strstr(s.text.c_str(), "2026-01-01T00:01:30Z"));
    // every message of the session carries the same started_at, as the protocol requires
    pub.tick(10000 + SessionPublisher::kIdleGapMs + 20000);
    std::string first;
    int seen = 0;
    while (q.front(e)) {
        q.stampFront(1, (uint32_t)(seen + 1));
        q.front(e);
        StringSink one;
        TEST_ASSERT_TRUE(encodeEntry(q, e, wall.epoch, 0, one));
        const char *at = strstr(one.text.c_str(), "\"started_at\":\"");
        std::string stamp = std::string(at + 14, 20);
        if (first.empty()) {
            first = stamp;
        }
        TEST_ASSERT_EQUAL_STRING(first.c_str(), stamp.c_str());
        q.popFront();
        seen++;
    }
    TEST_ASSERT_TRUE(seen >= 2);
}

void test_batches_are_every_250_ms_and_capped_at_32_events() {
    OfflineQueue q;
    FakeWall wall;
    wall.epoch = 1767225600;
    SessionPublisher pub(q, wall, 1);
    pub.onNote(note(0, 60));
    pub.tick(249);
    TEST_ASSERT_EQUAL(0, (int)q.size());
    pub.tick(250);
    TEST_ASSERT_EQUAL(1, (int)q.size());
    for (int i = 0; i < 100; i++) {
        pub.onNote(note(300 + (uint32_t)i, (uint8_t)(30 + i % 60)));  // 100 notes inside one millisecond-ish burst
    }
    pub.tick(700);
    size_t events = 0;
    QueueEntry e;
    while (q.front(e)) {
        TEST_ASSERT_TRUE(e.eventCount <= 32);
        events += e.eventCount;
        q.popFront();
    }
    TEST_ASSERT_EQUAL(101, (int)events);
}

void test_a_session_ends_after_a_quiet_gap_and_a_new_one_gets_a_new_ref() {
    OfflineQueue q;
    FakeWall wall;
    wall.epoch = 1767225600;
    SessionPublisher pub(q, wall, 4);
    pub.onNote(note(0, 60));
    pub.tick(SessionPublisher::kIdleGapMs);
    TEST_ASSERT_TRUE(pub.active());
    pub.tick(SessionPublisher::kIdleGapMs + 1);
    TEST_ASSERT_FALSE(pub.active());
    pub.onNote(note(200000, 62, 0));  // a stray release does not open a session
    TEST_ASSERT_FALSE(pub.active());
    pub.onNote(note(300000, 62));
    TEST_ASSERT_TRUE(pub.active());
    QueueEntry a, b;
    q.front(a);
    q.popFront();
    q.popFront();
    TEST_ASSERT_TRUE(q.size() == 0);
    pub.tick(300000 + SessionPublisher::kIdleGapMs + 1);
    q.front(b);
    TEST_ASSERT_EQUAL_STRING("b4-s1", a.ref);
    TEST_ASSERT_TRUE(b.kind == Kind::Notes);
    TEST_ASSERT_EQUAL_STRING("b4-s2", b.ref);
    TEST_ASSERT_EQUAL(0, (int)a.seq);  // stamped when first sent, not before
}

// ----- the offline queue -----

static QueueEntry entryFor(Kind k, uint32_t seq) {
    QueueEntry e{};
    e.kind = k;
    e.seq = seq;
    strcpy(e.ref, "b1-s1");
    strcpy(e.profile, "piano-88");
    return e;
}

void test_queue_drops_oldest_first_and_counts() {
    OfflineQueue q;
    StoredEvent ev[3] = {{1, 60, 80, 0, 0}, {2, 61, 80, 0, 0}, {3, 62, 80, 0, 0}};
    const uint32_t max = (uint32_t)OfflineQueue::kMaxMessages;
    for (uint32_t i = 1; i <= max + 4; i++) {
        QueueEntry e = entryFor(Kind::Notes, 0);
        e.startWall = 1767225600 + i;  // a start of its own, so never merged: one message each
        q.push(e, ev, 3, i);
    }
    TEST_ASSERT_EQUAL((int)max, (int)q.size());
    TEST_ASSERT_EQUAL(4, (int)q.droppedMessages());
    TEST_ASSERT_EQUAL(12, (int)q.droppedEvents());
    QueueEntry e;
    q.front(e);
    TEST_ASSERT_EQUAL(1767225600 + 5, (int)e.startWall);  // 1 to 4 went
    TEST_ASSERT_EQUAL((int)max * 3, (int)q.events());
}

// the front handed to the broker (stamped) may already be stored by the server: a drop for room takes the next one,
// whose events move nothing else. The front's events stay whole and in place
void test_a_message_the_broker_may_have_is_never_dropped_for_room() {
    OfflineQueue q;
    StoredEvent ev[kBatchMax];
    for (size_t i = 0; i < kBatchMax; i++) {
        ev[i] = StoredEvent{(uint32_t)i, (uint8_t)(40 + i), 80, 0, 0};
    }
    QueueEntry first = entryFor(Kind::Notes, 0);
    first.startWall = 1767225600;
    q.push(first, ev, 5, 0);
    QueueEntry e;
    TEST_ASSERT_TRUE(q.front(e));
    TEST_ASSERT_TRUE(q.stampFrontIf(e.id, 7, 1));  // sent once, no PUBACK yet
    QueueEntry end = entryFor(Kind::Session, 0);
    end.startWall = 1767225600;
    q.push(end, nullptr, 0, 0);  // an end message right behind it, holding no events
    for (uint32_t i = 0; i < 200; i++) {
        QueueEntry more = entryFor(Kind::Notes, 0);
        more.startWall = 1767225601 + i;
        for (size_t j = 0; j < kBatchMax; j++) {
            ev[j].timeMs = 1000 + i;
        }
        q.push(more, ev, kBatchMax, 1 + i);  // past the event pool and the message table
    }
    TEST_ASSERT_TRUE(q.droppedMessages() > 0);
    TEST_ASSERT_TRUE(q.events() <= OfflineQueue::kMaxEvents);
    QueueEntry front;
    StoredEvent got[kBatchMax];
    TEST_ASSERT_TRUE(q.frontWithEvents(front, got, kBatchMax));
    TEST_ASSERT_EQUAL(e.id, front.id);
    TEST_ASSERT_EQUAL(1, (int)front.seq);
    TEST_ASSERT_EQUAL(5, (int)front.eventCount);
    for (size_t i = 0; i < 5; i++) {
        TEST_ASSERT_EQUAL((int)i, (int)got[i].timeMs);
        TEST_ASSERT_EQUAL((int)(40 + i), (int)got[i].note);
    }
    TEST_ASSERT_TRUE(q.popFrontIf(e.id));  // its PUBACK
    TEST_ASSERT_TRUE(q.front(front));
    TEST_ASSERT_TRUE(front.kind == Kind::Session);  // the end message held no events and stayed too
    q.popFront();
    // what is left is whole: every message's events are its own and the newest batches are all there
    uint32_t prev = 0, total = 0;
    while (q.frontWithEvents(front, got, kBatchMax)) {
        TEST_ASSERT_EQUAL((int)kBatchMax, (int)front.eventCount);
        TEST_ASSERT_TRUE(got[0].timeMs > prev);
        for (size_t i = 0; i < kBatchMax; i++) {
            TEST_ASSERT_EQUAL((int)got[0].timeMs, (int)got[i].timeMs);
        }
        prev = got[0].timeMs;
        total += front.eventCount;
        q.popFront();
    }
    TEST_ASSERT_EQUAL(1000 + 199, (int)prev);
    TEST_ASSERT_EQUAL(0, (int)q.events());
    TEST_ASSERT_TRUE(total + q.droppedEvents() == 200 * kBatchMax);
}

void test_queue_event_pool_limit_holds() {
    OfflineQueue q;
    StoredEvent ev[kBatchMax];
    memset(ev, 0, sizeof ev);
    for (uint32_t i = 1; i <= 300; i++) {
        q.push(entryFor(Kind::Notes, i), ev, kBatchMax, i);
        TEST_ASSERT_TRUE(q.events() <= OfflineQueue::kMaxEvents);
        TEST_ASSERT_TRUE(q.size() <= OfflineQueue::kMaxMessages);
    }
    TEST_ASSERT_TRUE(q.droppedMessages() > 0);
    // what is left is the newest, in order
    QueueEntry e;
    uint32_t prev = 0;
    while (q.front(e)) {
        TEST_ASSERT_TRUE(e.seq > prev);
        prev = e.seq;
        q.popFront();
    }
    TEST_ASSERT_EQUAL(300, (int)prev);
    TEST_ASSERT_EQUAL(0, (int)q.events());
}

void test_queue_age_limit_including_the_counter_wrapping() {
    OfflineQueue q;
    uint32_t t0 = 0xFFFFFFFFu - 1000;
    q.push(entryFor(Kind::Session, 1), nullptr, 0, t0);
    q.expire(t0 + OfflineQueue::kMaxAgeMs);
    TEST_ASSERT_EQUAL(1, (int)q.size());
    q.expire(t0 + OfflineQueue::kMaxAgeMs + 1);
    TEST_ASSERT_EQUAL(0, (int)q.size());
    TEST_ASSERT_EQUAL(1, (int)q.droppedMessages());
}

void test_queue_refuses_bad_pushes() {
    OfflineQueue q;
    StoredEvent ev[kBatchMax + 1];
    memset(ev, 0, sizeof ev);
    TEST_ASSERT_FALSE(q.push(entryFor(Kind::Notes, 1), ev, kBatchMax + 1, 0));
    TEST_ASSERT_FALSE(q.push(entryFor(Kind::Notes, 1), nullptr, 3, 0));
    TEST_ASSERT_EQUAL(0, (int)q.size());
}

void test_worst_case_message_fits_the_payload_limit() {
    OfflineQueue q;
    StoredEvent ev[kBatchMax];
    for (auto &e : ev) {
        e = StoredEvent{0xFFFFFFF0u, 127, 127, 15, (uint8_t)NoteSource::MidiJack};
    }
    QueueEntry e = entryFor(Kind::Notes, 4294967295u);
    e.boot = 4294967295u;
    memset(e.ref, 'x', kRefMax);
    e.ref[kRefMax] = 0;
    memset(e.profile, 'p', 32);
    e.profile[32] = 0;
    e.startWall = 1767225600;
    q.push(e, ev, kBatchMax, 0);
    q.front(e);
    StringSink s;
    TEST_ASSERT_TRUE(encodeEntry(q, e, 1767225600, 0, s));
    TEST_ASSERT_TRUE(s.text.size() < MqttLink::kMaxPayload);
    // the server refuses a notes body over 64 KiB (MAX_BYTES in server/app/mqtt.py) and the broker any packet over
    // 132 KiB (max_packet_size): the largest message the hub builds is far below both
    TEST_ASSERT_TRUE(MqttLink::kMaxPayload < 64 * 1024);
}


// ----- a whole offline session -----

// one event as played and as the server reads it back: time from the session start, note and velocity
struct Played {
    uint32_t t;
    int note;
    int velocity;
    bool operator==(const Played &o) const { return t == o.t && note == o.note && velocity == o.velocity; }
};

// every event of a notes body, in order
static void eventsOf(const std::string &payload, std::vector<Played> &out) {
    for (size_t at = payload.find("\"t_ms\":"); at != std::string::npos; at = payload.find("\"t_ms\":", at + 1)) {
        size_t n = payload.find("\"note\":", at);
        size_t v = payload.find("\"velocity\":", at);
        out.push_back(Played{(uint32_t)strtoul(payload.c_str() + at + 7, nullptr, 10), atoi(payload.c_str() + n + 7),
                             atoi(payload.c_str() + v + 11)});
    }
}

static void assertSameEvents(const std::vector<Played> &want, const std::vector<Played> &got) {
    TEST_ASSERT_EQUAL((int)want.size(), (int)got.size());
    for (size_t i = 0; i < want.size(); i++) {
        char what[64];
        snprintf(what, sizeof what, "event %u differs", (unsigned)i);
        TEST_ASSERT_TRUE_MESSAGE(want[i] == got[i], what);
    }
}

// plays count events offline, one every gapMs, alternating press and release, with the publisher's 250 ms batching.
// played, when given, gets each event as the server should read it back
static uint32_t playOffline(SessionPublisher &pub, uint32_t start, size_t count, uint32_t gapMs, std::vector<Played> *played = nullptr) {
    uint32_t t = start;
    for (size_t i = 0; i < count; i++) {
        uint8_t n = (uint8_t)(40 + i % 40), v = (uint8_t)(i % 2 ? 0 : 80);
        pub.onNote(note(t, n, v));
        pub.tick(t);
        if (played != nullptr) {
            played->push_back(Played{t - start, n, v});
        }
        t += gapMs;
    }
    return t;
}

// the network task drains the queue (a pump every 10 ms) to a broker that acknowledges at once. Returns the events
// the broker took, in the order they went out
static std::vector<Played> deliverAll(OfflineQueue &q, FakeWall &wall, uint32_t boot, uint32_t nowMs, std::string *refs = nullptr) {
    FakeClock clock;
    clock.now = nowMs;  // the queue's age limit is measured on the same clock
    FakeMqtt mqtt;
    MqttLink link(clock, mqtt, q, wall, "hub-a1b2c3d4e5f6", boot);
    for (int i = 0; i < 100000 && q.size() > 0; i++) {
        link.pump();
        clock.advance(10);
    }
    std::vector<Played> got;
    for (auto &m : mqtt.sent) {
        if (refs != nullptr && m.topic.find("/session") != std::string::npos) {
            *refs += m.payload;
        }
        if (m.topic.find("/notes") != std::string::npos) {
            eventsOf(m.payload, got);
        }
    }
    return got;
}

void test_slow_playing_offline_keeps_a_whole_session_up_to_the_event_limit() {
    OfflineQueue q;
    FakeWall wall;
    wall.epoch = 1767225600;
    SessionPublisher pub(q, wall, 3);
    // a note every 60 ms: about 4 events in each 250 ms batch, which used to fill the 16 messages in 4 seconds
    std::vector<Played> played;
    uint32_t end = playOffline(pub, 1000, OfflineQueue::kMaxEvents, 60, &played);
    pub.tick(end + SessionPublisher::kIdleGapMs + 1);
    TEST_ASSERT_FALSE(pub.active());
    TEST_ASSERT_EQUAL((int)OfflineQueue::kMaxEvents, (int)q.events());
    TEST_ASSERT_EQUAL(0, (int)q.droppedEvents());
    TEST_ASSERT_EQUAL(0, (int)q.droppedMessages());
    TEST_ASSERT_TRUE(q.size() <= OfflineQueue::kMaxMessages);
    QueueEntry e;
    TEST_ASSERT_TRUE(q.front(e));
    TEST_ASSERT_EQUAL_STRING("b3-s1", e.ref);  // the first batch is still there
    assertSameEvents(played, deliverAll(q, wall, 3, end + SessionPublisher::kIdleGapMs + 2));
}

void test_fast_playing_offline_fills_the_event_pool_before_the_message_table() {
    OfflineQueue q;
    FakeWall wall;
    wall.epoch = 1767225600;
    SessionPublisher pub(q, wall, 3);
    // 32 events every 250 ms: every batch is full
    std::vector<Played> played;
    uint32_t end = playOffline(pub, 1000, OfflineQueue::kMaxEvents, 7, &played);
    pub.tick(end + SessionPublisher::kIdleGapMs + 1);
    TEST_ASSERT_EQUAL((int)OfflineQueue::kMaxEvents, (int)q.events());
    TEST_ASSERT_EQUAL(0, (int)q.droppedEvents());
    assertSameEvents(played, deliverAll(q, wall, 3, end + SessionPublisher::kIdleGapMs + 2));
}

void test_past_the_event_limit_the_oldest_events_go_and_are_counted() {
    OfflineQueue q;
    FakeWall wall;
    wall.epoch = 1767225600;
    SessionPublisher pub(q, wall, 3);
    std::vector<Played> played;
    uint32_t end = playOffline(pub, 1000, OfflineQueue::kMaxEvents + 500, 60, &played);
    pub.tick(end + SessionPublisher::kIdleGapMs + 1);
    TEST_ASSERT_TRUE(q.events() <= OfflineQueue::kMaxEvents);
    TEST_ASSERT_EQUAL((int)(OfflineQueue::kMaxEvents + 500), (int)(q.events() + q.droppedEvents()));
    size_t kept = q.events();
    std::string sessions;
    std::vector<Played> got = deliverAll(q, wall, 3, end + SessionPublisher::kIdleGapMs + 2, &sessions);
    TEST_ASSERT_NOT_NULL(strstr(sessions.c_str(), "b3-s1"));  // the session message itself is kept
    // what arrives is the newest events played, every one of them, in order
    assertSameEvents(std::vector<Played>(played.end() - (long)kept, played.end()), got);
}

void test_restoring_a_thousand_event_session_keeps_every_event() {
    OfflineQueue q;
    FakeWall wall;
    wall.epoch = 1767225600;
    SessionPublisher pub(q, wall, 9);
    static StoredEvent saved[1000];
    for (size_t i = 0; i < 1000; i++) {
        saved[i] = StoredEvent{(uint32_t)(i * 100), (uint8_t)(40 + i % 40), 80, 0, 0};
    }
    pub.restore("b8-s4", "piano-88", "free", 1767225000, saved, 1000, 0);
    TEST_ASSERT_EQUAL(1000, (int)q.events());
    TEST_ASSERT_EQUAL(0, (int)q.droppedEvents());
    TEST_ASSERT_EQUAL(0, (int)q.droppedMessages());
    TEST_ASSERT_TRUE(q.hasSession("b8-s4"));
    std::vector<Played> want;
    for (size_t i = 0; i < 1000; i++) {
        want.push_back(Played{(uint32_t)(i * 100), (int)(40 + i % 40), 80});  // each at its offset from the session start
    }
    assertSameEvents(want, deliverAll(q, wall, 9, 1));
}

void test_a_batch_never_joins_the_message_that_may_be_in_flight() {
    OfflineQueue q;
    QueueEntry e = entryFor(Kind::Notes, 0);
    StoredEvent ev[2] = {{1, 60, 80, 0, 0}, {2, 61, 80, 0, 0}};
    q.push(e, ev, 2, 0);
    q.push(e, ev, 2, 250);  // the first is the oldest: the network task may be sending it
    TEST_ASSERT_EQUAL(2, (int)q.size());
    q.push(e, ev, 2, 500);  // joins the second
    TEST_ASSERT_EQUAL(2, (int)q.size());
    TEST_ASSERT_EQUAL(6, (int)q.events());
    q.popFront();
    QueueEntry f;
    TEST_ASSERT_TRUE(q.front(f));
    TEST_ASSERT_EQUAL(4, (int)f.eventCount);
    // a batch of another session, a stamped one or one that would pass 32 events starts a new message
    QueueEntry other = e;
    strcpy(other.ref, "b1-s2");
    q.push(e, ev, 2, 600);
    q.push(other, ev, 2, 700);
    TEST_ASSERT_EQUAL(3, (int)q.size());
}

// events merged into a message hours after it was queued keep their own full day: the age limit counts from the
// newest batch merged in, not from the message's first one
void test_events_merged_into_a_message_keep_their_full_age_limit() {
    OfflineQueue q;
    QueueEntry e = entryFor(Kind::Notes, 0);
    StoredEvent ev[2] = {{1, 60, 80, 0, 0}, {2, 61, 80, 0, 0}};
    const uint32_t later = 10u * 3600u * 1000u;
    q.push(e, ev, 2, 0);
    q.push(e, ev, 2, 250);          // the message the next batch joins
    q.push(e, ev, 2, 250 + later);  // joins it ten hours on
    TEST_ASSERT_EQUAL(2, (int)q.size());
    q.popFront();
    q.expire(250 + OfflineQueue::kMaxAgeMs + 1000);
    TEST_ASSERT_EQUAL(1, (int)q.size());
    TEST_ASSERT_EQUAL(0, (int)q.droppedMessages());
    q.expire(250 + later + OfflineQueue::kMaxAgeMs + 1000);
    TEST_ASSERT_EQUAL(0, (int)q.size());
}

void test_session_slots_run_out_before_the_message_table_and_the_oldest_go() {
    OfflineQueue q;
    StoredEvent ev[1] = {{1, 60, 80, 0, 0}};
    for (size_t s = 0; s < OfflineQueue::kMaxSessions + 2; s++) {
        QueueEntry e = entryFor(Kind::Notes, 0);
        snprintf(e.ref, sizeof e.ref, "b1-s%u", (unsigned)(s + 1));
        q.push(e, ev, 1, (uint32_t)s);
        e.kind = Kind::Session;
        q.push(e, nullptr, 0, (uint32_t)s);
    }
    TEST_ASSERT_FALSE(q.hasSession("b1-s1"));
    TEST_ASSERT_FALSE(q.hasSession("b1-s2"));
    TEST_ASSERT_TRUE(q.hasSession("b1-s3"));
    TEST_ASSERT_TRUE(q.hasSession("b1-s18"));
    TEST_ASSERT_EQUAL(4, (int)q.droppedMessages());
    TEST_ASSERT_EQUAL(2, (int)q.droppedEvents());
    // what is left is s3 to s18, each a notes message then its session message, every one under its own ref
    QueueEntry e;
    for (unsigned s = 3; s <= OfflineQueue::kMaxSessions + 2; s++) {
        char want[16];
        snprintf(want, sizeof want, "b1-s%u", s);
        for (Kind k : {Kind::Notes, Kind::Session}) {
            TEST_ASSERT_TRUE(q.front(e));
            TEST_ASSERT_EQUAL_STRING(want, e.ref);
            TEST_ASSERT_TRUE(e.kind == k);
            TEST_ASSERT_EQUAL(k == Kind::Notes ? 1 : 0, (int)e.eventCount);
            q.popFront();
        }
    }
    TEST_ASSERT_FALSE(q.front(e));
}

struct CatchEnd : public SessionPublisher::EndListener {
    size_t count = 0, lost = 0;
    StoredEvent first{}, last{};
    void sessionEnded(const QueueEntry &, const StoredEvent *unsent, size_t n, size_t l) override {
        count = n;
        lost = l;
        if (n) {
            first = unsent[0];
            last = unsent[n - 1];
        }
    }
};

void test_the_end_listener_gets_the_newest_thousand_unsent_events_and_the_count_left_out() {
    OfflineQueue q;
    FakeWall wall;
    wall.epoch = 1767225600;
    SessionPublisher pub(q, wall, 3);
    CatchEnd end;
    pub.setEndListener(&end);
    uint32_t stop = playOffline(pub, 1000, 1500, 60);
    pub.tick(stop + SessionPublisher::kIdleGapMs + 1);
    TEST_ASSERT_EQUAL(1000, (int)end.count);
    TEST_ASSERT_EQUAL(500, (int)end.lost);
    TEST_ASSERT_EQUAL(1000 + 500 * 60, (int)end.first.timeMs);  // the 501st event played
    TEST_ASSERT_EQUAL(1000 + 1499 * 60, (int)end.last.timeMs);
}

void test_the_queue_size_fits_the_heap_budget() {
    printf("sizeof(OfflineQueue) = %u bytes\n", (unsigned)sizeof(OfflineQueue));
    TEST_ASSERT_TRUE(sizeof(OfflineQueue) <= 40 * 1024);
}

// ----- the link -----

struct Rig {
    FakeClock clock;
    FakeMqtt mqtt;
    FakeWall wall;
    OfflineQueue queue;
    MqttLink link{clock, mqtt, queue, wall, "hub-a1b2c3d4e5f6", 7};
    Rig() { wall.epoch = 1767225600; }
};

void test_sessions_queue_while_offline_and_go_out_in_order_on_reconnect() {
    Rig r;
    r.mqtt.allowConnect = false;
    SessionPublisher pub(r.queue, r.wall, 7);
    for (int s = 0; s < 3; s++) {
        pub.onNote(note(r.clock.now, (uint8_t)(60 + s)));
        pub.tick(r.clock.now + SessionPublisher::kIdleGapMs + 1);
        r.clock.advance(SessionPublisher::kIdleGapMs + 2);
        r.link.pump();
    }
    TEST_ASSERT_EQUAL(0, (int)r.mqtt.sent.size());
    TEST_ASSERT_EQUAL(6, (int)r.queue.size());  // 3 notes messages and 3 session messages
    r.mqtt.allowConnect = true;
    r.clock.advance(70000);
    for (int i = 0; i < 20; i++) {
        r.link.pump();
        r.clock.advance(MqttLink::kSendEveryMs);
    }
    TEST_ASSERT_EQUAL(0, (int)r.queue.size());
    // status first, then the six queued messages oldest first
    TEST_ASSERT_EQUAL(7, (int)r.mqtt.sent.size());
    TEST_ASSERT_EQUAL_STRING("melophos/hub-a1b2c3d4e5f6/status", r.mqtt.sent[0].topic.c_str());
    TEST_ASSERT_EQUAL_STRING("melophos/hub-a1b2c3d4e5f6/notes", r.mqtt.sent[1].topic.c_str());
    TEST_ASSERT_EQUAL_STRING("melophos/hub-a1b2c3d4e5f6/session", r.mqtt.sent[2].topic.c_str());
    TEST_ASSERT_NOT_NULL(strstr(r.mqtt.sent[1].payload.c_str(), "b7-s1"));
    TEST_ASSERT_NOT_NULL(strstr(r.mqtt.sent[5].payload.c_str(), "b7-s3"));
}

void test_one_queued_message_per_pump_so_a_backlog_never_stalls_the_loop() {
    Rig r;
    SessionPublisher pub(r.queue, r.wall, 1);
    pub.onNote(note(0, 60));
    r.clock.advance(SessionPublisher::kIdleGapMs + 1);
    pub.tick(r.clock.now);
    r.link.pump();  // connects and sends the status: the first message waits its turn in the pace
    TEST_ASSERT_EQUAL(1, (int)r.mqtt.sent.size());
    r.clock.advance(MqttLink::kSendEveryMs);
    r.link.pump();  // one message
    TEST_ASSERT_EQUAL(2, (int)r.queue.size());  // the first is still queued until its PUBACK is read
    TEST_ASSERT_EQUAL(2, (int)r.mqtt.sent.size());
    r.clock.advance(MqttLink::kSendEveryMs);
    r.link.pump();
    TEST_ASSERT_EQUAL(3, (int)r.mqtt.sent.size());
    TEST_ASSERT_EQUAL(1, (int)r.queue.size());
}

void test_connect_backoff_doubles_to_a_minute_and_resets() {
    Rig r;
    r.mqtt.allowConnect = false;
    uint32_t waits[] = {1000, 2000, 4000, 8000, 16000, 32000, 60000, 60000};
    r.link.pump();
    TEST_ASSERT_EQUAL(1, r.mqtt.connects);
    for (uint32_t w : waits) {
        r.clock.advance(w - 1);
        r.link.pump();
        int before = r.mqtt.connects;
        r.clock.advance(1);
        r.link.pump();
        TEST_ASSERT_EQUAL(before + 1, r.mqtt.connects);
    }
    r.mqtt.allowConnect = true;
    r.clock.advance(60000);
    r.link.pump();
    TEST_ASSERT_TRUE(r.link.connected());
    r.mqtt.disconnect();
    r.mqtt.allowConnect = false;
    r.link.pump();  // the first failure after a good connection waits 1 s again
    int c = r.mqtt.connects;
    r.clock.advance(999);
    r.link.pump();
    TEST_ASSERT_EQUAL(c, r.mqtt.connects);
}

void test_a_failed_publish_keeps_the_message() {
    Rig r;
    SessionPublisher pub(r.queue, r.wall, 1);
    pub.onNote(note(0, 60));
    r.clock.advance(SessionPublisher::kIdleGapMs + 1);
    pub.tick(r.clock.now);
    r.link.pump();  // the status
    r.clock.advance(MqttLink::kSendEveryMs);
    r.link.pump();  // the first message
    r.mqtt.failPublish = true;
    r.clock.advance(MqttLink::kSendEveryMs);
    r.link.pump();  // the first message is acknowledged and leaves. The session message then fails to send
    TEST_ASSERT_EQUAL(1, (int)r.queue.size());
    size_t sentBefore = r.mqtt.sent.size();
    TEST_ASSERT_EQUAL(1, (int)r.link.publishFailures());
    r.mqtt.failPublish = false;
    r.clock.advance(1000);
    for (int i = 0; i < 4; i++) {
        r.link.pump();
        r.clock.advance(MqttLink::kSendEveryMs);
    }
    TEST_ASSERT_EQUAL(0, (int)r.queue.size());
    TEST_ASSERT_TRUE(r.mqtt.sent.size() > sentBefore);
}

// ----- QoS 1 delivery -----

static int sessionSeq(const std::string &payload) {
    const char *at = strstr(payload.c_str(), "\"seq\":");
    return at ? atoi(at + 6) : -1;
}

void test_a_message_leaves_the_queue_only_when_the_broker_acknowledges_it() {
    Rig r;
    r.mqtt.autoAck = false;
    SessionPublisher pub(r.queue, r.wall, 7);
    pub.onNote(note(0, 60));
    r.clock.advance(SessionPublisher::kIdleGapMs + 1);
    pub.tick(r.clock.now);
    size_t queued = r.queue.size();
    r.link.pump();
    r.clock.advance(MqttLink::kSendEveryMs);
    r.link.pump();
    TEST_ASSERT_TRUE(r.mqtt.sent.size() >= 2);                 // status then the notes message
    TEST_ASSERT_TRUE(r.mqtt.sent.back().qos1);                 // data goes at QoS 1
    TEST_ASSERT_FALSE(r.mqtt.sent.front().qos1);               // status does not
    for (int i = 0; i < 5; i++) {
        r.clock.advance(1000);
        r.link.pump();
        TEST_ASSERT_EQUAL(queued, r.queue.size());             // no PUBACK: still queued
    }
    int id = r.mqtt.sent.back().id;
    r.mqtt.ackNow(id + 50);                                    // an acknowledgement for something else
    r.link.pump();
    TEST_ASSERT_EQUAL(queued, r.queue.size());
    r.mqtt.ackNow(id);
    r.link.pump();
    TEST_ASSERT_EQUAL(queued - 1, r.queue.size());
}

void test_a_lost_puback_means_a_reconnect_and_the_same_message_again_with_the_same_stamp() {
    Rig r;
    SessionPublisher pub(r.queue, r.wall, 7);
    pub.onNote(note(0, 60));
    r.clock.advance(SessionPublisher::kIdleGapMs + 1);
    pub.tick(r.clock.now);
    r.mqtt.dropAcks = true;  // the broker keeps the message but its PUBACK never arrives
    r.link.pump();
    r.clock.advance(MqttLink::kSendEveryMs);
    r.link.pump();
    std::string first = r.mqtt.sent.back().payload;
    int connects = r.mqtt.connects;
    r.clock.advance(MqttLink::kAckTimeoutMs - 1);
    r.link.pump();
    TEST_ASSERT_EQUAL(connects, r.mqtt.connects);  // not yet
    r.clock.advance(1);
    r.link.pump();  // time-out: the connection is dropped
    TEST_ASSERT_FALSE(r.mqtt.up);
    r.mqtt.dropAcks = false;
    r.clock.advance(70000);
    for (int i = 0; i < 6; i++) {
        r.link.pump();
        r.clock.advance(MqttLink::kSendEveryMs);
    }
    TEST_ASSERT_TRUE(r.link.resends() >= 1);
    // the resent message is identical to the first, byte for byte
    int identical = 0;
    for (auto &m : r.mqtt.sent) {
        identical += m.payload == first;
    }
    TEST_ASSERT_EQUAL(2, identical);
    TEST_ASSERT_EQUAL(0, (int)r.queue.size());
}

void test_seq_rises_by_one_per_kind_across_resends_and_is_never_reused() {
    Rig r;
    SessionPublisher pub(r.queue, r.wall, 3);
    for (int s = 0; s < 3; s++) {
        pub.onNote(note(r.clock.now, (uint8_t)(60 + s)));
        r.clock.advance(SessionPublisher::kIdleGapMs + 1);
        pub.tick(r.clock.now);
    }
    r.mqtt.dropAcks = true;
    r.link.pump();
    r.clock.advance(MqttLink::kSendEveryMs);
    r.link.pump();
    r.clock.advance(MqttLink::kAckTimeoutMs);
    r.link.pump();  // one lost acknowledgement in the middle of delivery
    r.mqtt.dropAcks = false;
    for (int i = 0; i < 200; i++) {
        r.clock.advance(1000);
        r.link.pump();
    }
    int lastNotes = 0, lastSession = 0, repeats = 0;
    for (auto &m : r.mqtt.sent) {
        int seq = sessionSeq(m.payload);
        if (m.topic.find("/notes") != std::string::npos) {
            if (seq == lastNotes) {
                repeats++;
            } else {
                TEST_ASSERT_EQUAL(lastNotes + 1, seq);
            }
            lastNotes = seq;
        } else if (m.topic.find("/session") != std::string::npos) {
            TEST_ASSERT_EQUAL(lastSession + 1, seq);
            lastSession = seq;
        }
    }
    TEST_ASSERT_EQUAL(3, lastNotes);
    TEST_ASSERT_EQUAL(3, lastSession);
    TEST_ASSERT_EQUAL(1, repeats);  // exactly the one resend and it kept its seq
}

void test_an_acknowledgement_never_removes_a_message_the_queue_already_dropped() {
    Rig r;
    r.mqtt.autoAck = false;
    StoredEvent ev[1] = {{0, 60, 80, 0, 0}};
    QueueEntry first = entryFor(Kind::Notes, 0);
    first.startWall = 1767225600;
    r.queue.push(first, ev, 1, r.clock.now);
    r.link.pump();
    r.clock.advance(MqttLink::kSendEveryMs);
    r.link.pump();
    int id = r.mqtt.sent.back().id;
    TEST_ASSERT_TRUE(r.mqtt.sent.back().qos1);
    r.clock.advance(OfflineQueue::kMaxAgeMs);
    QueueEntry next = entryFor(Kind::Session, 0);
    next.startWall = 1767225600;
    r.queue.push(next, nullptr, 0, r.clock.now);  // the one in flight is now over 24 hours old and goes
    TEST_ASSERT_EQUAL(1, (int)r.queue.size());
    TEST_ASSERT_EQUAL(0, (int)r.queue.droppedMessages());  // not counted yet: the broker has it
    r.mqtt.ackNow(id);
    r.link.pump();
    TEST_ASSERT_EQUAL(1, (int)r.queue.size());  // the ack did not eat an innocent message
    // its PUBACK came, so it was delivered: counting it as dropped too would count its event twice
    TEST_ASSERT_EQUAL(0, (int)r.queue.droppedMessages());
    TEST_ASSERT_EQUAL(0, (int)r.queue.droppedEvents());
}

// the same drop with no PUBACK ever: the message is lost and counted once
void test_a_message_dropped_in_flight_whose_acknowledgement_never_comes_is_counted_once() {
    Rig r;
    r.mqtt.dropAcks = true;
    StoredEvent ev[3] = {{0, 60, 80, 0, 0}, {5, 61, 80, 0, 0}, {9, 62, 80, 0, 0}};
    QueueEntry first = entryFor(Kind::Notes, 0);
    first.startWall = 1767225600;
    r.queue.push(first, ev, 3, r.clock.now);
    r.link.pump();
    r.clock.advance(MqttLink::kSendEveryMs);
    r.link.pump();
    r.clock.advance(OfflineQueue::kMaxAgeMs);
    QueueEntry next = entryFor(Kind::Session, 0);
    next.startWall = 1767225600;
    r.queue.push(next, nullptr, 0, r.clock.now);
    TEST_ASSERT_EQUAL(0, (int)r.queue.droppedMessages());
    r.link.pump();  // no PUBACK in 10 s: the link gives up on it
    TEST_ASSERT_EQUAL(1, (int)r.queue.droppedMessages());
    TEST_ASSERT_EQUAL(3, (int)r.queue.droppedEvents());
    for (int i = 0; i < 50; i++) {
        r.clock.advance(MqttLink::kSendEveryMs);
        r.link.pump();
    }
    TEST_ASSERT_EQUAL(1, (int)r.queue.droppedMessages());
    TEST_ASSERT_EQUAL(3, (int)r.queue.droppedEvents());
}

void test_a_message_waits_while_the_clock_is_unset_and_goes_when_it_is_set() {
    Rig r;
    r.wall.epoch = 0;
    SessionPublisher pub(r.queue, r.wall, 1);
    pub.onNote(note(0, 60));
    r.clock.advance(SessionPublisher::kIdleGapMs + 1);
    pub.tick(r.clock.now);
    for (int i = 0; i < 5; i++) {
        r.link.pump();
        r.clock.advance(1000);
    }
    size_t dataMessages = 0;
    for (auto &m : r.mqtt.sent) {
        dataMessages += m.qos1;
    }
    TEST_ASSERT_EQUAL(0, (int)dataMessages);  // status went, data did not
    r.wall.epoch = 1767225600 + 500;
    for (int i = 0; i < 8; i++) {
        r.link.pump();
        r.clock.advance(1000);
    }
    TEST_ASSERT_EQUAL(0, (int)r.queue.size());
}

void test_status_is_sent_on_connect_then_every_minute_with_the_dropped_count() {
    Rig r;
    NoteBus bus;
    for (int i = 0; i < 300; i++) {
        bus.push(note(0, 60));
    }
    StoredEvent ev[1] = {{0, 60, 80, 0, 0}};
    for (uint32_t i = 0; i < OfflineQueue::kMaxMessages + 4; i++) {
        r.queue.push(entryFor(Kind::Notes, i + 1), ev, 1, 0);  // 4 of these push the first ones out
    }
    r.link.setStatus(StatusInfo{"0.1.0", "piano-88", true, false, true, false, totalDropped(bus, r.queue)});
    r.link.pump();
    TEST_ASSERT_NOT_NULL(strstr(r.mqtt.sent[0].payload.c_str(), "\"dropped_events\":49"));  // 45 bus + 4 queue
    r.queue.popFront();
    size_t statuses = 1;
    for (int i = 0; i < 130; i++) {
        r.clock.advance(1000);
        r.link.pump();
    }
    for (auto &m : r.mqtt.sent) {
        statuses += m.topic.find("/status") != std::string::npos;
    }
    TEST_ASSERT_TRUE(statuses >= 3 && statuses <= 4);  // 130 s: the connect one and two more
}

void test_a_message_that_cannot_be_encoded_does_not_block_the_queue() {
    Rig r;
    QueueEntry bad = entryFor(Kind::Notes, 1);
    bad.startWall = 10;  // 1970: refused by the date check
    r.queue.push(bad, nullptr, 0, 0);
    r.queue.push(entryFor(Kind::Session, 1), nullptr, 0, 0);
    QueueEntry good = entryFor(Kind::Session, 2);
    good.startWall = 1767225600;
    r.queue.push(good, nullptr, 0, 0);
    for (int i = 0; i < 5; i++) {
        r.link.pump();
        r.clock.advance(MqttLink::kSendEveryMs);
    }
    TEST_ASSERT_EQUAL(3, (int)r.queue.size());  // the 1970 date is HELD (never dropped for its date) and blocks the rest
    TEST_ASSERT_TRUE(r.link.holdingStale());
    TEST_ASSERT_EQUAL(1, (int)r.link.clearStale());  // until a person clears it
    for (int i = 0; i < 5; i++) {
        r.link.pump();
        r.clock.advance(MqttLink::kSendEveryMs);
    }
    TEST_ASSERT_EQUAL(0, (int)r.queue.size());  // and then the messages behind it go
}

void test_repeated_refused_logins_are_counted_and_reset_by_anything_else() {
    Rig r;
    r.mqtt.refuse = 5;
    for (int i = 0; i < 3; i++) {
        r.clock.advance(70000);
        r.link.pump();
    }
    TEST_ASSERT_EQUAL(3, (int)r.link.loginRefusals());
    r.mqtt.refuse = 0;
    r.mqtt.allowConnect = false;  // a network problem is not a refused login
    r.clock.advance(70000);
    r.link.pump();
    TEST_ASSERT_EQUAL(0, (int)r.link.loginRefusals());
    r.mqtt.refuse = 4;
    r.clock.advance(70000);
    r.link.pump();
    r.mqtt.refuse = 0;
    r.mqtt.allowConnect = true;
    r.clock.advance(70000);
    r.link.pump();
    TEST_ASSERT_EQUAL(0, (int)r.link.loginRefusals());  // a good connection clears it
}

void test_a_refused_login_waits_a_minute_not_a_back_off_step() {
    Rig r;
    r.mqtt.refuse = 5;
    r.link.pump();
    int connects = r.mqtt.connects;
    r.clock.advance(59000);
    for (int i = 0; i < 100; i++) {
        r.clock.advance(1);
        r.link.pump();  // a tight loop of pumps
    }
    TEST_ASSERT_EQUAL(connects, r.mqtt.connects);  // no retry inside the minute
    r.clock.advance(1000);
    r.link.pump();
    TEST_ASSERT_EQUAL(connects + 1, r.mqtt.connects);
}

void test_messages_with_a_start_time_the_server_would_skip_are_held_until_a_person_clears_them() {
    Rig r;  // clock: 2026-01-01
    QueueEntry old = entryFor(Kind::Session, 0);
    old.startWall = r.wall.epoch - 367LL * 86400;
    QueueEntry future = entryFor(Kind::Session, 0);
    future.startWall = r.wall.epoch + 86400 + 60;
    QueueEntry okOld = entryFor(Kind::Session, 0);
    okOld.startWall = r.wall.epoch - 365LL * 86400;
    QueueEntry okSoon = entryFor(Kind::Session, 0);
    okSoon.startWall = r.wall.epoch + 3600;
    for (auto e : {old, future, okOld, okSoon}) {
        r.queue.push(e, nullptr, 0, r.clock.now);
    }
    for (int i = 0; i < 20; i++) {
        r.link.pump();
        r.clock.advance(10);
    }
    // the first is a year and a day old: held at the front, nothing behind it goes yet
    TEST_ASSERT_TRUE(r.link.holdingStale());
    TEST_ASSERT_EQUAL(4, (int)r.queue.size());
    TEST_ASSERT_EQUAL(2, (int)r.link.clearStale());  // the old one and the future one, both at the front
    for (int i = 0; i < 50; i++) {
        r.link.pump();
        r.clock.advance(10);
    }
    size_t sessions = 0;
    for (auto &m : r.mqtt.sent) {
        sessions += m.topic.find("/session") != std::string::npos;
    }
    TEST_ASSERT_EQUAL(2, (int)sessions);
}

void test_the_121st_session_in_an_hour_is_not_started() {
    OfflineQueue q;
    FakeWall wall;
    wall.epoch = 1767225600;
    SessionPublisher pub(q, wall, 1);
    uint32_t t = 0;
    int started = 0;
    for (int i = 0; i < 130; i++) {
        pub.onNote(note(t, 60));
        started += pub.active();
        pub.tick(t + SessionPublisher::kIdleGapMs + 1);  // each session ends by itself
        t += 20000;  // 130 sessions inside 2600 s, so inside one hour
    }
    TEST_ASSERT_EQUAL(120, started);
    TEST_ASSERT_EQUAL(10, (int)pub.refusedSessions());
    // an hour after the first, sessions are allowed again
    t += 3600000;
    pub.onNote(note(t, 60));
    TEST_ASSERT_TRUE(pub.active());
}

void test_a_very_long_session_never_sends_more_than_1000_events_in_one_message() {
    OfflineQueue q;
    FakeWall wall;
    wall.epoch = 1767225600;
    SessionPublisher pub(q, wall, 1);
    FakeClock clock;
    FakeMqtt mqtt;
    MqttLink link(clock, mqtt, q, wall, "hub-a1b2c3d4e5f6", 1);
    for (int i = 0; i < 5000; i++) {
        pub.onNote(note(clock.now, (uint8_t)(30 + i % 60)));
        clock.advance(10);
        pub.tick(clock.now);
        if (i % 20 == 0) {
            link.pump();
            link.pump();
        }
    }
    clock.advance(SessionPublisher::kIdleGapMs + 1);
    pub.tick(clock.now);
    for (int i = 0; i < 2000; i++) {
        link.pump();
        clock.advance(5);
    }
    size_t events = 0;
    for (auto &m : mqtt.sent) {
        if (m.topic.find("/status") != std::string::npos) {
            continue;
        }
        size_t n = 0;
        for (const char *p = m.payload.c_str(); (p = strstr(p, "\"t_ms\"")) != nullptr; p++) {
            n++;
        }
        TEST_ASSERT_TRUE(n <= 1000);
        TEST_ASSERT_TRUE(m.payload.size() < 64 * 1024);  // the server's limit for a notes body
        if (m.topic.find("/session") != std::string::npos) {
            TEST_ASSERT_EQUAL(0, (int)n);  // the closing message carries none
        }
        events += n;
    }
    TEST_ASSERT_EQUAL(5000, (int)events);
}

// ----- the pace: the server keeps at most 100 messages from one hub in any 10 s -----

// a broker that acknowledges at once and notes when each publish of any kind went out
struct TimedMqtt : public FakeMqtt {
    FakeClock *clock = nullptr;
    std::vector<uint32_t> at;
    int publish(const char *topic, const uint8_t *payload, size_t length, bool qos1) override {
        int id = FakeMqtt::publish(topic, payload, length, qos1);
        if (id >= 0) {
            at.push_back(clock->now);
        }
        return id;
    }
};

// RATE_MESSAGES in server/app/ingest.py: it keeps at most this many messages from one hub in any 10 s
static const size_t kServerRateMessages = 100;

// the most publishes inside any 10 s window, slid to start at every publish rather than sampled. The server's window
// is closed: a message exactly 10 s old still counts (ingest.py drops only older ones)
static size_t busiestTenSeconds(const std::vector<uint32_t> &at) {
    size_t most = 0, j = 0;
    for (size_t i = 0; i < at.size(); i++) {
        j = j < i ? i : j;
        while (j < at.size() && (uint32_t)(at[j] - at[i]) <= 10000u) {
            j++;
        }
        most = std::max(most, j - i);
    }
    return most;
}

static uint32_t shortestGap(const std::vector<uint32_t> &at) {
    uint32_t gap = 0xFFFFFFFFu;
    for (size_t i = 1; i < at.size(); i++) {
        gap = std::min(gap, (uint32_t)(at[i] - at[i - 1]));
    }
    return gap;
}

// the queue at its 160 messages: groups of four full notes messages and a session message, 4096 events in all
static void fillQueue(OfflineQueue &q, uint32_t nowMs) {
    StoredEvent ev[kBatchMax];
    for (size_t i = 0; i < kBatchMax; i++) {
        ev[i] = StoredEvent{(uint32_t)(i * 10), (uint8_t)(40 + i), (uint8_t)(i % 2 ? 0 : 80), 0, 0};
    }
    for (size_t m = 0; m < OfflineQueue::kMaxMessages; m++) {
        bool end = m % 5 == 4;
        QueueEntry e = entryFor(end ? Kind::Session : Kind::Notes, 0);
        e.startWall = 1767225600;
        q.push(e, end ? nullptr : ev, end ? 0 : kBatchMax, nowMs);
    }
    TEST_ASSERT_EQUAL((int)OfflineQueue::kMaxMessages, (int)q.size());
    TEST_ASSERT_EQUAL((int)OfflineQueue::kMaxEvents, (int)q.events());
}

// the whole backlog drained by the network task (a pump every 10 ms). dropEvery, when set, closes the connection
// right after every dropEvery-th publish: the next pump reconnects at once
static TimedMqtt &drainBacklog(TimedMqtt &mqtt, uint32_t startMs, size_t dropEvery = 0) {
    FakeClock clock;
    clock.now = startMs;
    mqtt.clock = &clock;
    FakeWall wall;
    wall.epoch = 1767225600;
    OfflineQueue q;
    fillQueue(q, clock.now);
    MqttLink link(clock, mqtt, q, wall, "hub-a1b2c3d4e5f6", 7);
    size_t droppedAt = 0;
    for (int i = 0; i < 20000 && q.size() > 0; i++) {
        link.pump();
        if (dropEvery > 0 && mqtt.at.size() % dropEvery == 0 && mqtt.at.size() != droppedAt && mqtt.up) {
            mqtt.up = false;
            droppedAt = mqtt.at.size();
        }
        clock.advance(10);
    }
    TEST_ASSERT_EQUAL(0, (int)q.size());
    mqtt.clock = nullptr;
    return mqtt;
}

void test_a_full_backlog_never_puts_more_than_100_publishes_in_any_10_seconds() {
    TimedMqtt mqtt;
    drainBacklog(mqtt, 0);
    TEST_ASSERT_EQUAL((int)OfflineQueue::kMaxMessages + 1, (int)mqtt.at.size());  // the status and each message once
    TEST_ASSERT_TRUE(shortestGap(mqtt.at) >= MqttLink::kSendEveryMs);
    size_t most = busiestTenSeconds(mqtt.at);
    printf("busiest 10 s of a 160 message drain: %u publishes, the drain took %u ms\n", (unsigned)most,
           (unsigned)(mqtt.at.back() - mqtt.at.front()));
    TEST_ASSERT_TRUE(most <= 10000 / MqttLink::kSendEveryMs + 1);  // 91
    TEST_ASSERT_TRUE(most <= kServerRateMessages);
    TEST_ASSERT_EQUAL(OfflineQueue::kMaxMessages * MqttLink::kSendEveryMs, mqtt.at.back() - mqtt.at.front());  // 17.6 s
}

void test_the_pace_holds_across_the_millisecond_counter_wrapping() {
    TimedMqtt mqtt;
    drainBacklog(mqtt, 0xFFFFFFFFu - 5000);
    TEST_ASSERT_TRUE(mqtt.at.front() > 0xFFFF0000u && mqtt.at.back() < 0x10000u);  // the drain went through the wrap
    TEST_ASSERT_EQUAL((int)OfflineQueue::kMaxMessages + 1, (int)mqtt.at.size());
    TEST_ASSERT_TRUE(shortestGap(mqtt.at) >= MqttLink::kSendEveryMs);
    TEST_ASSERT_TRUE(busiestTenSeconds(mqtt.at) <= 10000 / MqttLink::kSendEveryMs + 1);
    TEST_ASSERT_TRUE(busiestTenSeconds(mqtt.at) <= kServerRateMessages);
    TEST_ASSERT_EQUAL(OfflineQueue::kMaxMessages * MqttLink::kSendEveryMs, (uint32_t)(mqtt.at.back() - mqtt.at.front()));
}

// a reconnect does not start the budget afresh: the status of the new connection waits its turn like any message
void test_a_reconnect_in_the_middle_of_a_drain_keeps_the_pace() {
    TimedMqtt mqtt;
    drainBacklog(mqtt, 1000, 40);
    TEST_ASSERT_TRUE(mqtt.connects >= 4);
    TEST_ASSERT_TRUE(shortestGap(mqtt.at) >= MqttLink::kSendEveryMs);
    TEST_ASSERT_TRUE(busiestTenSeconds(mqtt.at) <= 10000 / MqttLink::kSendEveryMs + 1);
    TEST_ASSERT_TRUE(busiestTenSeconds(mqtt.at) <= kServerRateMessages);
}

// a quiet link sends a live batch the moment it is queued: the pace only spaces publishes out
void test_a_live_batch_with_an_empty_queue_goes_out_at_once() {
    Rig r;
    r.link.pump();  // connects and sends the status
    r.clock.advance(5000);
    r.link.pump();
    TEST_ASSERT_EQUAL(1, (int)r.mqtt.sent.size());
    StoredEvent ev[2] = {{0, 60, 80, 0, 0}, {10, 60, 0, 0, 0}};
    QueueEntry e = entryFor(Kind::Notes, 0);
    e.startWall = 1767225600;
    r.queue.push(e, ev, 2, r.clock.now);
    r.link.pump();  // the same millisecond
    TEST_ASSERT_EQUAL(2, (int)r.mqtt.sent.size());
    TEST_ASSERT_TRUE(r.mqtt.sent.back().qos1);
}

// ----- what the queue drops and keeps -----

// the event room rule takes the oldest message that HOLDS events. An end message holds none and stays, so the
// server still learns that session 1 ended even when later playing pushed its notes out
void test_a_session_end_stays_queued_when_later_events_push_its_notes_out() {
    Rig r;
    SessionPublisher pub(r.queue, r.wall, 7);
    uint32_t t = 0;
    for (int i = 0; i < 200; i++) {  // 200 events online
        pub.onNote(note(t, (uint8_t)(40 + i % 40), (uint8_t)(i % 2 ? 0 : 80)));
        pub.tick(t);
        r.link.pump();
        t += 60;
        r.clock.now = t;
    }
    r.mqtt.allowConnect = false;  // the link goes down
    r.mqtt.up = false;
    t += SessionPublisher::kIdleGapMs + 1;
    r.clock.now = t;
    pub.tick(t);  // session 1 ends offline: its end message is queued
    r.link.pump();
    TEST_ASSERT_FALSE(pub.active());
    TEST_ASSERT_TRUE(r.queue.hasSession("b7-s1"));
    for (int i = 0; i < 4200; i++) {  // 4200 events offline in session 2
        pub.onNote(note(t, (uint8_t)(40 + i % 40), (uint8_t)(i % 2 ? 0 : 80)));
        pub.tick(t);
        t += 7;
        r.clock.now = t;
        r.link.pump();
    }
    TEST_ASSERT_TRUE(r.queue.droppedEvents() > 0);
    bool endKept = false;
    size_t s1Notes = 0;
    QueueEntry e;
    while (r.queue.front(e)) {
        if (strcmp(e.ref, "b7-s1") == 0) {
            endKept = endKept || e.kind == Kind::Session;
            s1Notes += e.kind == Kind::Notes ? e.eventCount : 0;
        }
        r.queue.popFront();
    }
    TEST_ASSERT_TRUE_MESSAGE(endKept, "session 1's end message was dropped");
    TEST_ASSERT_EQUAL(0, (int)s1Notes);  // its unsent notes were the oldest events and went first
}

// a restored record that could not keep every event: the ones it left out count as dropped, which the status reports
void test_events_a_restored_record_left_out_count_as_dropped() {
    OfflineQueue q;
    FakeWall wall;
    wall.epoch = 1767225600;
    SessionPublisher pub(q, wall, 9);
    static StoredEvent saved[1000];
    for (size_t i = 0; i < 1000; i++) {
        saved[i] = StoredEvent{(uint32_t)(i * 100), (uint8_t)(40 + i % 40), 80, 0, 0};
    }
    pub.restore("b8-s4", "piano-88", "free", 1767225000, saved, 1000, 0, 3096);
    TEST_ASSERT_EQUAL(1000, (int)q.events());
    TEST_ASSERT_EQUAL(3096, (int)q.droppedEvents());
    TEST_ASSERT_EQUAL(0, (int)q.droppedMessages());
    NoteBus bus;
    TEST_ASSERT_EQUAL(3096, (int)totalDropped(bus, q));
    OfflineQueue whole;
    SessionPublisher again(whole, wall, 9);
    again.restore("b8-s4", "piano-88", "free", 1767225000, saved, 1000, 0, 0);
    TEST_ASSERT_EQUAL(0, (int)whole.droppedEvents());
}

// the reviewer's scenario E: a note read after a tick can carry a time a moment before it. The age check must not
// wrap that to 49 days and drop what is queued
void test_note_times_a_moment_behind_the_last_tick_drop_nothing() {
    OfflineQueue q;
    FakeWall wall;
    wall.epoch = 1767225600;
    SessionPublisher pub(q, wall, 3);
    pub.onNote(note(1000, 60));
    pub.tick(1250);  // the first batch goes at 1250
    TEST_ASSERT_EQUAL(1, (int)q.size());
    for (int i = 0; i < 33; i++) {
        pub.onNote(note(1249, (uint8_t)(40 + i), (uint8_t)(i % 2 ? 0 : 80)));  // stamped 1 ms before that tick
    }
    TEST_ASSERT_EQUAL(0, (int)q.droppedMessages());
    TEST_ASSERT_EQUAL(0, (int)q.droppedEvents());
    TEST_ASSERT_EQUAL(33, (int)q.events());  // the first and a full batch of 32: the 33rd waits in the publisher
    q.expire(1250 - 60000);  // up to a minute back is still taken as a moment
    TEST_ASSERT_EQUAL(2, (int)q.size());
}

// the back-off's next attempt time is only read while backing off: a link that stayed up for weeks reconnects at
// once when it drops. A first connect is never held up by where the counter happens to be
void test_a_link_connected_for_weeks_reconnects_at_once_when_it_drops() {
    Rig r;
    r.link.pump();  // connects at 0
    for (int day = 0; day < 30; day++) {
        r.clock.advance(86400000);
        r.link.pump();
    }
    TEST_ASSERT_TRUE(r.link.connected());
    int connects = r.mqtt.connects;
    r.mqtt.up = false;  // the broker goes away after 30 days
    r.clock.advance(20);
    r.link.pump();
    TEST_ASSERT_EQUAL(connects + 1, r.mqtt.connects);
    TEST_ASSERT_TRUE(r.link.connected());
    Rig late;
    late.clock.now = 0xF0000000u;  // a link made 46 days into the counter
    late.link.pump();
    TEST_ASSERT_TRUE(late.link.connected());
}

// ----- a flaky link over hours: each event played reaches the server once or is counted as dropped -----

// a broker that acknowledges rtt ms later and loses some acknowledgements
struct SlowBroker : public MqttClient {
    explicit SlowBroker(FakeClock &c) : clock(c) {}
    FakeClock &clock;
    uint32_t rtt = 5;
    bool allow = true;
    bool up = false;
    int lossPermille = 20;
    std::mt19937 rng{12345};
    std::vector<FakeMqtt::Message> sent;
    std::vector<uint32_t> at;
    std::deque<std::pair<uint32_t, int>> acks;
    int lastId = 0;
    bool connected() override { return up; }
    bool connect() override {
        up = allow;
        acks.clear();
        return up;
    }
    void disconnect() override {
        up = false;
        acks.clear();
    }
    int publish(const char *topic, const uint8_t *payload, size_t length, bool qos1) override {
        if (!up) {
            return -1;
        }
        int id = 0;
        if (qos1) {
            lastId = lastId >= 60000 ? 1 : lastId + 1;
            id = lastId;
            if ((int)(rng() % 1000) >= lossPermille) {
                acks.push_back({clock.now + rtt, id});
            }
        }
        sent.push_back(FakeMqtt::Message{topic, std::string((const char *)payload, length), qos1, id});
        at.push_back(clock.now);
        return id;
    }
    bool pollAck(int &id) override {
        if (acks.empty() || (int32_t)(clock.now - acks.front().first) < 0) {
            return false;
        }
        id = acks.front().second;
        acks.pop_front();
        return true;
    }
    void service() override {}
};

static std::string field(const std::string &payload, const char *key) {
    size_t at = payload.find(key);
    if (at == std::string::npos) {
        return "";
    }
    at += strlen(key);
    size_t end = payload.find_first_of(",\"}", at);
    return payload.substr(at, end - at);
}

// hours of playing with the link dropping for up to 15 minutes at a time, acknowledgements that come late or never
// and the queue overflowing while a message is in flight. The server keeps a notes message once per (boot, seq)
static void flakyHours(unsigned seed, uint32_t hours) {
    std::mt19937 rng(seed);
    FakeClock clock;
    FakeWall wall;
    wall.epoch = 1767225600;
    OfflineQueue q;
    SessionPublisher pub(q, wall, 7);
    SlowBroker b(clock);
    b.rtt = 1 + rng() % 120;
    MqttLink link(clock, b, q, wall, "hub-a1b2c3d4e5f6", 7);
    std::map<std::string, std::vector<Played>> played, arrived;
    std::set<std::string> stored;
    size_t taken = 0;
    auto serverTakes = [&]() {
        for (; taken < b.sent.size(); taken++) {
            const FakeMqtt::Message &m = b.sent[taken];
            if (m.topic.find("/notes") == std::string::npos ||
                !stored.insert(field(m.payload, "\"boot\":") + ":" + field(m.payload, "\"seq\":")).second) {
                continue;  // not notes or a repeat the server drops
            }
            eventsOf(m.payload, arrived[field(m.payload, "\"session_ref\":\"")]);
        }
    };
    clock.now = 1000;
    uint32_t nextPump = clock.now, nextNote = clock.now, nextFlip = clock.now + 5000 + rng() % 60000;
    uint32_t sessions = 0, start = 0;
    std::string ref;
    bool wasActive = false;
    const uint32_t until = clock.now + hours * 3600000u;
    while ((int32_t)(until - clock.now) > 0) {
        uint32_t t = (int32_t)(nextPump - nextNote) < 0 ? nextPump : nextNote;
        if ((int32_t)(nextFlip - t) <= 0) {
            b.allow = !b.allow;
            if (!b.allow) {
                b.up = false;
                b.acks.clear();
            }
            nextFlip = t + (b.allow ? 2000 + rng() % 30000 : 60000 + rng() % 840000);
        }
        clock.now = t;
        if (t == nextNote) {
            uint8_t n = (uint8_t)(30 + rng() % 60), v = (uint8_t)(rng() % 3 ? 70 + rng() % 50 : 0);
            pub.onNote(NoteEvent{t, n, v, 0, NoteSource::UsbMidi});
            if (pub.active()) {
                if (!wasActive) {
                    ref = "b7-s" + std::to_string(++sessions);
                    start = t;
                }
                played[ref].push_back(Played{t - start, n, v});
            }
            wasActive = pub.active();
            uint32_t r = rng() % 10000;
            nextNote = t + (r < 8000 ? 1 + rng() % 15 : r < 9995 ? 20 + rng() % 300 : 125000 + rng() % 60000);
        } else {
            pub.tick(t);
            wasActive = pub.active();
            link.pump();
            serverTakes();
            nextPump = t + 20;
        }
    }
    // the last session ends and everything still queued goes out over a good link
    clock.now += SessionPublisher::kIdleGapMs + 5;
    pub.tick(clock.now);
    b.allow = true;
    b.lossPermille = 0;
    for (int i = 0; i < 200000 && q.size() > 0; i++) {
        link.pump();
        serverTakes();
        clock.now += 20;
    }
    TEST_ASSERT_EQUAL(0, (int)q.size());
    size_t playedAll = 0, arrivedAll = 0;
    for (auto &p : played) {
        playedAll += p.second.size();
        const std::vector<Played> &got = arrived[p.first];
        arrivedAll += got.size();
        size_t j = 0;  // what arrived is what was played, in order, each at most once
        for (const Played &e : got) {
            while (j < p.second.size() && !(p.second[j] == e)) {
                j++;
            }
            TEST_ASSERT_TRUE_MESSAGE(j < p.second.size(), "an event arrived out of order or twice");
            j++;
        }
    }
    printf("seed %u, rtt %u ms: %u sessions, %u events played, %u arrived, %u counted as dropped, %u resends, "
           "busiest 10 s %u publishes\n",
           seed, (unsigned)b.rtt, (unsigned)played.size(), (unsigned)playedAll, (unsigned)arrivedAll,
           (unsigned)q.droppedEvents(), (unsigned)link.resends(), (unsigned)busiestTenSeconds(b.at));
    TEST_ASSERT_TRUE(q.droppedEvents() > 0);  // the run did overflow the queue
    TEST_ASSERT_EQUAL((int)playedAll, (int)(arrivedAll + q.droppedEvents()));
    TEST_ASSERT_TRUE(busiestTenSeconds(b.at) <= kServerRateMessages);
}

void test_every_event_arrives_once_or_is_counted_dropped_over_a_flaky_link() {
    for (unsigned seed : {2u, 4u, 5u}) {
        flakyHours(seed, 2);
    }
}

// ----- the boot counter -----

// the way a run uses the counter: read it at power-up, store it when the broker first accepts the hub
static BootStart startBoot(DurableCounter &c, bool) {
    BootStart b = peekBoot(c);
    if (b.kind == BootStart::Lost || !commitBoot(c, b.boot)) {
        return BootStart{BootStart::Lost, 0};
    }
    return b;
}

static bool followsOn(uint32_t prev, uint32_t now) {
    return now > prev && now <= prev + 2;  // the server accepts up to +1000
}

void test_boot_counter_starts_at_one_rises_by_one_and_never_guesses() {
    FakeFlash f(4);
    DurableCounter c(f, 0, 1, 0x544F4F42);
    BootStart a = startBoot(c, false);
    TEST_ASSERT_TRUE(a.kind == BootStart::Fresh);
    TEST_ASSERT_EQUAL(1, (int)a.boot);
    for (uint32_t expect = 2; expect < 50; expect++) {
        BootStart b = startBoot(c, true);
        TEST_ASSERT_TRUE(b.kind == BootStart::Continued);
        TEST_ASSERT_EQUAL(expect, (int)b.boot);
    }
}

void test_a_wiped_counter_restarts_at_one_and_the_servers_range_check_is_what_stops_it() {
    FakeFlash f(4);
    DurableCounter c(f, 0, 1, 0x544F4F42);
    startBoot(c, false);
    startBoot(c, true);
    for (auto &b : f.raw()) {
        b = 0xFF;  // the state partition was erased
    }
    // a paired hub that never reached the broker also has a counter of 0, so this reads as a fresh start. What
    // stops a wiped counter from publishing is the server's last_boot: boot 1 is not above it (see test_netctl)
    BootStart wiped = startBoot(c, true);
    TEST_ASSERT_TRUE(wiped.kind == BootStart::Fresh);
    TEST_ASSERT_EQUAL(1, (int)wiped.boot);
    BootStart fresh = startBoot(c, false);  // a hub with no identity is a new device
    TEST_ASSERT_TRUE(fresh.kind == BootStart::Continued);
    TEST_ASSERT_EQUAL(2, (int)fresh.boot);
}

void test_a_counter_that_cannot_be_written_is_lost() {
    FakeFlash f(4);
    DurableCounter c(f, 0, 1, 0x544F4F42);
    startBoot(c, false);
    f.cutAfter(0);  // every write fails
    TEST_ASSERT_TRUE(startBoot(c, true).kind == BootStart::Lost);
    FakeFlash tiny(0);  // no state partition at all
    DurableCounter d(tiny, 0, 1, 0x544F4F42);
    TEST_ASSERT_TRUE(startBoot(d, true).kind == BootStart::Lost);
    TEST_ASSERT_TRUE(startBoot(d, false).kind == BootStart::Lost);
}

// power cut at every step of raising the counter: the next boot never repeats and never jumps far
void test_boot_counter_never_repeats_or_jumps_across_power_cuts() {
    long steps;
    {
        FakeFlash f(4);
        DurableCounter c(f, 0, 1, 0x544F4F42);
        startBoot(c, false);
        f.resetCounters();
        startBoot(c, true);
        steps = f.steps();
    }
    for (long cut = 0; cut <= steps; cut++) {
        FakeFlash f(4);
        DurableCounter c(f, 0, 1, 0x544F4F42);
        uint32_t last = startBoot(c, false).boot;
        last = startBoot(c, true).boot;
        f.cutAfter(cut);
        startBoot(c, true);  // this boot dies part way
        f.restorePower();
        DurableCounter after(f, 0, 1, 0x544F4F42);
        BootStart next = startBoot(after, true);
        TEST_ASSERT_TRUE(next.kind == BootStart::Continued);
        TEST_ASSERT_TRUE_MESSAGE(followsOn(last, next.boot), "the boot repeated or jumped");
    }
}

void test_the_boot_counter_is_not_written_at_power_up_so_an_offline_restart_loop_costs_nothing() {
    FakeFlash f(4);
    DurableCounter c(f, 0, 1, 0x544F4F42);
    startBoot(c, false);
    startBoot(c, true);
    f.resetCounters();
    for (int i = 0; i < 5000; i++) {
        DurableCounter again(f, 0, 1, 0x544F4F42);
        BootStart b = peekBoot(again);  // 5000 restarts that never reach the broker
        TEST_ASSERT_EQUAL(3, (int)b.boot);
    }
    TEST_ASSERT_EQUAL(0, (int)f.steps());  // not one flash operation and so no wear and no jump
}

void test_the_counter_appends_and_erases_once_in_511_writes() {
    FakeFlash f(4);
    DurableCounter c(f, 0, 1, 0x544F4F42);
    for (uint32_t i = 1; i <= 2000; i++) {
        TEST_ASSERT_EQUAL(i, (int)c.next());
    }
    TEST_ASSERT_EQUAL(4, (int)f.erases());  // 2000 / 511 sectors started: 1, 2, 3 and 4
    TEST_ASSERT_EQUAL(2000, (int)DurableCounter(f, 0, 1, 0x544F4F42).value());
    // a 1 Hz restart loop that reached the broker every time: 2 x 511 appends per erase of one sector
    uint32_t worst = 0;
    for (uint32_t i = 0; i < 2; i++) {
        worst = std::max(worst, f.wear(i));
    }
    TEST_ASSERT_TRUE(worst <= 2);
}

void test_the_boot_range_rule() {
    TEST_ASSERT_TRUE(bootInRange(5, -1));                // the server did not say
    TEST_ASSERT_TRUE(bootInRange(1, 0));                 // a new device starts anywhere up to 1 000 000
    TEST_ASSERT_TRUE(bootInRange(1000000, 0));
    TEST_ASSERT_FALSE(bootInRange(1000001, 0));
    TEST_ASSERT_TRUE(bootInRange(8, 7));
    TEST_ASSERT_TRUE(bootInRange(1007, 7));
    TEST_ASSERT_FALSE(bootInRange(1008, 7));             // more than 1000 above
    TEST_ASSERT_FALSE(bootInRange(7, 7));                // not above what the server saw: refused for good
    TEST_ASSERT_FALSE(bootInRange(3, 7));                // the counter went back
}

void test_nothing_is_published_for_a_device_id_the_server_would_refuse() {
    FakeClock clock;
    FakeMqtt mqtt;
    FakeWall wall;
    wall.epoch = 1767225600;
    OfflineQueue q;
    MqttLink link(clock, mqtt, q, wall, "HUB+1", 1);
    for (int i = 0; i < 5; i++) {
        link.pump();
        clock.advance(70000);
    }
    TEST_ASSERT_EQUAL(0, (int)mqtt.sent.size());
}

// ----- the durable boot counter -----

void test_boot_counter_rises_and_survives_a_cut_at_every_step() {
    long steps;
    {
        FakeFlash f(4);
        DurableCounter c(f, 0, 1, 0x544F4F42);
        c.next();
        f.resetCounters();
        c.next();
        steps = f.steps();
    }
    for (long cut = 0; cut <= steps; cut++) {
        FakeFlash f(4);
        DurableCounter c(f, 0, 1, 0x544F4F42);
        TEST_ASSERT_EQUAL(1, (int)c.next());
        TEST_ASSERT_EQUAL(2, (int)c.next());
        f.cutAfter(cut);
        uint32_t got = c.next();
        f.restorePower();
        DurableCounter after(f, 0, 1, 0x544F4F42);
        uint32_t v = after.value();
        TEST_ASSERT_TRUE(v == 2 || v == 3);
        if (got != 0) {
            TEST_ASSERT_EQUAL(got, v);
        }
        // never hands out a number already handed out
        uint32_t n = after.next();
        TEST_ASSERT_TRUE(n > 2);
    }
}

// the restart a hub with no identity makes before it pairs as a new device: it carries on from the highest number
// it can still read and a cut at any step leaves a log that is still damaged (tried again) or reads lower, never one
// that is damaged in a new way
void test_a_damaged_counter_restarts_for_a_new_device_and_survives_a_cut_at_every_step() {
    long steps;
    {
        FakeFlash f(4);
        DurableCounter c(f, 0, 1, 0x544F4F42);
        for (int i = 0; i < 5; i++) {
            c.next();
        }
        f.raw()[0] ^= 0x01;
        TEST_ASSERT_TRUE(c.damaged());
        TEST_ASSERT_EQUAL(0, (int)c.value());
        TEST_ASSERT_EQUAL(0, (int)c.next());  // a damaged log refuses to write
        f.resetCounters();
        TEST_ASSERT_TRUE(c.restartForNewDevice());
        steps = f.steps();
        TEST_ASSERT_FALSE(c.damaged());
        TEST_ASSERT_EQUAL(5, (int)c.value());
        TEST_ASSERT_EQUAL(6, (int)c.next());
    }
    for (long cut = 0; cut < steps; cut++) {
        FakeFlash f(4);
        DurableCounter c(f, 0, 1, 0x544F4F42);
        for (int i = 0; i < 5; i++) {
            c.next();
        }
        f.raw()[0] ^= 0x01;
        f.cutAfter(cut);
        bool ok = c.restartForNewDevice();
        f.restorePower();
        DurableCounter after(f, 0, 1, 0x544F4F42);
        // lost (tried again at the next boot) or the carried-on value: never a lower number
        TEST_ASSERT_TRUE(after.damaged() || after.value() == 5);
        // true exactly when the flash reads it so, judged by what it reads and not by the last write
        TEST_ASSERT_EQUAL(!after.damaged() && after.value() == 5, ok);
        TEST_ASSERT_TRUE(after.restartForNewDevice());  // the next boot tries again and succeeds
        TEST_ASSERT_FALSE(after.damaged());
        // never lower. A cut half way through an erase leaves noise, which reads as unreadable records and so as
        // numbers already used: the next try carries on above them
        TEST_ASSERT_TRUE(after.value() >= 5);
        TEST_ASSERT_TRUE(after.value() <= 5 + 511);  // at most one sector of noise
    }
}

void test_a_healthy_counter_is_left_alone_and_a_full_one_starts_from_zero() {
    FakeFlash f(4);
    DurableCounter c(f, 0, 1, 0x544F4F42);
    c.next();
    c.next();
    f.resetCounters();
    TEST_ASSERT_TRUE(c.restartForNewDevice());
    TEST_ASSERT_EQUAL(0, (int)f.steps());  // nothing written
    TEST_ASSERT_EQUAL(2, (int)c.value());
    TEST_ASSERT_TRUE(c.raiseTo(0xFFFFFFFFu));
    TEST_ASSERT_TRUE(peekBoot(c).kind == BootStart::Lost);
    TEST_ASSERT_TRUE(c.restartForNewDevice());  // past 1 000 000 a new device would be refused, so it starts at 0
    TEST_ASSERT_EQUAL(0, (int)c.value());
    TEST_ASSERT_TRUE(peekBoot(c).kind == BootStart::Fresh);
}

// the new device limit: the server takes a first boot up to 1 000 000 (MAX_FIRST_BOOT), so a counter at 999 999
// (next boot 1 000 000) is usable as it is and one at 1 000 000 (next boot 1 000 001) starts again from 0
void test_a_counter_at_the_new_device_limit_starts_again_and_one_below_it_does_not() {
    {
        FakeFlash f(4);
        DurableCounter c(f, 0, 1, 0x544F4F42);
        TEST_ASSERT_TRUE(c.raiseTo(999999));
        f.resetCounters();
        TEST_ASSERT_TRUE(c.restartForNewDevice());
        TEST_ASSERT_EQUAL(0, (int)f.steps());  // nothing written
        BootStart b = peekBoot(c);
        TEST_ASSERT_EQUAL(1000000, (int)b.boot);
        TEST_ASSERT_TRUE(bootInRange(b.boot, 0));
    }
    {
        FakeFlash f(4);
        DurableCounter c(f, 0, 1, 0x544F4F42);
        TEST_ASSERT_TRUE(c.raiseTo(1000000));
        TEST_ASSERT_FALSE(bootInRange(peekBoot(c).boot, 0));  // 1 000 001 would be refused for ever
        TEST_ASSERT_TRUE(c.restartForNewDevice());
        TEST_ASSERT_EQUAL(0, (int)c.value());
        TEST_ASSERT_EQUAL(1, (int)peekBoot(c).boot);
    }
}

// a bad header over an OLDER sector hides nothing: every record behind it is below the value the newer sector
// holds, so the counter reads on. 700 boots: 511 in sector 0, then sector 1
void test_a_bad_header_over_older_records_is_not_damage_and_the_counter_reads_on() {
    FakeFlash f(4);
    DurableCounter c(f, 0, 1, 0x544F4F42);
    for (int i = 0; i < 700; i++) {
        TEST_ASSERT_EQUAL(i + 1, (int)c.next());
    }
    f.raw()[0] ^= 0x01;  // bit 0 of sector 0's header
    TEST_ASSERT_FALSE(c.damaged());
    TEST_ASSERT_EQUAL(700, (int)c.value());
    TEST_ASSERT_TRUE(peekBoot(c).kind == BootStart::Continued);
    TEST_ASSERT_EQUAL(701, (int)c.next());
    // the same bit in the NEWER sector's header hides 512 to 701 behind it: that is damage
    f.raw()[4096] ^= 0x01;
    TEST_ASSERT_TRUE(c.damaged());
    TEST_ASSERT_TRUE(peekBoot(c).kind == BootStart::Lost);
}

// small sectors (7 records each) so the log spans both. The damaged sector is the NEWER one, sector 1 or sector 0,
// and the other still holds valid but lower numbers. At every cut point of the restart the counter reads as the
// carried-on value, as lost (tried again at the next boot) or as blank, never as one of those lower numbers
static void restartCutAtEveryStep(int boots, size_t damagedHeaderAt, uint32_t carried) {
    long steps;
    auto build = [&](FakeFlash &f) {
        DurableCounter c(f, 0, 1, 0x544F4F42);
        for (int i = 0; i < boots; i++) {
            c.next();
        }
        TEST_ASSERT_EQUAL(boots, (int)c.value());
        f.raw()[damagedHeaderAt] ^= 0x01;
        TEST_ASSERT_TRUE(c.damaged());
    };
    {
        FakeFlash f(4, 64);
        build(f);
        DurableCounter c(f, 0, 1, 0x544F4F42);
        f.resetCounters();
        TEST_ASSERT_TRUE(c.restartForNewDevice());
        steps = f.steps();
        TEST_ASSERT_EQUAL(carried, c.value());
    }
    for (long cut = 0; cut <= steps; cut++) {
        FakeFlash f(4, 64);
        build(f);
        DurableCounter c(f, 0, 1, 0x544F4F42);
        f.cutAfter(cut);
        c.restartForNewDevice();
        f.restorePower();
        DurableCounter after(f, 0, 1, 0x544F4F42);
        char what[80];
        snprintf(what, sizeof what, "cut after %ld steps: the counter reads %u", cut, (unsigned)after.value());
        TEST_ASSERT_TRUE_MESSAGE(after.damaged() || after.value() == carried || after.value() == 0, what);
        TEST_ASSERT_TRUE(after.restartForNewDevice());  // the next boot finishes it
        TEST_ASSERT_EQUAL(carried, after.value());
    }
}

void test_a_cut_restart_never_leaves_an_older_sector_reading_as_current() {
    restartCutAtEveryStep(10, 64, 10);  // 1 to 7 in sector 0, 8 to 10 in sector 1, whose header is damaged
    restartCutAtEveryStep(17, 0, 17);   // then 11 to 14 in sector 1 and 15 to 17 in sector 0 again, damaged
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_topics_follow_the_protocol);
    RUN_TEST(test_device_ids_that_the_server_would_refuse_are_never_published_to);
    RUN_TEST(test_iso_time_including_a_leap_day_and_the_bounds);
    RUN_TEST(test_payloads_match_the_golden_files);
    RUN_TEST(test_a_session_that_began_before_the_clock_was_set_is_dated_once_it_is);
    RUN_TEST(test_batches_are_every_250_ms_and_capped_at_32_events);
    RUN_TEST(test_a_session_ends_after_a_quiet_gap_and_a_new_one_gets_a_new_ref);
    RUN_TEST(test_queue_drops_oldest_first_and_counts);
    RUN_TEST(test_a_message_the_broker_may_have_is_never_dropped_for_room);
    RUN_TEST(test_queue_event_pool_limit_holds);
    RUN_TEST(test_queue_age_limit_including_the_counter_wrapping);
    RUN_TEST(test_queue_refuses_bad_pushes);
    RUN_TEST(test_worst_case_message_fits_the_payload_limit);
    RUN_TEST(test_slow_playing_offline_keeps_a_whole_session_up_to_the_event_limit);
    RUN_TEST(test_fast_playing_offline_fills_the_event_pool_before_the_message_table);
    RUN_TEST(test_past_the_event_limit_the_oldest_events_go_and_are_counted);
    RUN_TEST(test_restoring_a_thousand_event_session_keeps_every_event);
    RUN_TEST(test_a_batch_never_joins_the_message_that_may_be_in_flight);
    RUN_TEST(test_events_merged_into_a_message_keep_their_full_age_limit);
    RUN_TEST(test_session_slots_run_out_before_the_message_table_and_the_oldest_go);
    RUN_TEST(test_the_end_listener_gets_the_newest_thousand_unsent_events_and_the_count_left_out);
    RUN_TEST(test_the_queue_size_fits_the_heap_budget);
    RUN_TEST(test_sessions_queue_while_offline_and_go_out_in_order_on_reconnect);
    RUN_TEST(test_one_queued_message_per_pump_so_a_backlog_never_stalls_the_loop);
    RUN_TEST(test_connect_backoff_doubles_to_a_minute_and_resets);
    RUN_TEST(test_a_failed_publish_keeps_the_message);
    RUN_TEST(test_a_message_waits_while_the_clock_is_unset_and_goes_when_it_is_set);
    RUN_TEST(test_an_acknowledgement_never_removes_a_message_the_queue_already_dropped);
    RUN_TEST(test_seq_rises_by_one_per_kind_across_resends_and_is_never_reused);
    RUN_TEST(test_a_lost_puback_means_a_reconnect_and_the_same_message_again_with_the_same_stamp);
    RUN_TEST(test_a_message_leaves_the_queue_only_when_the_broker_acknowledges_it);
    RUN_TEST(test_status_is_sent_on_connect_then_every_minute_with_the_dropped_count);
    RUN_TEST(test_a_message_that_cannot_be_encoded_does_not_block_the_queue);
    RUN_TEST(test_repeated_refused_logins_are_counted_and_reset_by_anything_else);
    RUN_TEST(test_a_refused_login_waits_a_minute_not_a_back_off_step);
    RUN_TEST(test_messages_with_a_start_time_the_server_would_skip_are_held_until_a_person_clears_them);
    RUN_TEST(test_the_121st_session_in_an_hour_is_not_started);
    RUN_TEST(test_a_very_long_session_never_sends_more_than_1000_events_in_one_message);
    RUN_TEST(test_a_message_dropped_in_flight_whose_acknowledgement_never_comes_is_counted_once);
    RUN_TEST(test_a_full_backlog_never_puts_more_than_100_publishes_in_any_10_seconds);
    RUN_TEST(test_the_pace_holds_across_the_millisecond_counter_wrapping);
    RUN_TEST(test_a_reconnect_in_the_middle_of_a_drain_keeps_the_pace);
    RUN_TEST(test_a_live_batch_with_an_empty_queue_goes_out_at_once);
    RUN_TEST(test_a_session_end_stays_queued_when_later_events_push_its_notes_out);
    RUN_TEST(test_events_a_restored_record_left_out_count_as_dropped);
    RUN_TEST(test_note_times_a_moment_behind_the_last_tick_drop_nothing);
    RUN_TEST(test_a_link_connected_for_weeks_reconnects_at_once_when_it_drops);
    RUN_TEST(test_every_event_arrives_once_or_is_counted_dropped_over_a_flaky_link);
    RUN_TEST(test_boot_counter_starts_at_one_rises_by_one_and_never_guesses);
    RUN_TEST(test_a_wiped_counter_restarts_at_one_and_the_servers_range_check_is_what_stops_it);
    RUN_TEST(test_a_counter_that_cannot_be_written_is_lost);
    RUN_TEST(test_boot_counter_never_repeats_or_jumps_across_power_cuts);
    RUN_TEST(test_the_boot_counter_is_not_written_at_power_up_so_an_offline_restart_loop_costs_nothing);
    RUN_TEST(test_the_counter_appends_and_erases_once_in_511_writes);
    RUN_TEST(test_the_boot_range_rule);
    RUN_TEST(test_nothing_is_published_for_a_device_id_the_server_would_refuse);
    RUN_TEST(test_boot_counter_rises_and_survives_a_cut_at_every_step);
    RUN_TEST(test_a_damaged_counter_restarts_for_a_new_device_and_survives_a_cut_at_every_step);
    RUN_TEST(test_a_healthy_counter_is_left_alone_and_a_full_one_starts_from_zero);
    RUN_TEST(test_a_counter_at_the_new_device_limit_starts_again_and_one_below_it_does_not);
    RUN_TEST(test_a_bad_header_over_older_records_is_not_damage_and_the_counter_reads_on);
    RUN_TEST(test_a_cut_restart_never_leaves_an_older_sector_reading_as_current);
    return UNITY_END();
}
