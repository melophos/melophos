#include <stdio.h>
#include <string.h>
#include <unity.h>

#include <string>
#include <vector>

#include "../support/fakes.h"
#include "console.h"
#include "profilestore.h"

using namespace melophos;

void setUp() {}
void tearDown() {}

// records every line and every board call, so a test can check what the console asked for and said
class FakeBoard : public ConsoleBoard {
   public:
    std::vector<std::string> lines;
    std::vector<std::string> calls;
    bool eraseWorks = true;
    bool auxStores = true;
    // when set, factory-reset erases the profile flash from this sector up, as lib/factoryreset does. A first sector
    // above 0 stands for an erase that failed part way: the sectors below it keep what they held
    FakeFlash *profileFlash = nullptr;
    uint32_t eraseFrom = 0;
    uint32_t eraseTo = 0xFFFFFFFFu;  // the first sector it does not reach
    void println(const char *text) override { lines.push_back(text); }
    void provision(const char *args, size_t length, char *reply, size_t cap) override {
        calls.push_back("provision " + std::string(args, length));
        snprintf(reply, cap, "{\"ok\":true}");
    }
    bool factoryReset() override {
        calls.push_back("factory-reset");
        for (uint32_t sector = eraseFrom; profileFlash && sector < profileFlash->sectorCount() && sector < eraseTo;
             sector++) {
            profileFlash->erase(sector);
        }
        return eraseWorks;
    }
    void audio(bool on, char *reply, size_t cap) override {
        calls.push_back(on ? "audio on" : "audio off");
        snprintf(reply, cap, "{\"ok\":%s}", on ? "false" : "true");
    }
    bool bleStarted = true;  // false: Bluetooth did not start, so pairing cannot open
    bool blePair() override {
        calls.push_back("ble pair");
        return bleStarted;
    }
    void bleAccept() override { calls.push_back("ble accept"); }
    const char *sound(bool on) override {
        calls.push_back(on ? "sound on" : "sound off");
        return on ? "sound: on" : "sound: off";
    }
    bool setAuxLength(uint16_t length, const char **why) override {
        calls.push_back("aux " + std::to_string(length));
        if (!auxStores) {
            *why = "aux: the setting could not be stored";
        }
        return auxStores;
    }
    void clearStale() override { calls.push_back("queue clear-stale"); }
    void unclaim() override { calls.push_back("unclaim"); }
    const char *update() override {
        calls.push_back("update");
        return "updates are off in this build";
    }
    std::string last() const { return lines.empty() ? "" : lines.back(); }
};

struct Rig {
    FakeClock clock;
    FakeFlash flash;
    ProfileStore store{flash};
    NoteBus bus;
    FakeLedSink sink;
    PracticeHub hub{clock, sink, bus, 180};
    FakeBoard board;
    Console console{board, store, hub, clock};
    Rig() { store.begin(); }
    void line(const char *text) { console.handleLine(text, strlen(text)); }
    void typed(const char *text) {
        for (const char *c = text; *c; c++) {
            console.feed(*c);
        }
    }
    void bytes(const std::string &text) {
        for (char c : text) {
            console.feed(c);
        }
    }
};

static const char *kKeys =
    "profile put {\"id\":\"keys\",\"name\":\"Keys\",\"type\":\"keyboard\",\"notes\":{\"lowest\":36,\"highest\":96},"
    "\"geometry\":{\"white_key_mm\":23.5},\"leds\":{\"layout\":\"per-key\"}}";
static const char *kGuitar =
    "profile put {\"id\":\"guitar\",\"name\":\"Guitar\",\"type\":\"fretboard\",\"strings\":[40,45,50,55,59,64],"
    "\"frets\":22,\"leds\":{\"layout\":\"grid\",\"serpentine\":true}}";

// every command main.cpp answered keeps its text and reaches the same board action
void test_the_board_commands_keep_their_replies() {
    Rig r;
    r.line("provision wifi home secret");
    TEST_ASSERT_EQUAL_STRING("provision wifi home secret", r.board.calls.back().c_str());
    TEST_ASSERT_EQUAL_STRING("{\"ok\":true}", r.board.last().c_str());
    r.line("factory-reset");
    TEST_ASSERT_EQUAL_STRING("factory reset done: restart the hub", r.board.last().c_str());
    r.board.eraseWorks = false;
    r.line("factory-reset");
    TEST_ASSERT_EQUAL_STRING("factory reset: some flash could not be erased, restart the hub and try again", r.board.last().c_str());
    r.line("audio on");
    TEST_ASSERT_EQUAL_STRING("audio on", r.board.calls.back().c_str());
    TEST_ASSERT_EQUAL_STRING("{\"ok\":false}", r.board.last().c_str());
    r.line("audio off");
    TEST_ASSERT_EQUAL_STRING("audio off", r.board.calls.back().c_str());
    r.line("ble pair");
    TEST_ASSERT_EQUAL_STRING("ble: pairing is open for two minutes", r.board.last().c_str());
    r.line("sound on");
    TEST_ASSERT_EQUAL_STRING("sound: on", r.board.last().c_str());
    r.line("sound off");
    TEST_ASSERT_EQUAL_STRING("sound off", r.board.calls.back().c_str());
    r.line("aux length 60");
    TEST_ASSERT_EQUAL_STRING("aux 60", r.board.calls.back().c_str());
    TEST_ASSERT_EQUAL_STRING("aux: saved. Restart the hub for the new length to be used", r.board.last().c_str());
    r.board.auxStores = false;
    r.line("aux length 61");
    TEST_ASSERT_EQUAL_STRING("aux: the setting could not be stored", r.board.last().c_str());
    size_t calls = r.board.calls.size();
    r.line("aux length 6x");
    r.line("aux length 99999");
    TEST_ASSERT_EQUAL(calls, r.board.calls.size());  // refused before the board is asked
    TEST_ASSERT_NOT_NULL(strstr(r.board.last().c_str(), "aux: the length must be a whole number"));
    r.line("ble accept");
    r.line("queue clear-stale");
    r.line("unclaim");
    TEST_ASSERT_EQUAL_STRING("unclaim", r.board.calls.back().c_str());
    r.line("update");
    TEST_ASSERT_EQUAL_STRING("update: updates are off in this build", r.board.last().c_str());
    // a line the console does not know is ignored, as before
    size_t lines = r.board.lines.size();
    r.line("hello");
    r.line("profile");
    TEST_ASSERT_EQUAL(lines, r.board.lines.size());
}

void test_lines_are_cut_at_either_ending_and_an_overlong_line_is_dropped_whole() {
    Rig r;
    r.typed("ble pair\r\nupdate\n");
    TEST_ASSERT_EQUAL(2, r.board.lines.size());
    std::string longLine(Console::kLineMax, 'x');
    r.typed(("provision " + longLine + "\n").c_str());
    TEST_ASSERT_EQUAL(2, r.board.lines.size());
    r.typed("ble pair\n");  // the next line is read normally
    TEST_ASSERT_EQUAL(3, r.board.lines.size());
    // the longest line that fits is still read
    std::string fits = "provision " + std::string(Console::kLineMax - 1 - 10, 'y');
    r.typed((fits + "\n").c_str());
    TEST_ASSERT_EQUAL(4, r.board.lines.size());
    // one byte more and it is dropped
    std::string over = "provision " + std::string(Console::kLineMax - 10, 'y');
    r.typed((over + "\n").c_str());
    TEST_ASSERT_EQUAL(4, r.board.lines.size());
}

void test_profile_commands_reply_in_json_and_a_switch_reloads_the_keys() {
    Rig r;
    r.line(kKeys);
    TEST_ASSERT_EQUAL_STRING("{\"ok\":true,\"id\":\"keys\"}", r.board.last().c_str());
    r.line("profile switch keys");
    TEST_ASSERT_EQUAL_STRING("{\"ok\":true,\"active\":\"keys\"}", r.board.last().c_str());
    // the hub now maps notes with the 61 key profile: 36 is the first LED
    NoteEvent e{r.clock.now, 36, 90, 0, NoteSource::UsbMidi};
    r.bus.push(e);
    r.hub.step();
    TEST_ASSERT_TRUE(r.sink.last[0].r > 0);
}

// a fretboard is stored but never made active: the keys cannot show it and must not go dark without a word
void test_a_fretboard_is_refused_as_the_active_profile_with_a_message() {
    Rig r;
    r.line(kGuitar);
    TEST_ASSERT_EQUAL_STRING("{\"ok\":true,\"id\":\"guitar\"}", r.board.last().c_str());
    r.line("profile switch guitar");
    TEST_ASSERT_NOT_NULL(strstr(r.board.last().c_str(), "\"ok\":false"));
    TEST_ASSERT_NOT_NULL(strstr(r.board.last().c_str(), "cannot light a fret bar yet"));
    char id[40] = "";
    TEST_ASSERT_FALSE(r.store.activeId(id, sizeof id));
    // a fretboard already active from an older build: the keys fall back to piano-88 and the console says so
    r.store.setActive("guitar");
    r.console.applyActiveProfile();
    TEST_ASSERT_NOT_NULL(strstr(r.board.last().c_str(), "guitar is a fretboard"));
    NoteEvent e{r.clock.now, 21, 90, 0, NoteSource::UsbMidi};  // A0 is LED 0 of piano-88
    r.bus.push(e);
    r.hub.step();
    TEST_ASSERT_TRUE(r.sink.last[0].r > 0);
}

void test_tempo_window_and_count_in_are_bounded_and_used_at_the_next_start() {
    Rig r;
    r.line("practice tempo 120");
    TEST_ASSERT_EQUAL_STRING("practice: tempo 120 beats a minute, used from the next start", r.board.last().c_str());
    r.line("practice window 150");
    TEST_ASSERT_EQUAL_STRING("practice: timing window 150 ms, used from the next start", r.board.last().c_str());
    r.line("practice count-in 1");
    TEST_ASSERT_EQUAL_STRING("practice: count-in 1 beat, used from the next start", r.board.last().c_str());
    r.line("practice count-in 0");
    TEST_ASSERT_EQUAL_STRING("practice: count-in 0 beats, used from the next start", r.board.last().c_str());
    const char *bad[] = {"practice tempo 29", "practice tempo 241", "practice tempo", "practice tempo 1e2",
                         "practice tempo -80", "practice window 49", "practice window 501", "practice count-in 9",
                         "practice count-in x"};
    for (const char *b : bad) {
        r.line(b);
        TEST_ASSERT_NOT_NULL_MESSAGE(strstr(r.board.last().c_str(), "must be a whole number"), b);
    }
    TEST_ASSERT_EQUAL(120, r.console.settings().bpm);
    TEST_ASSERT_EQUAL(150, r.console.settings().windowMs);
    TEST_ASSERT_EQUAL(0, r.console.settings().countInBeats);
    r.clock.now = 1000;
    r.line("practice rhythm");
    TEST_ASSERT_TRUE(r.hub.engine().mode() == Mode::Rhythm);
    TEST_ASSERT_TRUE(r.hub.engine().phase() == Phase::Running);  // no count-in
    // at 120 bpm the second step of the scale (tick 4) is due 500 ms after the start
    r.hub.engine().onNote(NoteEvent{1000, 60, 90, 0, NoteSource::UsbMidi});
    r.hub.engine().onNote(NoteEvent{1500, 62, 90, 0, NoteSource::UsbMidi});
    TEST_ASSERT_EQUAL(2, r.hub.engine().score().hits);
}

void test_the_practice_commands_keep_their_replies() {
    Rig r;
    r.line("practice dance");
    TEST_ASSERT_EQUAL_STRING("practice: use melody, rhythm, listen, off, calm on or calm off", r.board.last().c_str());
    r.line("practice melody");
    TEST_ASSERT_TRUE(r.hub.engine().mode() == Mode::Melody);
    r.line("practice calm on");
    TEST_ASSERT_TRUE(r.hub.engine().reducedMotion());
    r.line("practice calm off");
    TEST_ASSERT_FALSE(r.hub.engine().reducedMotion());
    r.line("practice off");
    TEST_ASSERT_TRUE(r.hub.engine().mode() == Mode::Off);
}

void test_a_lesson_is_loaded_step_by_step_and_checked() {
    Rig r;
    r.line("lesson status");
    TEST_ASSERT_EQUAL_STRING("lesson: none loaded, practice uses the built-in scale", r.board.last().c_str());
    r.line("lesson add 0 48L,60");
    TEST_ASSERT_EQUAL_STRING("lesson: 1 step loaded", r.board.last().c_str());
    r.line("lesson status");
    TEST_ASSERT_EQUAL_STRING("lesson: 1 step loaded", r.board.last().c_str());
    r.line("lesson add 4 62");
    TEST_ASSERT_EQUAL_STRING("lesson: 2 steps loaded", r.board.last().c_str());
    TEST_ASSERT_EQUAL(2, r.console.lessonSteps());
    const char *bad[] = {"lesson add 4 64",        "lesson add 2 64",         "lesson add 8 128",
                         "lesson add 8 60,62,64,65,67", "lesson add 8",      "lesson add 70000 60",
                         "lesson add x 60",        "lesson add 8 60,,62",     "lesson add 8 60X",
                         "lesson add 8 ",          "lesson add -1 60",        "lesson add 8 1234",
                         "lesson add 8 60,60",     "lesson add 8 60,62,60L",  "lesson add 12345678 60"};
    for (const char *b : bad) {
        r.line(b);
        TEST_ASSERT_EQUAL_MESSAGE(2, r.console.lessonSteps(), b);
        TEST_ASSERT_NOT_NULL_MESSAGE(strstr(r.board.last().c_str(), "lesson: "), b);
    }
    r.line("lesson add 8 64");
    TEST_ASSERT_EQUAL(3, r.console.lessonSteps());
    // the loaded lesson is the one practised: two notes, the first for the left hand
    r.line("practice melody");
    CueList cues;
    r.hub.engine().collect(0, cues);
    bool left48 = false, right60 = false;
    for (size_t i = 0; i < cues.count; i++) {
        if (cues.cue[i].role == LightRole::Guide) {
            left48 = left48 || (cues.cue[i].note == 48 && cues.cue[i].left);
            right60 = right60 || (cues.cue[i].note == 60 && !cues.cue[i].left);
        }
    }
    TEST_ASSERT_TRUE(left48 && right60);
    // the steps cannot change under a running session
    r.line("lesson clear");
    TEST_ASSERT_EQUAL_STRING("lesson: stop the session first with `practice off`", r.board.last().c_str());
    TEST_ASSERT_EQUAL(3, r.console.lessonSteps());
    r.line("practice off");
    r.line("lesson clear");
    TEST_ASSERT_EQUAL(0, r.console.lessonSteps());
    r.line("lesson");
    r.line("lesson sing");
    TEST_ASSERT_NOT_NULL(strstr(r.board.last().c_str(), "lesson: use lesson clear"));
}

void test_a_lesson_of_512_steps_fits_and_the_next_is_refused() {
    Rig r;
    char cmd[40];
    for (int i = 0; i < 512; i++) {
        snprintf(cmd, sizeof cmd, "lesson add %d 60", i);
        r.line(cmd);
    }
    TEST_ASSERT_EQUAL(512, r.console.lessonSteps());
    r.line("lesson add 600 60");
    TEST_ASSERT_EQUAL_STRING("lesson: the lesson is full (512 steps)", r.board.last().c_str());
    r.line("practice listen");
    TEST_ASSERT_TRUE(r.hub.engine().mode() == Mode::Listen);
}

void test_the_score_is_said_once_when_a_lesson_ends() {
    Rig r;
    r.line("lesson add 0 60");
    r.line("lesson add 4 62");
    r.line("practice melody");
    size_t lines = r.board.lines.size();
    r.console.poll();
    TEST_ASSERT_EQUAL(lines, r.board.lines.size());  // nothing until it ends
    r.hub.engine().onNote(NoteEvent{10, 61, 90, 0, NoteSource::UsbMidi});  // wrong
    r.hub.engine().onNote(NoteEvent{20, 60, 90, 0, NoteSource::UsbMidi});
    r.hub.engine().onNote(NoteEvent{30, 62, 90, 0, NoteSource::UsbMidi});
    r.console.poll();
    TEST_ASSERT_EQUAL_STRING("practice: lesson finished: 2 notes right, 1 wrong", r.board.last().c_str());
    r.console.poll();
    TEST_ASSERT_EQUAL(lines + 1, r.board.lines.size());  // once
    // a refused start after it gets its own reply and nothing more: the score is not said again
    r.line("practice dance");
    TEST_ASSERT_EQUAL_STRING("practice: use melody, rhythm, listen, off, calm on or calm off", r.board.last().c_str());
    size_t afterRefusal = r.board.lines.size();
    r.console.poll();
    TEST_ASSERT_EQUAL(afterRefusal, r.board.lines.size());
    // rhythm with every timing field
    r.line("practice count-in 0");
    r.line("practice tempo 60");
    r.clock.now = 0;
    r.line("practice rhythm");
    r.hub.engine().onNote(NoteEvent{0, 60, 90, 0, NoteSource::UsbMidi});  // step 0 at 0 ms
    r.hub.engine().tick(2000);                                              // step 1 at 1000 ms is missed
    r.console.poll();
    TEST_ASSERT_EQUAL_STRING("practice: lesson finished: 1 on time, 0 early, 0 late, 1 missed, 0 wrong", r.board.last().c_str());
    // stopping early says nothing
    r.line("practice melody");
    r.line("practice off");
    lines = r.board.lines.size();
    r.console.poll();
    TEST_ASSERT_EQUAL(lines, r.board.lines.size());
}

// a duplicate note in a step is refused with the words for a step. A tick of 8 or more digits gets the tick's range,
// as a shorter bad tick does
void test_a_step_with_a_note_twice_and_a_long_tick_are_refused_in_words() {
    Rig r;
    r.line("lesson add 8 60,60");
    TEST_ASSERT_EQUAL_STRING("lesson: a step holds 1 to 4 different notes from 0 to 127 separated by commas, with L after a left-hand note",
                             r.board.last().c_str());
    r.line("lesson add 8 60L,60");
    TEST_ASSERT_EQUAL(0, r.console.lessonSteps());
    const char *ticks[] = {"lesson add 12345678 60", "lesson add 99999999999999999999 60", "lesson add 70000 60"};
    for (const char *t : ticks) {
        r.line(t);
        TEST_ASSERT_EQUAL_STRING_MESSAGE("lesson: the tick must be a whole number from 0 to 65535 (sixteenth notes from the start)",
                                         r.board.last().c_str(), t);
    }
    TEST_ASSERT_EQUAL(0, r.console.lessonSteps());
    r.line("lesson add 8 60,61");
    TEST_ASSERT_EQUAL(1, r.console.lessonSteps());
    // leading zeros say nothing about the size: 00000012 is tick 12 and twenty zeros are tick 0
    r.line("lesson add 00000012 62");
    TEST_ASSERT_EQUAL_STRING("lesson: 2 steps loaded", r.board.last().c_str());
    r.line("lesson add 65535 64");
    TEST_ASSERT_EQUAL_STRING("lesson: 3 steps loaded", r.board.last().c_str());
    r.line("lesson clear");
    r.line("lesson add 00000000000000000000 60");
    TEST_ASSERT_EQUAL_STRING("lesson: 1 step loaded", r.board.last().c_str());
    const char *bad[] = {"lesson add 65536 62", "lesson add 0000065536 62", "lesson add 1x 62", "lesson add  62"};
    for (const char *t : bad) {
        r.line(t);
        TEST_ASSERT_EQUAL_STRING_MESSAGE("lesson: the tick must be a whole number from 0 to 65535 (sixteenth notes from the start)",
                                         r.board.last().c_str(), t);
    }
    TEST_ASSERT_EQUAL(1, r.console.lessonSteps());
}

// starting another mode while a lesson runs stops that lesson, which is never scored: the console says so
void test_starting_a_mode_mid_session_says_the_earlier_lesson_was_stopped() {
    Rig r;
    r.line("practice melody");
    r.line("practice rhythm");
    TEST_ASSERT_TRUE(r.hub.engine().mode() == Mode::Rhythm);
    TEST_ASSERT_EQUAL_STRING("practice: the earlier lesson was stopped", r.board.last().c_str());
    size_t lines = r.board.lines.size();
    r.line("practice listen");  // the rhythm lesson was still in its count-in
    TEST_ASSERT_EQUAL(lines + 1, r.board.lines.size());
    TEST_ASSERT_EQUAL_STRING("practice: the earlier lesson was stopped", r.board.last().c_str());
    // the lesson cannot change during a count-in either
    r.line("practice rhythm");
    TEST_ASSERT_TRUE(r.hub.engine().phase() == Phase::CountIn);
    r.line("lesson clear");
    TEST_ASSERT_EQUAL_STRING("lesson: stop the session first with `practice off`", r.board.last().c_str());
    // nothing running: nothing to say
    r.line("practice off");
    lines = r.board.lines.size();
    r.line("practice melody");
    TEST_ASSERT_EQUAL(lines, r.board.lines.size());
    // a finished lesson is not a running one
    r.line("practice off");
    r.line("lesson add 0 60");
    r.line("practice melody");
    r.hub.engine().onNote(NoteEvent{10, 60, 90, 0, NoteSource::UsbMidi});
    r.console.poll();
    TEST_ASSERT_EQUAL_STRING("practice: lesson finished: 1 note right, 0 wrong", r.board.last().c_str());
    lines = r.board.lines.size();
    r.line("practice melody");
    TEST_ASSERT_EQUAL(lines, r.board.lines.size());
    // a refused mode leaves the lesson running and says nothing about stopping it
    r.line("practice dance");
    TEST_ASSERT_EQUAL_STRING("practice: use melody, rhythm, listen, off, calm on or calm off", r.board.last().c_str());
    TEST_ASSERT_TRUE(r.hub.engine().mode() == Mode::Melody);
}

static const char *kNulDropped = "serial: a line holding a NUL byte was dropped";

// a line holding a NUL byte is dropped whole: strcmp stops at the NUL, so "factory-reset\0x" used to run factory-reset.
// The console says so in one line each time
void test_a_line_with_a_nul_byte_is_dropped_whole() {
    Rig r;
    r.bytes(std::string("factory-reset\0x\n", 16));
    r.bytes(std::string("ble pair\0\n", 10));
    r.bytes(std::string("\0update\r", 8));
    TEST_ASSERT_EQUAL(0, r.board.calls.size());
    TEST_ASSERT_EQUAL(3, r.board.lines.size());
    for (const std::string &line : r.board.lines) {
        TEST_ASSERT_EQUAL_STRING(kNulDropped, line.c_str());
    }
    r.typed("ble pair\n");  // the next line is read normally
    TEST_ASSERT_EQUAL(1, r.board.calls.size());
    TEST_ASSERT_EQUAL_STRING("ble pair", r.board.calls.back().c_str());
}

// telnet ends a line with CR NUL. The NUL straight after a CR is swallowed, so every command is answered
void test_cr_nul_line_endings_run_every_command() {
    Rig r;
    r.bytes(std::string("update\r\0ble pair\r\0", 18));
    TEST_ASSERT_EQUAL(2, r.board.calls.size());
    TEST_ASSERT_EQUAL_STRING("update", r.board.calls[0].c_str());
    TEST_ASSERT_EQUAL_STRING("ble pair", r.board.calls[1].c_str());
    TEST_ASSERT_EQUAL(2, r.board.lines.size());  // the two replies and no word of a dropped line
    TEST_ASSERT_EQUAL_STRING("update: updates are off in this build", r.board.lines[0].c_str());
    TEST_ASSERT_EQUAL_STRING("ble: pairing is open for two minutes", r.board.lines[1].c_str());
}

// a NUL anywhere else drops its whole line and never runs it. The console says so, so a stray NUL from a glitch on
// the wire cannot eat a command without a word. Only one NUL after a CR is swallowed
void test_a_nul_mid_line_or_a_line_of_nuls_is_dropped_and_reported() {
    Rig r;
    r.bytes(std::string("ble\0 pair\n", 10));
    TEST_ASSERT_EQUAL(0, r.board.calls.size());
    TEST_ASSERT_EQUAL(1, r.board.lines.size());
    TEST_ASSERT_EQUAL_STRING(kNulDropped, r.board.last().c_str());
    r.bytes(std::string("\0\0\0\n", 4));
    TEST_ASSERT_EQUAL(2, r.board.lines.size());
    TEST_ASSERT_EQUAL_STRING(kNulDropped, r.board.last().c_str());
    r.bytes(std::string("\0ble pair\n", 10));  // a stray NUL before a command
    r.bytes(std::string("update\r\0\0ble pair\n", 18));  // a second NUL after the CR
    TEST_ASSERT_EQUAL(1, r.board.calls.size());
    TEST_ASSERT_EQUAL_STRING("update", r.board.calls[0].c_str());
    TEST_ASSERT_EQUAL(5, r.board.lines.size());
    TEST_ASSERT_EQUAL_STRING(kNulDropped, r.board.last().c_str());
    r.typed("ble pair\n");  // the next line is read normally
    TEST_ASSERT_EQUAL(2, r.board.calls.size());
    TEST_ASSERT_EQUAL(6, r.board.lines.size());
    TEST_ASSERT_EQUAL_STRING("ble: pairing is open for two minutes", r.board.last().c_str());
}

// `ble pair` says pairing is open only when Bluetooth started. The first reply is a literal the Studio's tests look for
void test_ble_pair_says_whether_pairing_opened() {
    Rig r;
    r.line("ble pair");
    TEST_ASSERT_EQUAL_STRING("ble: pairing is open for two minutes", r.board.last().c_str());
    r.board.bleStarted = false;
    r.line("ble pair");
    TEST_ASSERT_EQUAL_STRING("ble: Bluetooth did not start, so pairing cannot open", r.board.last().c_str());
    TEST_ASSERT_EQUAL(2, r.board.calls.size());
    TEST_ASSERT_EQUAL(2, r.board.lines.size());
}

// a factory reset erases the profiles partition, the active pointer with it. The store is read again at once, so the
// status, the list and the keys follow it. A put and a switch straight after it are really written
void test_a_factory_reset_reloads_the_profiles_so_a_put_and_switch_after_it_are_written() {
    Rig r;
    r.board.profileFlash = &r.flash;
    r.line(kKeys);
    r.line("profile switch keys");
    char id[40] = "";
    TEST_ASSERT_TRUE(r.store.activeId(id, sizeof id));
    r.line("factory-reset");
    TEST_ASSERT_EQUAL_STRING("factory reset done: restart the hub", r.board.last().c_str());
    TEST_ASSERT_FALSE(r.store.activeId(id, sizeof id));  // the status says piano-88 again
    r.line("profile list");
    TEST_ASSERT_EQUAL_STRING("{\"ok\":true,\"active\":\"\",\"profiles\":[]}", r.board.last().c_str());
    // the keys are back on piano-88 at once: A0 is LED 0 there and outside the 61 key profile
    r.bus.push(NoteEvent{r.clock.now, 21, 90, 0, NoteSource::UsbMidi});
    r.hub.step();
    TEST_ASSERT_TRUE(r.sink.last[0].r > 0);
    r.line(kKeys);
    TEST_ASSERT_EQUAL_STRING("{\"ok\":true,\"id\":\"keys\"}", r.board.last().c_str());
    r.line("profile switch keys");
    TEST_ASSERT_EQUAL_STRING("{\"ok\":true,\"active\":\"keys\"}", r.board.last().c_str());
    ProfileStore again(r.flash);  // a restart: only flash survives
    TEST_ASSERT_EQUAL(ProfileStore::Ok, again.begin());
    TEST_ASSERT_EQUAL(1, again.count());
    TEST_ASSERT_TRUE(again.activeId(id, sizeof id));
    TEST_ASSERT_EQUAL_STRING("keys", id);
}

// an erase that fails part way still leaves the store reading what flash really holds
void test_a_factory_reset_that_fails_part_way_still_reloads_the_profiles() {
    Rig r;
    r.board.profileFlash = &r.flash;
    r.board.eraseFrom = ProfileStore::kPointerSector;  // the pointer went, the profiles stayed
    r.board.eraseWorks = false;
    r.line(kKeys);
    r.line("profile switch keys");
    r.line("factory-reset");
    TEST_ASSERT_EQUAL_STRING("factory reset: some flash could not be erased, restart the hub and try again", r.board.last().c_str());
    char id[40];
    TEST_ASSERT_FALSE(r.store.activeId(id, sizeof id));
    TEST_ASSERT_EQUAL(1, r.store.count());
}

// a failed erase that took the profiles but left the pointer: the pointer is cleared as it names nothing. The console
// says only that the reset failed, not that a profile could not be read
void test_a_factory_reset_that_leaves_the_pointer_says_only_that_it_failed() {
    Rig r;
    r.board.profileFlash = &r.flash;
    r.board.eraseTo = ProfileStore::kPointerSector;  // the profiles went, the pointer stayed
    r.board.eraseWorks = false;
    r.line(kKeys);
    r.line("profile switch keys");
    size_t lines = r.board.lines.size();
    r.line("factory-reset");
    TEST_ASSERT_EQUAL(lines + 1, r.board.lines.size());
    TEST_ASSERT_EQUAL_STRING("factory reset: some flash could not be erased, restart the hub and try again", r.board.last().c_str());
    char id[40];
    TEST_ASSERT_FALSE(r.store.activeId(id, sizeof id));
    TEST_ASSERT_EQUAL(0, r.store.count());
    r.console.applyActiveProfile();
    TEST_ASSERT_EQUAL(lines + 1, r.board.lines.size());  // nothing left to say later either
}

// a hub whose stored active profile cannot be read by this build says so once on serial and lights piano-88
void test_an_unreadable_active_profile_is_reported_once_at_start_up() {
    Rig r;
    r.line(kKeys);
    r.line("profile switch keys");
    std::vector<uint8_t> &raw = r.flash.raw();
    raw[20 + 33] = 0xC3;  // keys' name, as an older build might have stored it: not printable ASCII
    uint8_t header[20];
    memcpy(header, raw.data(), sizeof header);
    memset(header + 16, 0, 4);
    size_t length = (size_t)(raw[12] | (raw[13] << 8));
    uint32_t crc = crc32(raw.data() + 20, length, crc32(header, sizeof header));
    for (int i = 0; i < 4; i++) {
        raw[16 + i] = (uint8_t)(crc >> (8 * i));
    }
    TEST_ASSERT_EQUAL(ProfileStore::Ok, r.store.begin());  // a restart
    size_t lines = r.board.lines.size();
    r.console.applyActiveProfile();
    TEST_ASSERT_EQUAL(lines + 1, r.board.lines.size());
    TEST_ASSERT_EQUAL_STRING("profiles: the active profile could not be read. The keys use the built-in piano-88", r.board.last().c_str());
    r.console.applyActiveProfile();
    TEST_ASSERT_EQUAL(lines + 1, r.board.lines.size());  // once
    r.bus.push(NoteEvent{r.clock.now, 21, 90, 0, NoteSource::UsbMidi});
    r.hub.step();
    TEST_ASSERT_TRUE(r.sink.last[0].r > 0);
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_the_board_commands_keep_their_replies);
    RUN_TEST(test_lines_are_cut_at_either_ending_and_an_overlong_line_is_dropped_whole);
    RUN_TEST(test_profile_commands_reply_in_json_and_a_switch_reloads_the_keys);
    RUN_TEST(test_a_fretboard_is_refused_as_the_active_profile_with_a_message);
    RUN_TEST(test_tempo_window_and_count_in_are_bounded_and_used_at_the_next_start);
    RUN_TEST(test_the_practice_commands_keep_their_replies);
    RUN_TEST(test_a_lesson_is_loaded_step_by_step_and_checked);
    RUN_TEST(test_a_lesson_of_512_steps_fits_and_the_next_is_refused);
    RUN_TEST(test_the_score_is_said_once_when_a_lesson_ends);
    RUN_TEST(test_a_step_with_a_note_twice_and_a_long_tick_are_refused_in_words);
    RUN_TEST(test_starting_a_mode_mid_session_says_the_earlier_lesson_was_stopped);
    RUN_TEST(test_a_line_with_a_nul_byte_is_dropped_whole);
    RUN_TEST(test_cr_nul_line_endings_run_every_command);
    RUN_TEST(test_ble_pair_says_whether_pairing_opened);
    RUN_TEST(test_a_nul_mid_line_or_a_line_of_nuls_is_dropped_and_reported);
    RUN_TEST(test_a_factory_reset_reloads_the_profiles_so_a_put_and_switch_after_it_are_written);
    RUN_TEST(test_a_factory_reset_that_fails_part_way_still_reloads_the_profiles);
    RUN_TEST(test_a_factory_reset_that_leaves_the_pointer_says_only_that_it_failed);
    RUN_TEST(test_an_unreadable_active_profile_is_reported_once_at_start_up);
    return UNITY_END();
}
