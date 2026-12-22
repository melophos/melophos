#pragma once

#include <stddef.h>
#include <stdint.h>

namespace melophos {

// Fretboard half of an instrument profile, see profiles/schema.json. The grid has one LED per string per
// fret. After `offset` LEDs it runs along the lowest string (strings[0]) from fret 1 to the last fret, then
// along the next string and so on. With `serpentine` every second string runs the other way (fret N down to
// fret 1), which is how most flexible grids are wired. `reversed` mirrors the whole grid inside its own LEDs,
// for a data line that enters at the other end. The offset LEDs always stay first.
//
// An open string (fret 0) has no LED: the grid starts at fret 1. Its position is still reported, with led -1,
// so a caller can say the note is open, but it lights nothing.
const int kFretMaxStrings = 8;

struct FretProfile {
    uint8_t stringCount;
    uint8_t strings[kFretMaxStrings];  // open-string MIDI notes, lowest string first
    uint8_t frets;
    uint8_t offset;
    bool reversed;
    bool serpentine;
};

struct FretPosition {
    uint8_t string;  // 0 is the lowest string
    uint8_t fret;    // 0 is the open string
    int16_t led;     // -1 when the position has no LED (an open string)
};

// a note sounds at most once on each string, so this many positions is the most a note can have
const size_t kMaxFretPositions = kFretMaxStrings;

// LEDs the profile needs: the offset plus strings x frets
int fretLedCount(const FretProfile &p);

// the LED for one string and fret. -1 for an open string or a position the profile does not have
int fretLedIndex(const FretProfile &p, uint8_t string, uint8_t fret);

// every place the note can be played, lowest string first, open strings included. Returns how many were
// written (never more than cap)
size_t fretPositions(const FretProfile &p, uint8_t note, FretPosition *out, size_t cap);

}  // namespace melophos
