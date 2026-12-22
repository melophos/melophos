#include "keymap.h"

#include <math.h>

namespace melophos {

namespace {

// white keys below each pitch class inside one octave, starting from C.
const uint8_t kWhiteBefore[12] = {0, 1, 1, 2, 2, 3, 4, 4, 5, 5, 6, 6};
const bool kBlack[12] = {false, true, false, true, false, false, true, false, true, false, true, false};

int whiteKeysBelow(uint8_t note) {
    return (note / 12) * 7 + kWhiteBefore[note % 12];
}

// left edge of the lowest key in white-key units. A black lowest key is rare
// but possible on a custom profile, so its left edge sits half a white key back.
float leftEdgeUnits(uint8_t lowest) {
    float edge = (float)whiteKeysBelow(lowest);
    return kBlack[lowest % 12] ? edge - 0.5f : edge;
}

}  // namespace

bool isBlackKey(uint8_t note) {
    return kBlack[note % 12];
}

float keyCentreMm(const KeyboardProfile &p, uint8_t note) {
    // A black key is drawn centred on the boundary between its two white
    // neighbours. Real keybeds shift some black keys slightly, but the error
    // stays well under one LED pitch at 144 LEDs/m.
    float centreUnits = (float)whiteKeysBelow(note) + (kBlack[note % 12] ? 0.0f : 0.5f);
    return (centreUnits - leftEdgeUnits(p.lowest)) * p.whiteKeyMm;
}

// a strip runs from the left edge of the lowest key (half a white key below a black one) to the right edge of a white
// highest key or the centre line of a black one. The two ends differ on purpose: the LED count is part of every stored
// profile's check (the 180 limit is applied again when a record is read back), so a margin added above a black highest
// key now could stop a stored profile loading. On a reversed strip each index is count - 1 - local, so a change in
// the count would also shift every light and undo an owner's lining up. test_a_black_lowest_key in test_keymap gives
// the figures
int ledCount(const KeyboardProfile &p) {
    if (p.layout == LedLayout::PerKey) {
        return p.highest - p.lowest + 1 + p.offset;
    }
    float widthMm = (float)(whiteKeysBelow(p.highest) + (kBlack[p.highest % 12] ? 0 : 1)) * p.whiteKeyMm -
                    leftEdgeUnits(p.lowest) * p.whiteKeyMm;
    float pitchMm = 1000.0f / p.densityPerM;
    return (int)ceilf(widthMm / pitchMm) + p.offset;
}

int ledIndexForNote(const KeyboardProfile &p, uint8_t note) {
    if (note < p.lowest || note > p.highest) {
        return -1;
    }
    int index;
    if (p.layout == LedLayout::PerKey) {
        index = note - p.lowest + p.offset;
    } else {
        float pitchMm = 1000.0f / p.densityPerM;
        index = (int)floorf(keyCentreMm(p, note) / pitchMm) + p.offset;
    }
    int count = ledCount(p);
    // a black highest key has no margin above it (see ledCount), so on a strip a whole number of LEDs long its centre
    // is the strip's end and floorf() gives the LED after the last one. It takes the last LED instead
    if (index > count - 1) {
        index = count - 1;
    }
    if (p.reversed) {
        // mirror inside the bar's own LEDs: a key's place along the bar is local = index - offset and its mirror is
        // count - 1 - local. The offset LEDs stay first on the strip, so on a per-key bar the lowest key takes the
        // last LED and the highest key the first LED after the offset, while on a strip each key takes the mirror of
        // the LED under its centre, a little in from either end
        index = count - 1 - (index - p.offset);
    }
    return index;
}

}  // namespace melophos
