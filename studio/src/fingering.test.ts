import { beforeAll, describe, expect, it } from "vitest";
import {
  BLACK_KEYS_FROM,
  FINGERTIP,
  KEYS_DEPTH,
  LANDMARK_COUNT,
  WORST_ERROR,
  backCentre,
  calibrate,
  fingerFeedback,
  fingerOn,
  fingertipKeys,
  keyAt,
  toKeys,
  type Calibration,
  type CalibrationTap,
  type Finger,
  type Frame,
  type Landmark,
} from "./fingering";
import { keyBox } from "./geometry";
import { isBlackKey } from "./notes";
import { DEFAULT_PROFILE } from "./profile";

const { lowest, highest } = DEFAULT_PROFILE;
const names = { naming: "english", octave: "c4", accidental: "sharp" } as const;

// the fixtures come from a pinhole camera written here in millimetres, apart from the code under test. the keys lie on the
// plane z = 0: x runs along the keys from the left edge of the lowest key and y runs back from the near edge. the camera
// gives landmarks the way MediaPipe does, as fractions of the picture's width and of its height, from a 1280 by 720
// picture. so one unit across is not one unit down
const WHITE_MM = 23.5;
// a black key's top stands about this far above the white keys' tops
const BLACK_RAISE_MM = 12;
const FRAME: Frame = { width: 1280, height: 720 };
type V = [number, number, number];
const sub = (a: V, b: V): V => [a[0] - b[0], a[1] - b[1], a[2] - b[2]];
const dot = (a: V, b: V): number => a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
const cross = (a: V, b: V): V => [a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]];
const unit = (a: V): V => {
  const n = Math.hypot(...a);
  return [a[0] / n, a[1] / n, a[2] / n];
};

interface Rig {
  at: V;
  looking: V;
  // focal length in pixels
  focal: number;
  up?: V;
  // turns the picture about its centre, in degrees
  roll?: number;
  // a selfie view: the picture flipped left to right
  mirror?: boolean;
}

// a point on the keys as the camera sees it. raise lifts it off the white keys' surface, in millimetres
type Camera = (keyX: number, depth: number, raiseMm?: number) => Landmark;

function camera(rig: Rig): Camera {
  const fwd = unit(sub(rig.looking, rig.at));
  const r0 = unit(cross(fwd, rig.up ?? [0, 0, 1]));
  const u0 = cross(r0, fwd);
  const a = ((rig.roll ?? 0) * Math.PI) / 180;
  const right: V = [r0[0] * Math.cos(a) + u0[0] * Math.sin(a), r0[1] * Math.cos(a) + u0[1] * Math.sin(a), r0[2] * Math.cos(a) + u0[2] * Math.sin(a)];
  const up: V = [u0[0] * Math.cos(a) - r0[0] * Math.sin(a), u0[1] * Math.cos(a) - r0[1] * Math.sin(a), u0[2] * Math.cos(a) - r0[2] * Math.sin(a)];
  return (keyX, depth, raiseMm = 0) => {
    const p = sub([keyX * WHITE_MM, depth * WHITE_MM, raiseMm], rig.at);
    const ahead = dot(p, fwd);
    const x = (FRAME.width / 2 + (rig.focal * dot(p, right)) / ahead) / FRAME.width;
    const y = (FRAME.height / 2 - (rig.focal * dot(p, up)) / ahead) / FRAME.height;
    return { x: rig.mirror ? 1 - x : x, y, z: 0 };
  };
}

// the middle of an 88-key range is 611 mm from its left edge
const MID = 611;
const RIGS = {
  // straight down from above the middle of the keys: no slant. only the picture's shape is in the way
  down: {
    at: [MID, 75, 1100],
    looking: [MID, 75, 0],
    up: [0, 1, 0],
    focal: 900,
  },
  // above and in front of the player, looking down at the keys
  above: { at: [MID, -500, 900], looking: [MID, 80, 0], focal: 750 },
  // low and far in front: the keys' depth is shortened to about a third of their width
  low: { at: [MID, -900, 350], looking: [MID, 80, 0], focal: 700 },
  // a laptop on the music stand facing the player: the keys run right to left and their far end is low in the picture
  facing: { at: [MID, 900, 500], looking: [MID, 60, 0], focal: 650 },
  mirrored: {
    at: [MID, -500, 900],
    looking: [MID, 80, 0],
    focal: 750,
    mirror: true,
  },
  // turned past a quarter turn, from further back so the keys still fit across the picture's height
  turned: {
    at: [MID, -700, 1400],
    looking: [MID, 80, 0],
    focal: 450,
    roll: 120,
  },
} satisfies Record<string, Rig>;
const CAMERAS = Object.entries(RIGS).map(([name, rig]) => [name, camera(rig)] as const);
// 450 mm above the keys and close in front of them, where a fingertip on a raised black key is read furthest off its key
const CLOSE: Rig = { at: [MID, -250, 450], looking: [MID, 10, 0], focal: 400 };

const centre = (note: number): number => keyBox(note, lowest).centre;
// where a finger touches the back end of a white key, worked out here from the key shapes: a black key covers the far
// part of the white key on each side where there is one, 0.3 of a white key wide on that side
function backOf(note: number): number {
  const x = keyBox(note, lowest).x;
  const blackLeft = note - 1 >= lowest && [1, 3, 6, 8, 10].includes((note - 1) % 12);
  const blackRight = note + 1 <= highest && [1, 3, 6, 8, 10].includes((note + 1) % 12);
  return x + ((blackLeft ? 0.3 : 0) + (blackRight ? 0.7 : 1)) / 2;
}
const depthOf = (note: number): number => (isBlackKey(note) ? 4.5 : 1);

// the taps the Studio asks for: the middle of the front edge of a low C, middle C and a high C, then the back end of a low
// D, the D above middle C and a high D
const NEAR_NOTES = [24, 60, 108];
const FAR_NOTES = [26, 62, 98];
function taps(
  cam: Camera,
  nearNotes = NEAR_NOTES,
  farNotes = FAR_NOTES,
  nudge: (i: number) => { x: number; depth: number } = () => ({
    x: 0,
    depth: 0,
  }),
): CalibrationTap[] {
  const near = nearNotes.map((note): CalibrationTap => ({
    note,
    edge: "near",
    at: cam(centre(note), 0),
  }));
  const far = farNotes.map((note): CalibrationTap => ({
    note,
    edge: "far",
    at: cam(backOf(note), KEYS_DEPTH),
  }));
  return [...near, ...far].map((t, i) => {
    const n = nudge(i);
    if (n.x === 0 && n.depth === 0) return t;
    return {
      ...t,
      at: cam((t.edge === "near" ? centre(t.note) : backOf(t.note)) + n.x, (t.edge === "near" ? 0 : KEYS_DEPTH) + n.depth),
    };
  });
}

function calibrated(cam: Camera): Calibration {
  const r = calibrate(taps(cam), lowest, highest, FRAME);
  if (!r.ok) throw new Error(r.reason);
  return r.calibration;
}

// a hand with each fingertip on a key, given as finger to note. the other landmarks sit behind the tips towards the player
// where a real hand's joints are. they do not affect the result
function hand(cam: Camera, tips: Partial<Record<Finger, number>>): Landmark[] {
  const points: Landmark[] = Array.from({ length: LANDMARK_COUNT }, () => cam(centre(60), -3));
  for (const [f, note] of Object.entries(tips) as [string, number][]) {
    const tip = FINGERTIP[Number(f) as Finger];
    points[tip] = cam(centre(note), depthOf(note));
    for (let j = 1; j <= 3; j++) points[tip - j] = cam(centre(note), depthOf(note) - j * 0.8);
  }
  return points;
}

// a hand with each fingertip at a place on the keys: along, back and how far above the white keys' tops in millimetres.
// the other fingers rest in front of the keys
function handAt(cam: Camera, tips: Partial<Record<Finger, [number, number, number]>>): Landmark[] {
  const points: Landmark[] = Array.from({ length: LANDMARK_COUNT }, () => cam(centre(60), -3));
  for (const [f, [x, depth, raise]] of Object.entries(tips) as [string, [number, number, number]][]) points[FINGERTIP[Number(f) as Finger]] = cam(x, depth, raise);
  return points;
}

// a steady stream of numbers between -0.5 and 0.5, the same on every run
function jitter(seed: number): () => number {
  let s = seed;
  return () => {
    s = (s * 16807) % 2147483647;
    return s / 2147483647 - 0.5;
  };
}

describe("the camera fixtures", () => {
  it("see the whole keyboard and are the cameras they claim to be", () => {
    for (const [name, cam] of [...CAMERAS, ["close", camera(CLOSE)] as const]) {
      for (const [x, d] of [
        [0, 0],
        [52, 0],
        [0, KEYS_DEPTH],
        [52, KEYS_DEPTH],
      ] as const) {
        const p = cam(x, d);
        expect(p.x, name).toBeGreaterThan(0);
        expect(p.x, name).toBeLessThan(1);
        expect(p.y, name).toBeGreaterThan(0);
        expect(p.y, name).toBeLessThan(1);
      }
    }
    const px = (p: Landmark) => ({
      x: p.x * FRAME.width,
      y: p.y * FRAME.height,
    });
    const lengthIn = (cam: Camera, a: [number, number], b: [number, number]): number => Math.hypot(px(cam(...b)).x - px(cam(...a)).x, px(cam(...b)).y - px(cam(...a)).y);
    // the low camera shortens depth: a key's length back reads under half of what its width would say
    const low = camera(RIGS.low);
    expect(lengthIn(low, [26, 0], [26, KEYS_DEPTH])).toBeLessThan(0.5 * KEYS_DEPTH * lengthIn(low, [26, 0], [27, 0]));
    // facing the player the far end is lower in the picture and the low keys are on the right
    const facing = camera(RIGS.facing);
    expect(facing(26, KEYS_DEPTH).y).toBeGreaterThan(facing(26, 0).y);
    expect(facing(0, 0).x).toBeGreaterThan(facing(52, 0).x);
    expect(camera(RIGS.mirrored)(0, 0).x).toBeGreaterThan(camera(RIGS.mirrored)(52, 0).x);
    const turned = camera(RIGS.turned);
    expect(turned(26, KEYS_DEPTH).y).toBeGreaterThan(turned(26, 0).y);
    // a raised point is seen further from the middle of the picture than the point on the keys below it
    const close = camera(CLOSE);
    expect(close(2, 3.2, BLACK_RAISE_MM).x).toBeLessThan(close(2, 3.2).x);
  });
});

describe("calibration from known keys", () => {
  it.each(CAMERAS)("reads every key back from the %s camera", (name, cam) => {
    const c = calibrated(cam);
    // exact taps fit each other exactly, which also pins where a back end tap is taken to be
    expect(c.worstError, name).toBeLessThan(1e-6);
    for (let n = lowest; n <= highest; n++) expect(keyAt(c, cam(centre(n), depthOf(n)), highest), `${name} ${n}`).toBe(n);
    expect(toKeys(c, cam(10, 3)), name).toEqual({
      x: expect.closeTo(10, 6),
      depth: expect.closeTo(3, 6),
    });
  });

  it.each(CAMERAS)("takes depth from the back end taps, so the %s camera tells a black key from the white key in front", (name, cam) => {
    const c = calibrated(cam);
    // C sharp 4 sits over the line between C 4 and D 4. near the player that place is C 4 or D 4, further back it is C sharp
    const line = centre(61);
    expect(keyAt(c, cam(line - 0.1, BLACK_KEYS_FROM - 0.4), highest), name).toBe(60);
    expect(keyAt(c, cam(line + 0.1, BLACK_KEYS_FROM - 0.4), highest), name).toBe(62);
    expect(keyAt(c, cam(line, BLACK_KEYS_FROM + 0.4), highest), name).toBe(61);
    expect(keyAt(c, cam(line, KEYS_DEPTH - 0.2), highest), name).toBe(61);
  });

  it("finds the back of a white key between the black keys beside it", () => {
    expect(backCentre(60, lowest, highest)).toBeCloseTo(centre(60) - 0.15, 9);
    expect(backCentre(62, lowest, highest)).toBeCloseTo(centre(62), 9);
    expect(backCentre(64, lowest, highest)).toBeCloseTo(centre(64) + 0.15, 9);
    // the lowest A has no G sharp below it on 88 keys and the top C has no C sharp above it
    expect(backCentre(21, lowest, highest)).toBeCloseTo(centre(21) - 0.15, 9);
    expect(backCentre(108, lowest, highest)).toBeCloseTo(centre(108), 9);
    for (let n = lowest; n <= highest; n++) if (!isBlackKey(n)) expect(backCentre(n, lowest, highest), String(n)).toBeCloseTo(backOf(n), 9);
    // a D's back end is right behind its front middle, so back end taps on an F and two Es also show that the fit takes
    // each back end tap where its finger can touch
    const c = calibrate(taps(camera(RIGS.above), NEAR_NOTES, [29, 64, 100]), lowest, highest, FRAME);
    expect(c.ok && c.calibration.worstError).toBeLessThan(1e-6);
  });

  it("says why a calibration cannot be used", () => {
    const cam = camera(RIGS.above);
    const refuse = (t: CalibrationTap[], frame: Frame = FRAME) => calibrate(t, lowest, highest, frame);
    // two taps fit exactly and could never show an error, so they are not enough. the instruction names the keys and where
    // on each to touch
    expect(refuse(taps(cam, [60, 72], []))).toEqual({
      ok: false,
      reason:
        "Touch the middle of the front edge of a low C, middle C and a high C. Then touch the back end of a low D, the D above middle C and a high D, between the two black keys. Six taps are needed so the Studio can check each one against the others.",
    });
    expect(refuse(taps(cam, NEAR_NOTES, [26, 98]))).toEqual({
      ok: false,
      reason: expect.stringContaining("Six taps are needed"),
    });
    expect(refuse(taps(cam, [24, 108], FAR_NOTES))).toEqual({
      ok: false,
      reason: expect.stringContaining("Six taps are needed"),
    });
    expect(refuse([...taps(cam).slice(0, 5), { note: 61, edge: "far", at: cam(centre(61), KEYS_DEPTH) }])).toEqual({ ok: false, reason: expect.stringContaining("white keys") });
    expect(refuse(taps(cam).map((t, i) => (i === 0 ? { ...t, at: { x: Number.NaN, y: 0 } } : t)))).toEqual({ ok: false, reason: expect.stringContaining("not seen") });
    expect(refuse(taps(cam), { width: 0, height: 720 })).toEqual({
      ok: false,
      reason: expect.stringContaining("how big"),
    });
    // back end taps given on the front edge
    const flat = taps(cam).map((t) => (t.edge === "far" ? { ...t, at: cam(centre(t.note), 0) } : t));
    expect(refuse(flat)).toEqual({
      ok: false,
      reason: expect.stringContaining("back end of the keys was not seen"),
    });
    // a key touched twice on one edge is named as that, not as a back end that was not seen
    expect(refuse(taps(cam, [24, 24, 108]))).toEqual({
      ok: false,
      reason: expect.stringContaining("The same key was touched twice on one edge."),
    });
    expect(refuse(taps(cam, NEAR_NOTES, [26, 98, 98]))).toEqual({
      ok: false,
      reason: expect.stringContaining("The same key was touched twice on one edge."),
    });
    // both edges on the same keys, where a key mistaken on both of its taps would pass
    expect(refuse(taps(cam, NEAR_NOTES, NEAR_NOTES))).toEqual({
      ok: false,
      reason: expect.stringContaining("Use different keys for the front edge and the back end."),
    });
  });

  it("needs the taps on each edge to cover at least half of the keyboard", () => {
    const cam = camera(RIGS.above);
    // 88 keys are 52 white keys wide. C 3 to A 6 is 26 white keys and C 3 to G 6 is 25
    expect(centre(93) - centre(48)).toBe(26);
    expect(calibrate(taps(cam, [48, 72, 93]), lowest, highest, FRAME).ok).toBe(true);
    expect(calibrate(taps(cam, [48, 72, 91]), lowest, highest, FRAME)).toEqual({
      ok: false,
      reason: expect.stringContaining("too close together"),
    });
    expect(calibrate(taps(cam, NEAR_NOTES, [48, 72, 93]), lowest, highest, FRAME).ok).toBe(true);
    expect(calibrate(taps(cam, NEAR_NOTES, [48, 72, 91]), lowest, highest, FRAME)).toEqual({
      ok: false,
      reason: expect.stringContaining("too close together"),
    });
  });

  it("refuses a key mistaken for its neighbour on every tap that names it, from every camera", () => {
    // the tap is made where a finger would touch the white key beside the one named: the middle of its front edge or of its
    // back end between the black keys. no key is named on both edges, so a mistaken key moves one tap
    const beside = (n: number, step: number): number | null => {
      for (let m = n + step; m >= lowest && m <= highest; m += step) if (!isBlackKey(m)) return m;
      return null;
    };
    let cases = 0;
    for (const [name, cam] of CAMERAS)
      for (const k of [...NEAR_NOTES, ...FAR_NOTES])
        for (const m of [beside(k, -1), beside(k, 1)]) {
          if (m === null) continue;
          cases++;
          const t = taps(cam).map((tap) => (tap.note === k ? { ...tap, at: tap.edge === "near" ? cam(centre(m), 0) : cam(backOf(m), KEYS_DEPTH) } : tap));
          expect(calibrate(t, lowest, highest, FRAME), `${name}: ${k} made on ${m}`).toEqual({
            ok: false,
            reason: expect.stringContaining("do not line up"),
          });
        }
    // six keys with a white key either side, less the top C, which has none above it
    expect(cases).toBe(11 * CAMERAS.length);
  });

  it("refuses one back end tap a whole key short of the back end, from every camera", () => {
    // nothing is wrong along the keys, so only the check's depth term can see it
    for (const [name, cam] of CAMERAS)
      for (let i = NEAR_NOTES.length; i < NEAR_NOTES.length + FAR_NOTES.length; i++) {
        const r = calibrate(
          taps(cam, NEAR_NOTES, FAR_NOTES, (j) => ({ x: 0, depth: j === i ? -1 : 0 })),
          lowest,
          highest,
          FRAME,
        );
        expect(r, `${name} tap ${i}`).toEqual({
          ok: false,
          reason: expect.stringContaining("do not line up"),
        });
      }
  });

  it("checks the last tap against the others as well", () => {
    // the high D's back end tap 0.4 of a key low and 0.8 past the back end misses by 0.89 of a key. the fits that take it in
    // bend far enough to place every other tap within the threshold, so only its own check sees it
    const cam = camera(RIGS.above);
    const last = NEAR_NOTES.length + FAR_NOTES.length - 1;
    expect(calibrate(taps(cam, NEAR_NOTES, FAR_NOTES, (j) => (j === last ? { x: -0.4, depth: 0.8 } : { x: 0, depth: 0 })), lowest, highest, FRAME)).toEqual({
      ok: false,
      reason: expect.stringContaining("do not line up"),
    });
  });

  it("accepts taps that each wander up to a tenth of a key and still reads every key", () => {
    const next = jitter(7);
    const misread: string[] = [];
    for (const [name, cam] of CAMERAS) {
      for (let trial = 0; trial < 40; trial++) {
        const r = calibrate(
          taps(cam, NEAR_NOTES, FAR_NOTES, () => ({
            x: next() * 0.2,
            depth: next() * 0.2,
          })),
          lowest,
          highest,
          FRAME,
        );
        if (!r.ok) throw new Error(`${name} trial ${trial}: ${r.reason}`);
        // the check means something: jittered taps never fit each other exactly
        expect(r.calibration.worstError).toBeGreaterThan(0);
        expect(r.calibration.worstError).toBeLessThanOrEqual(WORST_ERROR);
        for (let n = lowest; n <= highest; n++) if (keyAt(r.calibration, cam(centre(n), depthOf(n)), highest) !== n) misread.push(`${name} trial ${trial} ${n}`);
      }
    }
    expect(misread).toEqual([]);
  }, 20_000);

  it("finds nothing off the keys or beyond the far side of their surface", () => {
    for (const [name, cam] of CAMERAS) {
      const c = calibrated(cam);
      expect(keyAt(c, cam(centre(60), -2), highest), name).toBeNull();
      expect(keyAt(c, cam(centre(60), KEYS_DEPTH + 1), highest), name).toBeNull();
      expect(keyAt(c, cam(-3, 1), highest), name).toBeNull();
    }
    // the low camera sees the horizon of the keys' plane near the top of its picture. above it there is no place on the keys
    const c = calibrated(camera(RIGS.low));
    expect(toKeys(c, { x: 0.5, y: 0.01 })).toEqual({
      x: Number.NaN,
      depth: Number.NaN,
    });
    expect(keyAt(c, { x: 0.5, y: 0.01 }, highest)).toBeNull();
  });
});

describe("which finger played a key", () => {
  // C position, right hand: thumb on C 4 through little finger on G 4
  const cPosition = { 1: 60, 2: 62, 3: 64, 4: 65, 5: 67 } as const;

  it("maps every fingertip to its key from every camera", () => {
    for (const [name, cam] of CAMERAS) {
      const keys = fingertipKeys(calibrated(cam), hand(cam, cPosition), highest);
      expect([...keys], name).toEqual([
        [1, 60],
        [2, 62],
        [3, 64],
        [4, 65],
        [5, 67],
      ]);
    }
  });

  it("names the finger over the key and a black key played with the middle finger", () => {
    const cam = camera(RIGS.facing);
    const c = calibrated(cam);
    expect(fingerOn(c, hand(cam, cPosition), 64, highest)).toBe(3);
    expect(fingerOn(c, hand(cam, { 1: 60, 3: 63, 5: 67 }), 63, highest)).toBe(3);
  });

  it("never names the nearest tip when no tip is on the key", () => {
    const cam = camera(RIGS.above);
    const c = calibrated(cam);
    // only the index finger is near E 4. it is on D sharp 4, 0.45 of a key from E's middle, so it is beside E and not on it
    const near = (gap: number): Landmark[] => {
      const points = hand(cam, { 1: 48 });
      points[FINGERTIP[2]] = cam(centre(64) - gap, 4);
      return points;
    };
    expect(keyAt(c, near(0.45)[FINGERTIP[2]]!, highest)).toBe(63);
    expect(fingerOn(c, near(0.45), 64, highest)).toBeNull();
    expect(fingerOn(c, near(0.45), 63, highest)).toBe(2);
    expect(fingerOn(c, hand(cam, { 1: 48 }), 64, highest)).toBeNull();
  });

  it("names no finger when another tip is on the key or beside it", () => {
    const cam = camera(RIGS.above);
    const c = calibrated(cam);
    expect(fingerOn(c, hand(cam, { 1: 48, 3: 64 }), 64, highest)).toBe(3);
    // the index finger on D sharp 4, 0.45 of a key from E 4's middle, could be the one that played E
    const beside = hand(cam, { 1: 48, 3: 64 });
    beside[FINGERTIP[2]] = cam(centre(64) - 0.45, 4);
    expect(fingerOn(c, beside, 64, highest)).toBeNull();
    // two tips on E 4
    const both = hand(cam, { 1: 48, 3: 64 });
    both[FINGERTIP[2]] = cam(centre(64) - 0.3, 1);
    expect(fingerOn(c, both, 64, highest)).toBeNull();
  });

  it("gives no verdict rather than a wrong one when a raised black key's tip is read beside it", () => {
    const wrong: string[] = [];
    let misread = 0;
    // close in front most tips on black keys are read off them. low in front they are read furthest off
    for (const [name, rig] of [
      ["close", CLOSE],
      ["low", RIGS.low],
    ] as const) {
      const cam = camera(rig);
      const c = calibrated(cam);
      const check = (points: Landmark[], played: [Finger, number][]): void => {
        for (const [f, note] of played) {
          const used = fingerOn(c, points, note, highest);
          if (used !== null && used !== f) wrong.push(`${name} ${note}: ${used} named for ${f}`);
        }
      };
      for (let n = lowest; n <= highest; n++) {
        if (!isBlackKey(n)) continue;
        // the middle finger on the black key, the index and ring fingers on the white keys either side leaning 0.2 of a key
        // towards it, then each of those on its own
        const black: [number, number, number] = [centre(n), 3.2, BLACK_RAISE_MM];
        const below: [number, number, number] = [centre(n - 1) + 0.2, 1, 0];
        const above: [number, number, number] = [centre(n + 1) - 0.2, 1, 0];
        if (name === "close" && keyAt(c, cam(...black), highest) !== n) misread++;
        check(handAt(cam, { 2: below, 3: black, 4: above }), [
          [3, n],
          [2, n - 1],
          [4, n + 1],
        ]);
        check(handAt(cam, { 3: black, 4: above }), [
          [3, n],
          [4, n + 1],
        ]);
        check(handAt(cam, { 2: below, 3: black }), [
          [3, n],
          [2, n - 1],
        ]);
        // the index and middle fingers on this black key and the next one up
        const next = isBlackKey(n + 2) ? n + 2 : n + 3;
        if (next <= highest)
          for (const depth of [3.2, 3.5, 4.5])
            check(handAt(cam, { 2: [centre(n), depth, BLACK_RAISE_MM], 3: [centre(next), depth, BLACK_RAISE_MM] }), [
              [2, n],
              [3, next],
            ]);
      }
    }
    // the case is real: from the close camera most of the 36 tips are read off their black key
    expect(misread).toBeGreaterThan(18);
    expect(wrong).toEqual([]);
  });

  it("does not take a tip in front of the keys or past their far end", () => {
    const cam = camera(RIGS.above);
    const c = calibrated(cam);
    const at = (depth: number): Landmark[] => {
      const points = hand(cam, { 1: 48 });
      points[FINGERTIP[2]] = cam(centre(64) - 0.3, depth);
      return points;
    };
    expect(fingerOn(c, at(1), 64, highest)).toBe(2);
    expect(fingerOn(c, at(-1), 64, highest)).toBeNull();
    expect(fingerOn(c, at(KEYS_DEPTH + 0.5), 64, highest)).toBeNull();
    // nor does a tip resting in front of the key stop the one on it being named
    const resting = hand(cam, { 1: 48, 3: 64 });
    resting[FINGERTIP[2]] = cam(centre(64), -1);
    expect(fingerOn(c, resting, 64, highest)).toBe(3);
  });
});

describe("feedback in words, numbers and shape", () => {
  const cam = camera(RIGS.mirrored);
  let c: Calibration;
  beforeAll(() => {
    c = calibrated(cam);
  });
  const cPosition = { 1: 60, 2: 62, 3: 64, 4: 65, 5: 67 } as const;

  it("says the finger was correct with a disc", () => {
    expect(fingerFeedback(c, hand(cam, cPosition), 64, 3, highest, names)).toEqual({
      result: "right",
      shape: "disc",
      asked: 3,
      used: 3,
      words: "Correct finger: 3 (middle finger) on E4.",
    });
  });

  it("says which finger to use and which was used with a cross", () => {
    expect(fingerFeedback(c, hand(cam, cPosition), 64, 2, highest, names)).toEqual({
      result: "wrong",
      shape: "cross",
      asked: 2,
      used: 3,
      words: "Use finger 2 (index finger) for E4. You used 3 (middle finger).",
    });
  });

  it("does not judge when the hand or the calibration is missing and says so with a diamond", () => {
    expect(fingerFeedback(c, null, 64, 3, highest, names)).toMatchObject({
      result: "unsure",
      shape: "diamond",
      words: "Not checked: the hand was not seen on E4. Use finger 3 (middle finger).",
    });
    expect(fingerFeedback(c, hand(cam, cPosition).slice(0, 20), 64, 3, highest, names)).toMatchObject({ result: "unsure", shape: "diamond" });
    expect(fingerFeedback(null, hand(cam, cPosition), 64, 3, highest, names)).toMatchObject({
      result: "unsure",
      shape: "diamond",
      words: expect.stringContaining("not calibrated"),
    });
  });

  it("says when a hand was seen but no single fingertip can be named on the key", () => {
    expect(fingerFeedback(c, hand(cam, { 1: 48 }), 64, 3, highest, names)).toEqual({
      result: "unsure",
      shape: "diamond",
      asked: 3,
      used: null,
      words: "Not checked: no fingertip was found on E4. Use finger 3 (middle finger).",
    });
    // one tip beside E 4 on D sharp 4 is not on it either
    const beside = hand(cam, { 1: 48 });
    beside[FINGERTIP[2]] = cam(centre(64) - 0.45, 4);
    expect(fingerFeedback(c, beside, 64, 3, highest, names).words).toBe("Not checked: no fingertip was found on E4. Use finger 3 (middle finger).");
    const two = hand(cam, { 1: 48, 3: 64 });
    two[FINGERTIP[2]] = cam(centre(64) - 0.3, 1);
    expect(fingerFeedback(c, two, 64, 3, highest, names)).toEqual({
      result: "unsure",
      shape: "diamond",
      asked: 3,
      used: null,
      words: "Not checked: more than one fingertip was on or beside E4. Use finger 3 (middle finger).",
    });
  });

  it("gives every result its own shape and words, so no result depends on colour", () => {
    const results = [fingerFeedback(c, hand(cam, cPosition), 64, 3, highest, names), fingerFeedback(c, hand(cam, cPosition), 64, 2, highest, names), fingerFeedback(c, null, 64, 3, highest, names)];
    expect(new Set(results.map((r) => r.shape)).size).toBe(3);
    for (const r of results) expect(r.words).toMatch(/\b[1-5]\b/);
  });
});
