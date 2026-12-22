// where each key sits, in white key widths from the left edge of the lowest key. one function feeds the on-screen
// keyboard and the lane, so a falling note always lands on the key it names. a key's centre is the hub's own
// (keyCentreMm in firmware/lib/keymap/keymap.cpp): a black key is centred on the line between its two white neighbours
// and a black lowest key starts half a white key back. the LEDs a profile needs are counted in hub-reader.ts.
import { isBlackKey } from "./notes";

const WHITE_BEFORE = [0, 1, 1, 2, 2, 3, 4, 4, 5, 5, 6, 6] as const;

export const BLACK_WIDTH = 0.6;

// white keys below a pitch, counted from C0 of the MIDI scale
export const whiteKeysBelow = (note: number): number => Math.floor(note / 12) * 7 + (WHITE_BEFORE[note % 12] ?? 0);

// the left edge of the lowest key. a black lowest key sits half a white key back
export const leftEdge = (lowest: number): number => whiteKeysBelow(lowest) - (isBlackKey(lowest) ? 0.5 : 0);

export interface KeyBox {
  note: number;
  black: boolean;
  // in white key widths from the left edge of the range
  x: number;
  width: number;
  // the centre of the key, which is where its light and its falling note are drawn
  centre: number;
}

export function keyBox(note: number, lowest: number): KeyBox {
  const black = isBlackKey(note);
  const edge = leftEdge(lowest);
  if (black) {
    const centre = whiteKeysBelow(note) - edge;
    return { note, black, x: centre - BLACK_WIDTH / 2, width: BLACK_WIDTH, centre };
  }
  const x = whiteKeysBelow(note) - edge;
  return { note, black, x, width: 1, centre: x + 0.5 };
}

export function whiteKeyCount(lowest: number, highest: number): number {
  let count = 0;
  for (let n = lowest; n <= highest; n++) if (!isBlackKey(n)) count += 1;
  return count;
}

// the width of the range as drawn, in white key widths: a black key at the very end is drawn whole, so it reaches past
// the last white key. the hub's LED strip stops at that key's centre line instead (hubLedCount in hub-reader.ts)
export function rangeWidth(lowest: number, highest: number): number {
  const last = keyBox(highest, lowest);
  return Math.max(whiteKeyCount(lowest, highest), last.x + last.width);
}
