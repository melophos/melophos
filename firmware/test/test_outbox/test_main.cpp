#include <string.h>
#include <unity.h>

#include <algorithm>
#include <random>
#include <string>

#include "../support/fakes.h"
#include "outbox.h"

using namespace melophos;

void setUp() {}
void tearDown() {}

static QueueEntry session(const char *ref, int64_t startWall = 1767225600) {
    QueueEntry e{};
    e.kind = Kind::Session;
    strcpy(e.ref, ref);
    strcpy(e.profile, "piano-88");
    strcpy(e.mode, "melody");
    e.startWall = startWall;
    e.startMono = 1000;
    return e;
}

static std::vector<StoredEvent> events(int n, uint32_t base = 1000) {
    std::vector<StoredEvent> v;
    for (int i = 0; i < n; i++) {
        v.push_back(StoredEvent{base + (uint32_t)i * 10, (uint8_t)(30 + i % 60), 80, 0, 0});
    }
    return v;
}

static Outbox::Saved &saved() {
    static Outbox::Saved s;
    return s;
}

// the network task's loop: a pump every 10 ms for ms
static void pumpFor(MqttLink &link, FakeClock &clock, uint32_t ms) {
    for (uint32_t t = 0; t < ms; t += 10) {
        link.pump();
        clock.advance(10);
    }
}

// count notes 50 ms apart from `from`, then the quiet gap: the session ends offline with every event unsent. Returns
// the time it ended
static uint32_t playOffline(SessionPublisher &pub, int count, uint32_t from) {
    for (int i = 0; i < count; i++) {
        pub.onNote(NoteEvent{from + (uint32_t)(i * 50), (uint8_t)(40 + i % 30), (uint8_t)(i % 2 ? 0 : 80), 0, NoteSource::UsbMidi});
    }
    uint32_t last = from + (uint32_t)(count * 50);
    pub.tick(last);
    pub.tick(last + SessionPublisher::kIdleGapMs + 1);
    return last + SessionPublisher::kIdleGapMs + 1;
}

// every message of a session leaves by its acknowledgement
static void acknowledgeAll(OfflineQueue &q, const char *ref) {
    QueueEntry e;
    while (q.hasSession(ref) && q.front(e)) {
        q.popFrontIf(e.id);
    }
}

void test_a_session_survives_a_restart_until_it_is_delivered() {
    FakeFlash flash(4);
    {
        Outbox box(flash, 0);
        auto ev = events(40);
        box.sessionEnded(session("b3-s1"), ev.data(), ev.size());
    }
    Outbox after(flash, 0);  // power came back
    TEST_ASSERT_TRUE(after.load(saved()));
    TEST_ASSERT_EQUAL_STRING("b3-s1", saved().ref);
    TEST_ASSERT_EQUAL_STRING("piano-88", saved().profile);
    TEST_ASSERT_EQUAL_STRING("melody", saved().mode);
    TEST_ASSERT_EQUAL(40, saved().count);
    TEST_ASSERT_EQUAL(0, (int)saved().events[0].timeMs);   // saved relative to the session start
    TEST_ASSERT_EQUAL(390, (int)saved().events[39].timeMs);
    TEST_ASSERT_EQUAL(1767225600LL, saved().startWall);
    long erases = flash.erases();
    TEST_ASSERT_TRUE(after.markDelivered());
    TEST_ASSERT_EQUAL(erases, flash.erases());              // clearing the flag costs no erase
    Outbox third(flash, 0);
    TEST_ASSERT_FALSE(third.load(saved()));                 // delivered: nothing to send again
}

void test_only_the_last_session_is_kept_and_a_new_one_goes_to_the_other_slot() {
    FakeFlash flash(4);
    Outbox box(flash, 0);
    auto a = events(5), b = events(7);
    box.sessionEnded(session("b1-s1"), a.data(), a.size());
    box.sessionEnded(session("b1-s2"), b.data(), b.size());
    Outbox after(flash, 0);
    TEST_ASSERT_TRUE(after.load(saved()));
    TEST_ASSERT_EQUAL_STRING("b1-s2", saved().ref);
    TEST_ASSERT_EQUAL(7, saved().count);
}

void test_the_thousand_event_cap_keeps_the_newest_and_counts_the_rest() {
    FakeFlash flash(4);
    Outbox box(flash, 0);
    auto ev = events(1500);
    box.sessionEnded(session("b1-s1"), ev.data(), ev.size());
    Outbox after(flash, 0);
    TEST_ASSERT_TRUE(after.load(saved()));
    TEST_ASSERT_EQUAL(1000, saved().count);
    TEST_ASSERT_EQUAL(500, saved().lost);
    TEST_ASSERT_EQUAL(5000, (int)saved().events[0].timeMs);  // event 500 of 1500 is the first kept
    TEST_ASSERT_EQUAL(14990, (int)saved().events[999].timeMs);  // the very last event, 1499 x 10 ms in
}

void test_an_undated_session_is_not_saved() {
    FakeFlash flash(4);
    Outbox box(flash, 0);
    auto ev = events(3);
    box.sessionEnded(session("b1-s1", 0), ev.data(), ev.size());
    TEST_ASSERT_EQUAL(0, (int)box.writes());
    TEST_ASSERT_EQUAL(0, (int)flash.erases());
}

// a cut at every step of writing the second session leaves the first or the second, whole
void test_power_cut_at_every_step_keeps_a_whole_record() {
    long steps;
    {
        FakeFlash flash(4);
        Outbox box(flash, 0);
        auto a = events(60);
        box.sessionEnded(session("b1-s1"), a.data(), a.size());
        flash.resetCounters();
        auto b = events(80);
        box.sessionEnded(session("b1-s2"), b.data(), b.size());
        steps = flash.steps();
    }
    TEST_ASSERT_TRUE(steps > 600);
    for (long cut = 0; cut <= steps; cut += 1) {
        FakeFlash flash(4);
        Outbox box(flash, 0);
        auto a = events(60);
        box.sessionEnded(session("b1-s1"), a.data(), a.size());
        flash.cutAfter(cut);
        auto b = events(80);
        box.sessionEnded(session("b1-s2"), b.data(), b.size());
        flash.restorePower();
        Outbox after(flash, 0);
        TEST_ASSERT_TRUE_MESSAGE(after.load(saved()), "a session was lost to the cut");
        bool first = !strcmp(saved().ref, "b1-s1") && saved().count == 60;
        bool second = !strcmp(saved().ref, "b1-s2") && saved().count == 80;
        TEST_ASSERT_TRUE_MESSAGE(first || second, "a torn record was accepted");
    }
}

// the wear claim: one 2 sector erase per session that ends, spread over four sectors
void test_flash_writes_per_ordinary_day() {
    FakeFlash flash(4);
    Outbox box(flash, 0);
    auto ev = events(30);
    flash.resetCounters();
    for (int s = 0; s < 5; s++) {  // five sessions a day
        box.sessionEnded(session("b1-s1"), ev.data(), ev.size());
        box.markDelivered();
    }
    TEST_ASSERT_EQUAL(10, flash.erases());  // 5 sessions, 2 sectors each and delivery added none
    for (int day = 1; day < 100; day++) {
        for (int s = 0; s < 5; s++) {
            box.sessionEnded(session("b1-s1"), ev.data(), ev.size());
            box.markDelivered();
        }
    }
    uint32_t most = 0;
    for (uint32_t i = 0; i < 4; i++) {
        most = std::max(most, flash.wear(i));
    }
    TEST_ASSERT_EQUAL(250, (int)most);  // 100 days x 5 sessions x 2 sectors, over 4 sectors: 250 each
}

void test_saves_are_rate_limited_so_a_fast_sender_cannot_wear_the_flash_out() {
    FakeFlash flash(4);
    FakeClock clock;
    Outbox box(flash, 0, &clock);
    auto ev = events(5);
    flash.resetCounters();
    // a hostile sender: a session ending every 2 minutes (the idle gap) for a whole day
    for (int i = 0; i < 720; i++) {
        box.sessionEnded(session("b1-s1"), ev.data(), ev.size());
        box.markDelivered();
        clock.advance(120000);
    }
    TEST_ASSERT_EQUAL(144, (int)box.writes());         // one in ten minutes: 144 a day, not 720
    TEST_ASSERT_EQUAL(144 * 2, (int)flash.erases());   // 2 sectors a save
    TEST_ASSERT_EQUAL(576, (int)box.skipped());
    uint32_t most = 0;
    for (uint32_t i = 0; i < 4; i++) {
        most = std::max(most, flash.wear(i));
    }
    TEST_ASSERT_EQUAL(72, (int)most);  // 144 saves x 2 sectors over 4 sectors: every sector is erased 72 times in the day, 1388 days to 100 000
}

void test_hostile_flash_never_loads_a_bad_record() {
    std::mt19937 rng(std::random_device{}());
    for (int round = 0; round < 300; round++) {
        FakeFlash flash(4);
        Outbox box(flash, 0);
        auto ev = events(1 + (int)(rng() % 200));
        box.sessionEnded(session("b1-s1"), ev.data(), ev.size());
        // damage it: a few random byte changes in either slot
        for (int k = 0; k < 1 + (int)(rng() % 4); k++) {
            flash.raw()[rng() % (4 * 4096)] ^= (uint8_t)(1 + rng() % 255);
        }
        Outbox after(flash, 0);
        if (after.load(saved())) {
            TEST_ASSERT_TRUE(saved().count <= Outbox::kMaxEvents);
            TEST_ASSERT_TRUE(strlen(saved().ref) <= kRefMax);
        }
    }
}

// the whole path: saved, restored into the queue after a restart, delivered, marked
void test_restored_session_is_delivered_with_a_new_boot_and_the_saved_date() {
    FakeFlash flash(4);
    FakeClock clock;
    FakeWall wall;  // the clock is not set at boot: the saved date is what dates the session
    {
        OfflineQueue q;
        SessionPublisher pub(q, wall, 4);
        wall.epoch = 1767225600;
        Outbox box(flash, 0);
        pub.setEndListener(&box);
        for (int i = 0; i < 70; i++) {
            pub.onNote(NoteEvent{(uint32_t)(i * 50), (uint8_t)(40 + i % 30), 80, 0, NoteSource::UsbMidi});
        }
        pub.tick(70 * 50);
        pub.tick(70 * 50 + SessionPublisher::kIdleGapMs + 1);  // the session ends with everything unsent: offline
    }
    // power cut, then a new boot (5)
    OfflineQueue q;
    wall.epoch = 0;
    SessionPublisher pub(q, wall, 5);
    Outbox box(flash, 0);
    box.attach(q);
    TEST_ASSERT_TRUE(box.load(saved()));
    pub.restore(saved().ref, saved().profile, saved().mode, saved().startWall, saved().events, saved().count, 0);
    TEST_ASSERT_TRUE(q.hasSession("b4-s1"));
    TEST_ASSERT_FALSE(box.settle(q));  // still queued
    FakeMqtt mqtt;
    wall.epoch = 1767225600 + 10000;  // meanwhile the clock was set, but the old date must be kept
    MqttLink link(clock, mqtt, q, wall, "hub-abc", 5);
    pumpFor(link, clock, 2000);
    TEST_ASSERT_FALSE(q.hasSession("b4-s1"));
    TEST_ASSERT_TRUE(box.settle(q));
    int events = 0;
    for (auto &m : mqtt.sent) {
        if (m.topic.find("/status") != std::string::npos) {
            continue;
        }
        TEST_ASSERT_NOT_NULL(strstr(m.payload.c_str(), "\"boot\":5"));
        TEST_ASSERT_NOT_NULL(strstr(m.payload.c_str(), "\"started_at\":\"2026-01-01T00:00:00Z\""));
        for (const char *p = m.payload.c_str(); (p = strstr(p, "\"t_ms\"")) != nullptr; p++) {
            events++;
        }
    }
    TEST_ASSERT_EQUAL(70, events);
    Outbox again(flash, 0);
    TEST_ASSERT_FALSE(again.load(saved()));
}


// a session saved at its end and then delivered in the same run is marked, so the next boot does not queue it again
void test_a_session_saved_and_delivered_in_the_same_run_is_not_queued_again() {
    FakeFlash flash(4);
    FakeClock clock;
    FakeWall wall;
    wall.epoch = 1767225600;
    {
        OfflineQueue q;
        SessionPublisher pub(q, wall, 4);
        Outbox box(flash, 0);
        box.attach(q);
        pub.setEndListener(&box);
        for (int i = 0; i < 40; i++) {
            pub.onNote(NoteEvent{(uint32_t)(i * 50), (uint8_t)(40 + i % 30), 80, 0, NoteSource::UsbMidi});
        }
        pub.tick(40 * 50);
        pub.tick(40 * 50 + SessionPublisher::kIdleGapMs + 1);  // ends offline: saved with every event unsent
        TEST_ASSERT_EQUAL_STRING("b4-s1", box.watching());
        TEST_ASSERT_FALSE(box.settle(q));  // still queued: nothing is marked
        clock.now = 40 * 50 + SessionPublisher::kIdleGapMs + 2;
        FakeMqtt mqtt;
        MqttLink link(clock, mqtt, q, wall, "hub-abc", 4);
        pumpFor(link, clock, 2000);
        TEST_ASSERT_FALSE(q.hasSession("b4-s1"));
        TEST_ASSERT_TRUE(box.settle(q));
        TEST_ASSERT_FALSE(box.settle(q));  // once
        TEST_ASSERT_EQUAL_STRING("", box.watching());
    }
    Outbox next(flash, 0);  // the next boot
    TEST_ASSERT_FALSE(next.load(saved()));
}

// a restored session is watched the same way and a newer save takes over what is watched
void test_settle_watches_the_restored_session_and_then_the_newest_save() {
    FakeFlash flash(4);
    {
        Outbox box(flash, 0);
        auto ev = events(5);
        box.sessionEnded(session("b1-s1"), ev.data(), ev.size());
    }
    OfflineQueue q;
    FakeWall wall;
    SessionPublisher pub(q, wall, 2);
    Outbox box(flash, 0);
    box.attach(q);
    TEST_ASSERT_TRUE(box.load(saved()));
    TEST_ASSERT_EQUAL_STRING("b1-s1", box.watching());
    pub.restore(saved().ref, saved().profile, saved().mode, saved().startWall, saved().events, saved().count, 0);
    TEST_ASSERT_FALSE(box.settle(q));
    auto ev = events(3);
    box.sessionEnded(session("b2-s1"), ev.data(), ev.size());  // a newer session is saved before the old one leaves
    TEST_ASSERT_EQUAL_STRING("b2-s1", box.watching());
    while (q.size() > 0) {
        q.popFront();
    }
    TEST_ASSERT_TRUE(box.settle(q));  // b2-s1 was never queued in this test, so it counts as gone
    Outbox after(flash, 0);
    TEST_ASSERT_FALSE(after.load(saved()));
}

// older unsent events the publisher already left out are added to the lost count
void test_events_left_out_by_the_publisher_are_counted_as_lost() {
    FakeFlash flash(4);
    Outbox box(flash, 0);
    auto ev = events(1000);
    box.sessionEnded(session("b1-s1"), ev.data(), ev.size(), 3096);
    Outbox after(flash, 0);
    TEST_ASSERT_TRUE(after.load(saved()));
    TEST_ASSERT_EQUAL(1000, saved().count);
    TEST_ASSERT_EQUAL(3096, saved().lost);
}

// the reviewer's first case: a saved offline session pushed out of the queue by 4200 later events was never
// delivered, so its record stays for the next boot
void test_a_saved_session_pushed_out_by_later_events_is_restored_at_the_next_boot() {
    FakeFlash flash(4);
    FakeWall wall;
    wall.epoch = 1767225600;
    {
        OfflineQueue q;
        SessionPublisher pub(q, wall, 4);
        Outbox box(flash, 0);
        box.attach(q);
        pub.setEndListener(&box);
        uint32_t end = playOffline(pub, 40, 0);
        TEST_ASSERT_EQUAL_STRING("b4-s1", box.watching());
        QueueEntry other{};
        other.kind = Kind::Notes;
        strcpy(other.ref, "b4-other");
        other.startWall = 1767225600;
        StoredEvent ev[kBatchMax] = {};
        for (int pushed = 0; pushed < 4200; pushed += (int)kBatchMax) {  // another session's events, never ended
            q.push(other, ev, kBatchMax, end + 1000);
        }
        TEST_ASSERT_TRUE(q.droppedEvents() >= 40);  // the event room rule took b4-s1's notes first
        TEST_ASSERT_TRUE(q.hasSession("b4-s1"));     // its end message holds no events and is kept
        TEST_ASSERT_FALSE(box.settle(q));
        acknowledgeAll(q, "b4-s1");                  // the end message is delivered: the notes still are not
        TEST_ASSERT_FALSE(box.settle(q));
        TEST_ASSERT_EQUAL_STRING("", box.watching());
    }
    Outbox after(flash, 0);  // power came back
    TEST_ASSERT_TRUE(after.load(saved()));
    TEST_ASSERT_EQUAL_STRING("b4-s1", saved().ref);
    TEST_ASSERT_EQUAL(40, saved().count);
}

// the reviewer's second case: the session's last message is 24 hours and 1 ms old and expires unsent
void test_a_saved_session_that_expires_unsent_is_restored_at_the_next_boot() {
    FakeFlash flash(4);
    FakeWall wall;
    wall.epoch = 1767225600;
    {
        OfflineQueue q;
        SessionPublisher pub(q, wall, 4);
        Outbox box(flash, 0);
        box.attach(q);
        pub.setEndListener(&box);
        for (int i = 0; i < 20; i++) {
            pub.onNote(NoteEvent{(uint32_t)(i * 50), (uint8_t)(40 + i % 30), 80, 0, NoteSource::UsbMidi});
        }
        uint32_t end = 19 * 50 + SessionPublisher::kIdleGapMs + 1;
        pub.tick(end);  // no tick in between: the notes and the session message are both queued now
        TEST_ASSERT_EQUAL(2, (int)q.size());
        q.expire(end + OfflineQueue::kMaxAgeMs);
        TEST_ASSERT_EQUAL(2, (int)q.size());  // exactly 24 hours: both still there
        TEST_ASSERT_FALSE(box.settle(q));
        TEST_ASSERT_EQUAL_STRING("b4-s1", box.watching());
        q.expire(end + OfflineQueue::kMaxAgeMs + 1);
        TEST_ASSERT_FALSE(q.hasSession("b4-s1"));
        TEST_ASSERT_FALSE(box.settle(q));
    }
    Outbox after(flash, 0);
    TEST_ASSERT_TRUE(after.load(saved()));
    TEST_ASSERT_EQUAL_STRING("b4-s1", saved().ref);
}

// what the queue drops of an OLDER session says nothing about the saved one: it is still marked once delivered. A
// count of every drop would not tell the two apart and would send the session again for nothing
void test_drops_of_another_session_do_not_stop_the_saved_one_being_marked() {
    FakeFlash flash(4);
    FakeClock clock;
    FakeWall wall;
    wall.epoch = 1767225600;
    {
        OfflineQueue q;
        QueueEntry old{};
        old.kind = Kind::Session;
        strcpy(old.ref, "b3-s9");
        old.startWall = 1767225600;
        q.push(old, nullptr, 0, 0);  // an older session's end, queued first
        SessionPublisher pub(q, wall, 4);
        Outbox box(flash, 0);
        box.attach(q);
        pub.setEndListener(&box);
        playOffline(pub, 40, 1000);
        q.expire(OfflineQueue::kMaxAgeMs + 1);  // the older message expires, the saved session's do not
        TEST_ASSERT_EQUAL(1, (int)q.droppedMessages());
        TEST_ASSERT_TRUE(q.hasSession("b4-s1"));
        clock.now = OfflineQueue::kMaxAgeMs + 2;
        FakeMqtt mqtt;
        MqttLink link(clock, mqtt, q, wall, "hub-abc", 4);
        pumpFor(link, clock, 2000);
        TEST_ASSERT_FALSE(q.hasSession("b4-s1"));
        TEST_ASSERT_TRUE(box.settle(q));
    }
    Outbox after(flash, 0);
    TEST_ASSERT_FALSE(after.load(saved()));
}

// a save that fails leaves the earlier record the newest one (its magic is written last), so the earlier session is
// still watched and marked once it is delivered
void test_a_failed_save_keeps_watching_the_earlier_session_and_marks_it_when_delivered() {
    FakeFlash flash(4);
    FakeWall wall;
    wall.epoch = 1767225600;
    OfflineQueue q;
    SessionPublisher pub(q, wall, 4);
    Outbox box(flash, 0);
    box.attach(q);
    pub.setEndListener(&box);
    uint32_t end = playOffline(pub, 40, 0);
    TEST_ASSERT_EQUAL_STRING("b4-s1", box.watching());
    flash.cutAfter(0);  // the flash refuses the next save
    playOffline(pub, 10, end + 60000);
    flash.restorePower();
    TEST_ASSERT_EQUAL(1, (int)box.writes());
    TEST_ASSERT_EQUAL_STRING("b4-s1", box.watching());
    acknowledgeAll(q, "b4-s1");
    TEST_ASSERT_TRUE(box.settle(q));
    Outbox after(flash, 0);
    TEST_ASSERT_FALSE(after.load(saved()));  // b4-s1 is marked and b4-s2 was never saved
}

// a flash that writes the record's magic but reports the write as failed: the newest record is then the new
// session's, so the watch moves to it. The earlier session's delivery must not clear the new record's flag and the
// new session's delivery must
struct MagicLiesFlash : public FakeFlash {
    bool lie = false;
    explicit MagicLiesFlash(uint32_t sectors) : FakeFlash(sectors) {}
    bool program(uint32_t address, const void *in, size_t length) override {
        bool ok = FakeFlash::program(address, in, length);
        static const uint8_t magic[4] = {0x4D, 0x54, 0x4F, 0x58};  // "MTOX", the record's first word
        return lie && length == 4 && memcmp(in, magic, 4) == 0 ? false : ok;
    }
};

void test_a_save_reported_failed_that_wrote_its_record_is_watched_as_the_newest() {
    MagicLiesFlash flash(4);
    FakeWall wall;
    wall.epoch = 1767225600;
    OfflineQueue q;
    SessionPublisher pub(q, wall, 4);
    Outbox box(flash, 0);
    box.attach(q);
    pub.setEndListener(&box);
    uint32_t end = playOffline(pub, 40, 0);
    flash.lie = true;
    playOffline(pub, 10, end + 60000);
    flash.lie = false;
    TEST_ASSERT_EQUAL(1, (int)box.writes());  // reported as failed
    TEST_ASSERT_EQUAL_STRING("b4-s2", box.watching());
    acknowledgeAll(q, "b4-s1");
    TEST_ASSERT_FALSE(box.settle(q));  // b4-s2 is still queued
    {
        Outbox peek(flash, 0);
        TEST_ASSERT_TRUE(peek.load(saved()));
        TEST_ASSERT_EQUAL_STRING("b4-s2", saved().ref);
    }
    acknowledgeAll(q, "b4-s2");
    TEST_ASSERT_TRUE(box.settle(q));
    Outbox after(flash, 0);
    TEST_ASSERT_FALSE(after.load(saved()));
}

// the message the broker holds without a PUBACK yet: the last QoS 1 publish
static const FakeMqtt::Message *waitingForAck(const FakeMqtt &mqtt) {
    for (size_t i = mqtt.sent.size(); i > 0; i--) {
        if (mqtt.sent[i - 1].qos1) {
            return &mqtt.sent[i - 1];
        }
    }
    return nullptr;
}

// sent is not delivered: the flag waits for the PUBACK of the session's last message
void test_the_flag_waits_for_the_acknowledgement_of_the_last_message() {
    FakeFlash flash(4);
    FakeClock clock;
    FakeWall wall;
    wall.epoch = 1767225600;
    OfflineQueue q;
    SessionPublisher pub(q, wall, 4);
    Outbox box(flash, 0);
    box.attach(q);
    pub.setEndListener(&box);
    clock.now = playOffline(pub, 100, 0) + 1;  // four notes messages and the session message
    FakeMqtt mqtt;
    mqtt.dropAcks = true;  // the broker takes each message but its PUBACK waits for ackNow
    MqttLink link(clock, mqtt, q, wall, "hub-abc", 4);
    bool lastSent = false;
    for (int round = 0; round < 10 && !lastSent; round++) {
        pumpFor(link, clock, 200);
        const FakeMqtt::Message *m = waitingForAck(mqtt);
        TEST_ASSERT_NOT_NULL(m);
        lastSent = m->topic.find("/session") != std::string::npos;
        TEST_ASSERT_FALSE(box.settle(q));
        if (!lastSent) {
            mqtt.ackNow(m->id);
        }
    }
    TEST_ASSERT_TRUE(lastSent);
    pumpFor(link, clock, 5000);  // the broker has it, but no PUBACK yet
    TEST_ASSERT_TRUE(q.hasSession("b4-s1"));
    TEST_ASSERT_FALSE(box.settle(q));
    TEST_ASSERT_EQUAL_STRING("b4-s1", box.watching());
    mqtt.ackNow(waitingForAck(mqtt)->id);
    pumpFor(link, clock, 20);
    TEST_ASSERT_FALSE(q.hasSession("b4-s1"));
    TEST_ASSERT_TRUE(box.settle(q));
}

// the session's last message is handed to the broker and the queue then drops it (24 hours old here): the record
// waits for the PUBACK, which says whether the drop was a loss
static void dropTheLastMessageInFlight(OfflineQueue &q, Outbox &box, SessionPublisher &pub, FakeMqtt &mqtt, MqttLink &link, FakeClock &clock) {
    pub.setEndListener(&box);
    clock.now = playOffline(pub, 4, 0) + 1;  // one notes message and the session message
    mqtt.dropAcks = true;
    pumpFor(link, clock, 200);  // the status, then the notes message, which waits for its PUBACK
    mqtt.ackNow(waitingForAck(mqtt)->id);
    pumpFor(link, clock, 200);  // the session message goes and waits for its PUBACK
    TEST_ASSERT_TRUE(waitingForAck(mqtt)->topic.find("/session") != std::string::npos);
    q.expire(clock.now + OfflineQueue::kMaxAgeMs + 1000);
    TEST_ASSERT_FALSE(q.hasSession("b4-s1"));
    TEST_ASSERT_EQUAL(0, (int)q.droppedMessages());  // not counted yet: the broker may have it
    TEST_ASSERT_FALSE(box.settle(q));
    TEST_ASSERT_EQUAL_STRING("b4-s1", box.watching());
}

void test_a_message_dropped_in_flight_and_then_acknowledged_still_counts_as_delivered() {
    FakeFlash flash(4);
    FakeClock clock;
    FakeWall wall;
    wall.epoch = 1767225600;
    OfflineQueue q;
    SessionPublisher pub(q, wall, 4);
    Outbox box(flash, 0);
    box.attach(q);
    FakeMqtt mqtt;
    MqttLink link(clock, mqtt, q, wall, "hub-abc", 4);
    dropTheLastMessageInFlight(q, box, pub, mqtt, link, clock);
    mqtt.ackNow(waitingForAck(mqtt)->id);
    pumpFor(link, clock, 20);
    TEST_ASSERT_EQUAL(0, (int)q.droppedMessages());
    TEST_ASSERT_TRUE(box.settle(q));
}

void test_a_message_dropped_in_flight_whose_acknowledgement_never_comes_is_lost() {
    FakeFlash flash(4);
    FakeClock clock;
    FakeWall wall;
    wall.epoch = 1767225600;
    OfflineQueue q;
    SessionPublisher pub(q, wall, 4);
    Outbox box(flash, 0);
    box.attach(q);
    FakeMqtt mqtt;
    MqttLink link(clock, mqtt, q, wall, "hub-abc", 4);
    dropTheLastMessageInFlight(q, box, pub, mqtt, link, clock);
    pumpFor(link, clock, MqttLink::kAckTimeoutMs + 100);  // no PUBACK: the link gives up on it
    TEST_ASSERT_EQUAL(1, (int)q.droppedMessages());
    TEST_ASSERT_FALSE(box.settle(q));
    Outbox after(flash, 0);
    TEST_ASSERT_TRUE(after.load(saved()));
    TEST_ASSERT_EQUAL_STRING("b4-s1", saved().ref);
}

// the paced drain of a saved session cut short by a power cut: the record is not marked and comes back whole
void test_a_paced_drain_cut_by_a_power_cut_leaves_the_record_for_the_next_boot() {
    FakeFlash flash(4);
    FakeWall wall;
    wall.epoch = 1767225600;
    {
        FakeClock clock;
        OfflineQueue q;
        SessionPublisher pub(q, wall, 4);
        Outbox box(flash, 0);
        box.attach(q);
        pub.setEndListener(&box);
        clock.now = playOffline(pub, 900, 0) + 1;  // 900 events: about 30 messages, over 3 s at the pace
        FakeMqtt mqtt;
        MqttLink link(clock, mqtt, q, wall, "hub-abc", 4);
        for (int i = 0; i < 100; i++) {  // one second of the network task
            link.pump();
            clock.advance(10);
            TEST_ASSERT_FALSE(box.settle(q));
        }
        TEST_ASSERT_TRUE(q.hasSession("b4-s1"));
        TEST_ASSERT_TRUE(mqtt.sent.size() >= 5);
    }  // the power is cut here
    Outbox after(flash, 0);
    TEST_ASSERT_TRUE(after.load(saved()));
    TEST_ASSERT_EQUAL_STRING("b4-s1", saved().ref);
    TEST_ASSERT_EQUAL(900, saved().count);
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_a_session_survives_a_restart_until_it_is_delivered);
    RUN_TEST(test_only_the_last_session_is_kept_and_a_new_one_goes_to_the_other_slot);
    RUN_TEST(test_the_thousand_event_cap_keeps_the_newest_and_counts_the_rest);
    RUN_TEST(test_an_undated_session_is_not_saved);
    RUN_TEST(test_power_cut_at_every_step_keeps_a_whole_record);
    RUN_TEST(test_flash_writes_per_ordinary_day);
    RUN_TEST(test_saves_are_rate_limited_so_a_fast_sender_cannot_wear_the_flash_out);
    RUN_TEST(test_hostile_flash_never_loads_a_bad_record);
    RUN_TEST(test_restored_session_is_delivered_with_a_new_boot_and_the_saved_date);
    RUN_TEST(test_a_session_saved_and_delivered_in_the_same_run_is_not_queued_again);
    RUN_TEST(test_settle_watches_the_restored_session_and_then_the_newest_save);
    RUN_TEST(test_events_left_out_by_the_publisher_are_counted_as_lost);
    RUN_TEST(test_a_saved_session_pushed_out_by_later_events_is_restored_at_the_next_boot);
    RUN_TEST(test_a_saved_session_that_expires_unsent_is_restored_at_the_next_boot);
    RUN_TEST(test_drops_of_another_session_do_not_stop_the_saved_one_being_marked);
    RUN_TEST(test_a_failed_save_keeps_watching_the_earlier_session_and_marks_it_when_delivered);
    RUN_TEST(test_a_save_reported_failed_that_wrote_its_record_is_watched_as_the_newest);
    RUN_TEST(test_the_flag_waits_for_the_acknowledgement_of_the_last_message);
    RUN_TEST(test_a_paced_drain_cut_by_a_power_cut_leaves_the_record_for_the_next_boot);
    RUN_TEST(test_a_message_dropped_in_flight_and_then_acknowledged_still_counts_as_delivered);
    RUN_TEST(test_a_message_dropped_in_flight_whose_acknowledgement_never_comes_is_lost);
    return UNITY_END();
}
