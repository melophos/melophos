#include "console.h"

#include <stdio.h>
#include <string.h>

#include "profilecmd.h"
#include "render.h"

namespace melophos {

const LessonStep kBringUpScale[8] = {{0, 1, {60}, 0},  {4, 1, {62}, 0},  {8, 1, {64}, 0},  {12, 1, {65}, 0},
                                     {16, 1, {67}, 0}, {20, 1, {69}, 0}, {24, 1, {71}, 0}, {28, 1, {72}, 0}};

namespace {

// a tick: the digits from first up to end, at least one and nothing else, no more than 65535. Read in place, so
// leading zeros cost nothing and no copy of the text can overrun. The check comes before the next digit, so the value
// stays far inside 32 bits however many digits there are
bool parseTick(const char *first, const char *end, uint32_t &out) {
    if (first == end) {
        return false;
    }
    uint32_t v = 0;
    for (const char *c = first; c < end; c++) {
        if (*c < '0' || *c > '9') {
            return false;
        }
        v = v * 10 + (uint32_t)(*c - '0');
        if (v > 65535) {
            return false;
        }
    }
    out = v;
    return true;
}

bool starts(const char *line, size_t length, const char *word) {
    size_t n = strlen(word);
    return length > n && !memcmp(line, word, n);
}

// the setting word alone or followed by a space: rest is what follows, empty for the word alone
bool setting(const char *text, const char *word, const char **rest) {
    size_t n = strlen(word);
    if (strncmp(text, word, n) != 0 || (text[n] != '\0' && text[n] != ' ')) {
        return false;
    }
    *rest = text[n] ? text + n + 1 : text + n;
    return true;
}

// "48L,60" into a step's notes. L after a note marks it for the left hand
bool parseNotes(const char *text, LessonStep &step) {
    step.count = 0;
    step.leftMask = 0;
    const char *p = text;
    for (;;) {
        if (step.count == kMaxStepNotes || *p < '0' || *p > '9') {
            return false;
        }
        uint32_t note = 0;
        int digits = 0;
        while (*p >= '0' && *p <= '9') {
            note = note * 10 + (uint32_t)(*p - '0');
            p++;
            if (++digits > 3) {
                return false;
            }
        }
        if (note > 127) {
            return false;  // checked before the narrowing below, which would otherwise wrap it into range
        }
        if (*p == 'L' || *p == 'l') {
            step.leftMask = (uint8_t)(step.leftMask | (1u << step.count));
            p++;
        }
        step.notes[step.count++] = (uint8_t)note;
        if (*p == '\0') {
            return stepFollowsRule(step);  // the engine's rule for a step, so the two refuse the same steps
        }
        if (*p != ',') {
            return false;
        }
        p++;
    }
}

}  // namespace

Console::Console(ConsoleBoard &board, ProfileStore &profiles, PracticeHub &hub, Clock &clock)
    : board_(board), profiles_(profiles), hub_(hub), clock_(clock) {
    memset(lesson_, 0, sizeof lesson_);
    line_[0] = '\0';
}

void Console::say(const char *prefix, const char *text) {
    char out[200];
    snprintf(out, sizeof out, "%s%s", prefix, text);
    board_.println(out);
}

void Console::feed(char c) {
    bool afterCr = afterCr_;
    afterCr_ = c == '\r';
    if (c == '\n' || c == '\r') {
        if (!drop_) {
            line_[length_] = '\0';
            handleLine(line_, length_);
        } else if (nul_) {
            // a stray NUL from a glitch on the wire would otherwise take the next command without a word
            board_.println("serial: a line holding a NUL byte was dropped");
        }
        length_ = 0;
        drop_ = false;
        nul_ = false;
    } else if (c == '\0' && afterCr) {
        // telnet ends a line with \r and a NUL: the NUL belongs to the ending, not to the next line
    } else if (c == '\0') {
        // the commands are matched as C strings, which end at a NUL: "factory-reset\0x" would read as factory-reset
        drop_ = true;
        nul_ = true;
    } else if (length_ < kLineMax - 1) {
        line_[length_++] = c;
    } else {
        drop_ = true;  // too long: the whole line is dropped
    }
}

void Console::applyActiveProfile() {
    if (profiles_.takeUnreadableActive()) {
        board_.println("profiles: the active profile could not be read. The keys use the built-in piano-88");
    }
    Profile p = profiles_.activeOrDefault();
    if (p.type != ProfileType::Keyboard) {
        char out[200];
        snprintf(out, sizeof out, "profiles: %s is a fretboard and %s. The keys use the built-in piano-88", p.id,
                 kFretboardNotLit);
        board_.println(out);
        p = defaultProfile();
    }
    hub_.setProfile(toKeyboardProfile(p));
}

bool Console::sessionRunning() const {
    Phase phase = hub_.engine().phase();
    return hub_.engine().mode() != Mode::Off && (phase == Phase::CountIn || phase == Phase::Running);
}

void Console::poll() {
    PracticeEngine &engine = hub_.engine();
    if (reported_ || engine.phase() != Phase::Done || engine.mode() == Mode::Off) {
        return;
    }
    reported_ = true;
    const Score &s = engine.score();
    char out[160];
    if (engine.mode() == Mode::Rhythm) {
        snprintf(out, sizeof out, "practice: lesson finished: %u on time, %u early, %u late, %u missed, %u wrong",
                 s.hits, s.early, s.late, s.missed, s.wrong);
    } else if (engine.mode() == Mode::Melody) {
        snprintf(out, sizeof out, "practice: lesson finished: %u %s right, %u wrong", s.hits, s.hits == 1 ? "note" : "notes",
                 s.wrong);
    } else {
        snprintf(out, sizeof out, "practice: lesson finished");
    }
    board_.println(out);
}

void Console::practiceCommand(const char *text) {
    char message[96] = "";
    uint32_t n = 0;
    const char *arg = "";
    if (!strcmp(text, "off")) {
        hub_.engine().stop();
    } else if (!strcmp(text, "calm on") || !strcmp(text, "calm off")) {
        settings_.reducedMotion = text[6] == 'n';
        hub_.setReducedMotion(settings_.reducedMotion);  // live: a session in progress changes at once
    } else if (setting(text, "tempo", &arg)) {
        if (!parseUnsigned(arg, 240, n) || n < 30) {
            board_.println("practice: the tempo must be a whole number from 30 to 240 beats a minute");
            return;
        }
        settings_.bpm = (uint16_t)n;
        snprintf(message, sizeof message, "practice: tempo %u beats a minute, used from the next start", (unsigned)n);
        board_.println(message);
    } else if (setting(text, "window", &arg)) {
        if (!parseUnsigned(arg, 500, n) || n < 50) {
            board_.println("practice: the timing window must be a whole number from 50 to 500 ms");
            return;
        }
        settings_.windowMs = (uint16_t)n;
        snprintf(message, sizeof message, "practice: timing window %u ms, used from the next start", (unsigned)n);
        board_.println(message);
    } else if (setting(text, "count-in", &arg)) {
        if (!parseUnsigned(arg, 8, n)) {
            board_.println("practice: the count-in must be a whole number from 0 to 8 beats");
            return;
        }
        settings_.countInBeats = (uint8_t)n;
        snprintf(message, sizeof message, "practice: count-in %u %s, used from the next start", (unsigned)n,
                 n == 1 ? "beat" : "beats");
        board_.println(message);
    } else {
        Mode mode = !strcmp(text, "melody") ? Mode::Melody : !strcmp(text, "rhythm") ? Mode::Rhythm
                                                          : !strcmp(text, "listen") ? Mode::Listen : Mode::Off;
        Lesson lesson = lessonCount_ ? Lesson{lesson_, lessonCount_}
                                     : Lesson{kBringUpScale, sizeof kBringUpScale / sizeof kBringUpScale[0]};
        bool wasRunning = sessionRunning();
        if (mode == Mode::Off || !hub_.engine().start(mode, lesson, settings_, clock_.nowMs(), message, sizeof message)) {
            say("practice: ", message[0] ? message : "use melody, rhythm, listen, off, calm on or calm off");
            return;
        }
        reported_ = false;
        if (wasRunning) {
            // the new start replaced a lesson that had not finished, so its score is never said
            board_.println("practice: the earlier lesson was stopped");
        }
    }
}

void Console::lessonCommand(const char *text) {
    char out[120];
    if (!strcmp(text, "status")) {
        if (lessonCount_ == 0) {
            board_.println("lesson: none loaded, practice uses the built-in scale");
        } else {
            snprintf(out, sizeof out, "lesson: %u %s loaded", (unsigned)lessonCount_, lessonCount_ == 1 ? "step" : "steps");
            board_.println(out);
        }
        return;
    }
    bool clear = !strcmp(text, "clear");
    bool add = !strncmp(text, "add ", 4);
    if (!clear && !add) {
        board_.println("lesson: use lesson clear, lesson add <tick> <note>[,<note>...] or lesson status");
        return;
    }
    // the engine reads the steps while a session runs, so they cannot change under it
    if (sessionRunning()) {
        board_.println("lesson: stop the session first with `practice off`");
        return;
    }
    hub_.engine().stop();
    if (clear) {
        lessonCount_ = 0;
        board_.println("lesson: cleared, practice uses the built-in scale until a step is added");
        return;
    }
    if (lessonCount_ >= kMaxSteps) {
        board_.println("lesson: the lesson is full (512 steps)");
        return;
    }
    const char *args = text + 4;
    const char *space = strchr(args, ' ');
    uint32_t start = 0;
    if (space == nullptr) {
        board_.println("lesson: use lesson add <tick> <note>[,<note>...], for example `lesson add 0 48L,60`");
        return;
    }
    if (!parseTick(args, space, start)) {
        board_.println("lesson: the tick must be a whole number from 0 to 65535 (sixteenth notes from the start)");
        return;
    }
    if (lessonCount_ > 0 && start <= lesson_[lessonCount_ - 1].startTick) {
        board_.println("lesson: each step must start after the one before");
        return;
    }
    LessonStep step{};
    step.startTick = (uint16_t)start;
    if (!parseNotes(space + 1, step)) {
        snprintf(out, sizeof out, "lesson: %s separated by commas, with L after a left-hand note", kStepRule);
        board_.println(out);
        return;
    }
    lesson_[lessonCount_++] = step;
    snprintf(out, sizeof out, "lesson: %u %s loaded", (unsigned)lessonCount_, lessonCount_ == 1 ? "step" : "steps");
    board_.println(out);
}

void Console::handleLine(const char *line, size_t length) {
    if (starts(line, length, "profile ")) {
        char reply[1200];  // eight profiles with 64 character names fit
        bool changed = false;
        handleProfileCommand(profiles_, line + 8, length - 8, reply, sizeof reply, &changed);
        board_.println(reply);
        if (changed) {
            applyActiveProfile();
        }
    } else if (starts(line, length, "practice ")) {
        practiceCommand(line + 9);
    } else if (starts(line, length, "lesson ")) {
        lessonCommand(line + 7);
    } else if (starts(line, length, "provision ")) {
        char reply[300];
        board_.provision(line + 10, length - 10, reply, sizeof reply);
        board_.println(reply);
    } else if (!strcmp(line, "factory-reset")) {
        bool erased = board_.factoryReset();
        board_.println(erased ? "factory reset done: restart the hub"
                              : "factory reset: some flash could not be erased, restart the hub and try again");
        // the erase took the stored profiles and the active pointer, while the store still holds what it read at
        // start-up. It reads the partition again, after a failed erase too since some sectors may be gone, so the
        // status, the list and the keys follow at once and the next put and switch are really written
        profiles_.begin();
        // a pointer left behind by an erase that stopped part way names a profile that was erased, not one that
        // could not be read. The reply above already says the reset failed
        profiles_.takeUnreadableActive();
        applyActiveProfile();
    } else if (!strcmp(line, "audio on") || !strcmp(line, "audio off")) {
        char reply[300];
        board_.audio(line[7] == 'n', reply, sizeof reply);
        board_.println(reply);  // the same JSON the Studio will get over its transport
    } else if (!strcmp(line, "ble pair")) {
        board_.println(board_.blePair() ? "ble: pairing is open for two minutes"
                                        : "ble: Bluetooth did not start, so pairing cannot open");
    } else if (!strcmp(line, "sound on") || !strcmp(line, "sound off")) {
        board_.println(board_.sound(line[6] == 'o' && line[7] == 'n'));
    } else if (starts(line, length, "aux length ")) {
        // takes effect after a restart: FastLED is told the strip's length once, at start-up
        const char *why = "";
        uint32_t n = 0;
        if (!parseUnsigned(line + 11, (uint32_t)kAuxLedsMax, n)) {  // digits only, the whole argument, range checked before any cast
            board_.println("aux: the length must be a whole number from 0 to the longest strip the hub supports, for example `aux length 60`");
        } else if (board_.setAuxLength((uint16_t)n, &why)) {
            board_.println("aux: saved. Restart the hub for the new length to be used");
        } else {
            board_.println(why);
        }
    } else if (!strcmp(line, "ble accept")) {
        board_.bleAccept();
    } else if (!strcmp(line, "queue clear-stale")) {
        board_.clearStale();
    } else if (!strcmp(line, "unclaim")) {
        board_.unclaim();
    } else if (!strcmp(line, "update")) {
        say("update: ", board_.update());
    }
}

}  // namespace melophos
