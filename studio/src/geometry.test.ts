import { existsSync, readFileSync, readdirSync } from "node:fs";
import { join } from "node:path";
import { describe, expect, it } from "vitest";

import { BLACK_WIDTH, keyBox, rangeWidth, whiteKeyCount } from "./geometry";

describe("key positions", () => {
  it("has 52 white keys on an 88 key piano", () => {
    expect(whiteKeyCount(21, 108)).toBe(52);
    expect(rangeWidth(21, 108)).toBe(52);
  });

  it("centres a black key on the line between its white neighbours", () => {
    const c = keyBox(60, 21);
    const d = keyBox(62, 21);
    const cSharp = keyBox(61, 21);
    expect(cSharp.centre).toBeCloseTo((c.x + 1 + d.x) / 2, 9);
    expect(cSharp.width).toBe(BLACK_WIDTH);
  });

  it("starts a black lowest key half a white key back, as the hub does", () => {
    // the hub's own numbers for A#0 to F#1 at 23.5 mm (firmware/test/test_keymap/test_main.cpp): A#0's centre is
    // 11.75 mm in and B0's 23.5 mm, which is half a white key and one white key
    expect(keyBox(22, 22).centre).toBe(0.5);
    expect(keyBox(23, 22).centre).toBe(1);
  });

  it("draws a black end key whole, past the centre line where the hub's LED strip stops", () => {
    // A0 to A#1: the hub's strip ends on A#1's centre, 8 white keys in. the drawing shows all of A#1
    expect(keyBox(34, 21).centre).toBe(8);
    expect(rangeWidth(21, 34)).toBeCloseTo(8 + BLACK_WIDTH / 2, 9);
  });

  it("puts each key's centre where the hub's key map does for every profile in the repository", () => {
    const dir = new URL("../../profiles/", import.meta.url).pathname;
    if (!existsSync(dir)) return;
    for (const file of readdirSync(dir).filter((f) => f.endsWith(".json") && f !== "schema.json")) {
      const p = JSON.parse(readFileSync(join(dir, file), "utf8")) as { type: string; notes?: { lowest: number; highest: number } };
      if (p.type !== "keyboard" || !p.notes) continue;
      // keyCentreMm in firmware/lib/keymap/keymap.cpp written out again, in white key widths: white keys below the
      // note, plus half for a white key, less the left edge of the lowest key
      const WHITE_BEFORE = [0, 1, 1, 2, 2, 3, 4, 4, 5, 5, 6, 6];
      const below = (n: number): number => Math.floor(n / 12) * 7 + (WHITE_BEFORE[n % 12] ?? 0);
      const black = (n: number): boolean => [1, 3, 6, 8, 10].includes(n % 12);
      const { lowest, highest } = p.notes;
      const edge = below(lowest) - (black(lowest) ? 0.5 : 0);
      for (let n = lowest; n <= highest; n++) expect(keyBox(n, lowest).centre, `${file} note ${n}`).toBe(below(n) + (black(n) ? 0 : 0.5) - edge);
    }
  });
});
