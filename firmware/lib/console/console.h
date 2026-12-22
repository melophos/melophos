#pragma once

#include <stddef.h>
#include <stdint.h>

#include "hal.h"
#include "hub.h"
#include "practice.h"
#include "profilestore.h"

namespace melophos {

// what only the board can do for the console: the network, Bluetooth, audio, the buzzer and the update
// check. The console decides which command a line is and what to answer. The board does the work
class ConsoleBoard {
   public:
    virtual ~ConsoleBoard() {}
    virtual void println(const char *text) = 0;
    // fills reply with the network's answer and applies what follows from it (sound, insecure mode, the supply)
    virtual void provision(const char *args, size_t length, char *reply, size_t cap) = 0;
    // forgets the provisioning, erases every stored profile and the saved session. True when every erase worked
    virtual bool factoryReset() = 0;
    // fills reply with the audio gate's answer and lowers the LED ceiling while audio runs
    virtual void audio(bool on, char *reply, size_t cap) = 0;
    // false when Bluetooth did not start, so pairing cannot open
    virtual bool blePair() = 0;
    virtual void bleAccept() = 0;
    // stores the setting and returns the line to print
    virtual const char *sound(bool on) = 0;
    // false with the reason in why when the length was not stored
    virtual bool setAuxLength(uint16_t length, const char **why) = 0;
    virtual void clearStale() = 0;
    virtual void unclaim() = 0;  // the answer is printed by the network task
    virtual const char *update() = 0;
};

// the serial console: one command a line. Until a transport for the Studio exists, the Studio's commands also
// arrive this way:
//   profile list | switch <id> | put <json> | remove <id>    JSON replies, see profilecmd.h
//   practice melody | rhythm | listen | off | calm on | calm off   a start while a lesson runs stops that lesson
//   practice tempo <30-240> | window <50-500> | count-in <0-8>   used from the next start
//   lesson clear | lesson add <tick> <note>[,<note>...] | lesson status
//   provision ..., factory-reset (the profile store is read again after it), audio on|off, ble pair, ble accept,
//   sound on|off, aux length <n>, queue clear-stale, unclaim, update
class Console {
   public:
    static const size_t kLineMax = 4200;  // bytes with the ending NUL: a base64 certificate authority is the longest line

    Console(ConsoleBoard &board, ProfileStore &profiles, PracticeHub &hub, Clock &clock);

    // one byte from the serial port. A line ends at \n or \r. A line of kLineMax bytes or more is dropped whole and so
    // is a line that holds a NUL byte, which the console reports in one line. A NUL straight after a \r is part of
    // the line ending telnet sends and is skipped
    void feed(char c);
    // one whole line, without its ending and with no NUL byte inside it (feed drops such a line)
    void handleLine(const char *line, size_t length);
    // gives the practice hub the active profile's key mapping. A fretboard cannot be lit yet, so the keys get the
    // built-in piano-88 and the console says why. So does a stored active profile the store could not read at start-up
    void applyActiveProfile();
    // once per loop pass: says the score once when a lesson finishes
    void poll();

    const PracticeSettings &settings() const { return settings_; }
    // steps of the lesson loaded with `lesson add`. 0 means the built-in scale is used
    uint16_t lessonSteps() const { return lessonCount_; }

   private:
    ConsoleBoard &board_;
    ProfileStore &profiles_;
    PracticeHub &hub_;
    Clock &clock_;
    PracticeSettings settings_;
    LessonStep lesson_[kMaxSteps];
    uint16_t lessonCount_ = 0;
    bool reported_ = true;
    char line_[kLineMax];
    size_t length_ = 0;
    bool drop_ = false;  // the line being read is too long or holds a NUL: it is dropped at its end
    bool nul_ = false;    // the line being dropped holds a NUL, so its end is reported
    bool afterCr_ = false;  // the last byte ended a line with \r

    void practiceCommand(const char *text);
    void lessonCommand(const char *text);
    bool sessionRunning() const;
    void say(const char *prefix, const char *text);
};

// the bring-up lesson: C major up one octave, a beat apart
extern const LessonStep kBringUpScale[8];

}  // namespace melophos
