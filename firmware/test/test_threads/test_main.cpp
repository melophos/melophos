// the main loop and the network task share the offline queue and the status. This drives them from two
// threads. Run under ThreadSanitizer: pio test -e native-tsan -f test_threads
#include <string.h>

#include <atomic>
#include <mutex>
#include <thread>

#include <unity.h>

#include "../support/fakes.h"
#include "buzzer.h"
#include "clockguard.h"

using namespace melophos;

void setUp() {}
void tearDown() {}

class MutexLock : public Lock {
   public:
    void lock() override { m_.lock(); }
    void unlock() override { m_.unlock(); }

   private:
    std::mutex m_;
};

class AtomicClock : public Clock {
   public:
    std::atomic<uint32_t> now{0};
    uint32_t nowMs() const override { return now.load(); }
};

void test_the_queue_and_the_status_survive_two_threads() {
    AtomicClock clock;
    MutexLock queueLock, statusLock;
    OfflineQueue queue;
    queue.setLock(&queueLock);
    FakeWall wall;
    wall.epoch = 1767225600;
    FakeMqtt mqtt;
    MqttLink link(clock, mqtt, queue, wall, "hub-a1b2c3d4e5f6", 1);
    link.setStatusLock(&statusLock);
    SessionPublisher pub(queue, wall, 1);
    std::atomic<bool> stop{false};

    // the network task: pumps the link and reads the status
    std::thread network([&] {
        while (!stop.load()) {
            link.pump();
            QueueEntry e;
            StoredEvent ev[kBatchMax];
            queue.frontWithEvents(e, ev, kBatchMax);
            // every counter the status and the outbox read, while the main loop pushes and drops
            (void)queue.size();
            (void)queue.events();
            (void)queue.droppedEvents();
            (void)queue.droppedMessages();
            (void)queue.hasSession("b1-s1");
        }
    });
    // the main loop: notes in, status out, time moving, sessions ending so the queue fills and drops
    for (int i = 0; i < 20000; i++) {
        clock.now.fetch_add(7);
        pub.onNote(NoteEvent{clock.now.load(), (uint8_t)(40 + i % 40), 80, 0, NoteSource::UsbMidi});
        pub.tick(clock.now.load());
        if (i % 50 == 0) {
            (void)queue.droppedEvents();  // the main loop builds the status from the same counters
            (void)queue.size();
            link.setStatus(StatusInfo{"0.1.0", "piano-88", true, false, true, false, (uint32_t)i});
        }
        if (i % 3000 == 0) {
            clock.now.fetch_add(SessionPublisher::kIdleGapMs + 1);  // a session ends: more messages queued
        }
    }
    stop.store(true);
    network.join();
    TEST_ASSERT_TRUE(queue.size() <= OfflineQueue::kMaxMessages);
    TEST_ASSERT_TRUE(queue.events() <= OfflineQueue::kMaxEvents);
    TEST_ASSERT_TRUE(mqtt.sent.size() > 0);
}

// the buzzer pin is reached from the loop task and from the timer task that ends a sound. Through SerialisedOutput
// the two cannot overlap: under ThreadSanitizer this finds any unguarded state
void test_the_buzzer_output_is_safe_from_the_loop_and_the_timer_task() {
    struct Pin : public BuzzerOutput {
        int level = 0;  // plain int: only safe if every call is serialised
        long changes = 0;
        void tone(uint16_t, uint8_t, uint16_t) override {
            level = 1;
            changes++;
        }
        void silence() override {
            level = 0;
            changes++;
        }
    } pin;
    MutexLock lock;
    SerialisedOutput out(pin, lock);
    AtomicClock clock;
    Buzzer buzzer(out, clock, false);
    buzzer.setSoundOn(true);
    std::atomic<bool> stop{false};
    std::thread timer([&] {  // the esp_timer task: ends sounds and asks nothing else
        while (!stop.load()) {
            out.silence();
        }
    });
    for (int i = 0; i < 20000; i++) {
        clock.now += 7;
        buzzer.request(1000, 100, 100);
        buzzer.tick();
        if (i % 50 == 0) buzzer.stop();
    }
    stop = true;
    timer.join();
    TEST_ASSERT_TRUE(pin.changes > 0);
}

// the counters the status and the outbox read (size, events, the drop counts) against pushes and drops from the
// other thread. Every push here goes past the limits, so each one drops and writes every counter
void test_the_queue_counters_are_read_under_the_lock() {
    MutexLock lock;
    OfflineQueue queue;
    queue.setLock(&lock);
    std::atomic<bool> stop{false};
    std::thread reader([&] {
        size_t seen = 0;
        while (!stop.load()) {
            seen += queue.size() + queue.events() + queue.droppedEvents() + queue.droppedMessages();
            seen += queue.hasSession("b1-s1") ? 1 : 0;
        }
        (void)seen;
    });
    StoredEvent ev[kBatchMax] = {};
    QueueEntry e{};
    e.kind = Kind::Notes;
    e.seq = 1;  // stamped, so every push is a message of its own
    strcpy(e.ref, "b1-s1");
    for (uint32_t i = 0; i < 20000; i++) {
        queue.push(e, ev, kBatchMax, i);
        queue.addDroppedEvents(1);
    }
    stop.store(true);
    reader.join();
    TEST_ASSERT_TRUE(queue.droppedMessages() > 0);
}

// the wall clock is read by the main loop (dating sessions) and the network task (status, certificate dates) while
// the millisecond counter runs, here across its wrap. Every reader sees time only go forward and none is lost
void test_the_wall_clock_is_read_from_two_threads_across_the_counter_wrap() {
    AtomicClock clock;
    clock.now = 0xFFFFFFFFu - 5000;
    MutexLock lock;
    const int64_t kBuild = 1767225600;
    ClockGuard guard(clock, kBuild, &lock);
    guard.offer(kBuild + 60);
    TEST_ASSERT_EQUAL(kBuild + 60, guard.epochSeconds());
    std::atomic<bool> stop{false};
    std::atomic<int> backwards{0};
    std::thread reader([&] {
        int64_t last = 0;
        while (!stop.load()) {
            int64_t t = guard.datingSeconds();
            backwards += t < last ? 1 : 0;
            last = t;
        }
    });
    int64_t last = 0;
    for (int i = 0; i < 20000; i++) {  // 140 s in 7 ms steps, through the wrap 5 s in
        clock.now += 7;
        int64_t t = guard.epochSeconds();
        backwards += t < last ? 1 : 0;
        last = t;
    }
    stop = true;
    reader.join();
    TEST_ASSERT_EQUAL(0, backwards.load());
    TEST_ASSERT_EQUAL(kBuild + 60 + 140, guard.epochSeconds());
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_the_queue_and_the_status_survive_two_threads);
    RUN_TEST(test_the_queue_counters_are_read_under_the_lock);
    RUN_TEST(test_the_buzzer_output_is_safe_from_the_loop_and_the_timer_task);
    RUN_TEST(test_the_wall_clock_is_read_from_two_threads_across_the_counter_wrap);
    return UNITY_END();
}
