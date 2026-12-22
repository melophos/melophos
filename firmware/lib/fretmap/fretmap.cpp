#include "fretmap.h"

namespace melophos {

namespace {

bool usable(const FretProfile &p) {
    return p.stringCount >= 1 && p.stringCount <= kFretMaxStrings && p.frets >= 1;
}

}  // namespace

int fretLedCount(const FretProfile &p) {
    if (!usable(p)) {
        return 0;
    }
    return (int)p.offset + (int)p.stringCount * (int)p.frets;
}

int fretLedIndex(const FretProfile &p, uint8_t string, uint8_t fret) {
    if (!usable(p) || string >= p.stringCount || fret == 0 || fret > p.frets) {
        return -1;
    }
    int column = fret - 1;
    if (p.serpentine && (string & 1)) {
        column = p.frets - 1 - column;
    }
    int local = (int)string * p.frets + column;
    if (p.reversed) {
        local = (int)p.stringCount * p.frets - 1 - local;
    }
    return (int)p.offset + local;
}

size_t fretPositions(const FretProfile &p, uint8_t note, FretPosition *out, size_t cap) {
    size_t n = 0;
    if (!usable(p) || note > 127) {
        return 0;
    }
    for (uint8_t s = 0; s < p.stringCount && n < cap; s++) {
        if (note < p.strings[s] || note - p.strings[s] > p.frets) {
            continue;
        }
        uint8_t fret = (uint8_t)(note - p.strings[s]);
        out[n++] = FretPosition{s, fret, (int16_t)fretLedIndex(p, s, fret)};
    }
    return n;
}

}  // namespace melophos
