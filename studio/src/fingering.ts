// the geometry for a fingering coach: which key each fingertip is over and whether the finger that played a note is the
// one asked for. no camera and no hand tracking model is connected. these functions take hand landmarks in the layout
// MediaPipe Hands uses, so a tracker can be added later without changing them. they are tested on landmarks written
// by hand from the key geometry.
//
// the 21 landmarks of one hand, as MediaPipe Hands numbers them. the Hand Landmarker task that replaced it numbers them
// the same way. x and y are fractions of the picture's width and height from its top left corner. z is depth and is not
// used here.
//   0 wrist
//   1 thumb base (CMC)    2 thumb MCP     3 thumb IP      4 thumb tip
//   5 index MCP           6 index PIP     7 index DIP     8 index tip
//   9 middle MCP         10 middle PIP   11 middle DIP   12 middle tip
//  13 ring MCP           14 ring PIP     15 ring DIP     16 ring tip
//  17 little MCP         18 little PIP   19 little DIP   20 little tip
//
// the camera can be anywhere it sees the keys: calibration learns the direction along the keys and the direction back
// from a few taps, so nothing assumes which way is up in the picture. key positions are in white key widths, the same unit
// as geometry.ts. nothing here reads the Left or Right label a tracker gives a hand: the hand is whichever hand's
// landmarks are passed in. the label means different things by version. the legacy MediaPipe Hands solution labels a hand
// as if the picture were mirrored, so an unmirrored camera swaps the labels. the Hand Landmarker task that replaced it in
// March 2023 labels the player's own hands, so a mirrored picture swaps them.
//
// one known limit: the fit is for the surface the taps were made on, the tops of the white keys. a black key's top is
// about 12 mm higher, so the camera sees a fingertip on it pushed outwards. with a tip at the middle of each of the 36
// black keys of an 88-key range, our camera models 450 to 700 mm above the keys read 11 to 21 of them as the white key
// beside them and two low cameras 24 and 28 or more, up to 1.26 white keys off. so fingerOn gives a black key no
// verdict while another tip is less than 1.3 white keys from its middle. reading black keys properly needs a second
// map, fitted from taps on black key tops, which is not built.
import { BLACK_WIDTH, keyBox, rangeWidth } from "./geometry";
import { isBlackKey, noteLabel, type NameOptions } from "./notes";

export interface Landmark {
  x: number;
  y: number;
  z?: number;
}

export const LANDMARK_COUNT = 21;

// piano finger numbers: 1 is the thumb and 5 the little finger, for either hand
export type Finger = 1 | 2 | 3 | 4 | 5;
export const FINGERTIP: Record<Finger, number> = { 1: 4, 2: 8, 3: 12, 4: 16, 5: 20 };
export const FINGER_NAME: Record<Finger, string> = { 1: "thumb", 2: "index finger", 3: "middle finger", 4: "ring finger", 5: "little finger" };
const FINGERS: Finger[] = [1, 2, 3, 4, 5];

// a real white key is about 150 mm long and 23.5 mm wide and a black key covers the far 95 mm of it. so the black keys
// begin about 2.3 white key widths back from the near edge of the white keys
export const BLACK_KEYS_FROM = 2.3;
// a fingertip further back than this is past the keys
export const KEYS_DEPTH = 6.4;

// one calibration tap: the player puts a fingertip on a named white key and the tracker reports where it is. "near" is
// the middle of the front edge of the key, nearest the player. "far" is the back end of the white key, where it meets the
// case, in the middle of the part between the black keys
export interface CalibrationTap {
  note: number;
  edge: "near" | "far";
  at: Landmark;
}

// the size of the picture the landmarks came from, in pixels. landmarks are fractions of the width and of the height, so a
// 16:9 picture has to be put back into pixels before distances in it mean anything
export interface Frame {
  width: number;
  height: number;
}

// how a picture point and a place on the keys relate. the tops of the keys are one flat surface, so any camera that sees
// them (above and in front, slanted so depth is shortened, on the music stand facing the player, mirrored or turned any
// amount) maps them to the picture by a plane projective transform. the fit learns that transform from the taps, so
// nothing assumes which way is up or that pixels are square. a straight-line (affine) fit is not enough: under
// perspective the lines running back along the keys meet towards a vanishing point, which moved the ends of an 88-key
// range by two keys or more in our camera model.
//
// the map runs from the picture to the keys: with u and v the normalised picture point,
// key = (g0 u + g1 v + g2) / w and depth = (g3 u + g4 v + g5) / w where w = g6 u + g7 v + 1
export interface Calibration {
  frame: Frame;
  // pixel = mean + normalised / scale. keys are normalised the same way. normalising keeps the fit well conditioned
  pixelMean: { x: number; y: number };
  pixelScale: number;
  keyMean: { x: number; y: number };
  keyScale: number;
  g: readonly number[];
  lowest: number;
  // the furthest any tap lies from where a fit of the other taps puts it, in white key widths
  worstError: number;
}

export type Calibrated = { ok: true; calibration: Calibration } | { ok: false; reason: string };

type Fit = Pick<Calibration, "frame" | "pixelMean" | "pixelScale" | "keyMean" | "keyScale" | "g">;

// three taps on each edge: the fit has eight numbers so it needs at least four taps and it bends to take in most of one
// bad tap. with six each tap can be checked against a fit of the other five
export const NEAR_TAPS = 3;
export const FAR_TAPS = 3;
// the taps on each edge must cover at least half of the keyboard's width, so an error in one tap cannot tilt the whole fit
export const SPREAD_SHARE = 0.5;
// a tap the other five place further off than this, in white key widths, is refused. a front edge tap made on the key
// beside the one named misses by a whole key and a back end tap made beside a D by 1.15 keys. taps that each wander up
// to a tenth of a key nearly always stay under it: 2 sets of six in 300 went over in each of our camera models (the
// tests check both). the limit: one tap at an end of the keyboard half a key off along the keys passed in 116 of 144
// cases in our camera models (worst error 0.50 to 0.75) and keys near that end were then read up to 0.46 of a key off.
// the threshold cannot come down to catch it: honest taps within a tenth of a key already reach 0.73
export const WORST_ERROR = 0.75;

const finite = (p: Landmark): boolean => Number.isFinite(p.x) && Number.isFinite(p.y);
const px = (f: Frame, p: Landmark): { x: number; y: number } => ({ x: p.x * f.width, y: p.y * f.height });

// the front edge taps go on Cs and the back end taps on Ds, both found by the black keys: a C is just below each pair
// of black keys and a D is between them. a D's back end is the slot between those two black keys, so the finger lands
// in its middle. the back end of the white key either side of a D is 1.15 keys away from it. the two edges never share
// a key: a key mistaken for its neighbour on both of its taps moves the two together and a fit of the other taps bends
// to take them in (with the same Cs on both edges C 4 made on D 4 passed in all 18 of our camera models, with a worst
// error of 0.55). on different keys one mistaken key moves one tap, which the other five catch
const ASK = "Touch the middle of the front edge of a low C, middle C and a high C. Then touch the back end of a low D, the D above middle C and a high D, between the two black keys.";

type P = { x: number; y: number };
function normaliser(points: readonly P[]): { mean: P; scale: number } {
  const mean = { x: points.reduce((a, p) => a + p.x, 0) / points.length, y: points.reduce((a, p) => a + p.y, 0) / points.length };
  const rms = Math.sqrt(points.reduce((a, p) => a + (p.x - mean.x) ** 2 + (p.y - mean.y) ** 2, 0) / points.length);
  return { mean, scale: rms > 0 ? Math.SQRT2 / rms : 0 };
}

// least squares by the normal equations with partial pivoting. null when the taps do not pin the fit down
function solve(rows: readonly number[][], rhs: readonly number[]): number[] | null {
  const n = rows[0]!.length;
  const m = Array.from({ length: n }, (_, i) => [...Array.from({ length: n }, (_, j) => rows.reduce((a, r) => a + r[i]! * r[j]!, 0)), rows.reduce((a, r, k) => a + r[i]! * rhs[k]!, 0)]);
  for (let col = 0; col < n; col++) {
    let pivot = col;
    for (let r = col + 1; r < n; r++) if (Math.abs(m[r]![col]!) > Math.abs(m[pivot]![col]!)) pivot = r;
    if (Math.abs(m[pivot]![col]!) < 1e-9) return null;
    [m[col], m[pivot]] = [m[pivot]!, m[col]!];
    for (let r = 0; r < n; r++) {
      if (r === col) continue;
      const f = m[r]![col]! / m[col]![col]!;
      for (let k = col; k <= n; k++) m[r]![k]! -= f * m[col]![k]!;
    }
  }
  return m.map((row, i) => row[n]! / row[i]!);
}

// the middle of the part of a white key a finger can touch at its back end, between the black keys either side of it.
// for C that is left of the key's front centre and for E right of it
export function backCentre(note: number, lowest: number, highest: number): number {
  const white = keyBox(note, lowest);
  const left = note - 1 >= lowest && isBlackKey(note - 1) ? keyBox(note - 1, lowest).x + BLACK_WIDTH : white.x;
  const right = note + 1 <= highest && isBlackKey(note + 1) ? keyBox(note + 1, lowest).x : white.x + white.width;
  return (left + right) / 2;
}

// the plane projective fit from picture points (in pixels) to places on the keys
function fit(frame: Frame, pixels: readonly P[], keys: readonly P[]): Fit | null {
  const pn = normaliser(pixels);
  const kn = normaliser(keys);
  if (pn.scale === 0 || kn.scale === 0) return null;
  const rows: number[][] = [];
  const rhs: number[] = [];
  pixels.forEach((q, i) => {
    const u = (q.x - pn.mean.x) * pn.scale;
    const v = (q.y - pn.mean.y) * pn.scale;
    const k = (keys[i]!.x - kn.mean.x) * kn.scale;
    const d = (keys[i]!.y - kn.mean.y) * kn.scale;
    rows.push([u, v, 1, 0, 0, 0, -k * u, -k * v]);
    rhs.push(k);
    rows.push([0, 0, 0, u, v, 1, -d * u, -d * v]);
    rhs.push(d);
  });
  const g = solve(rows, rhs);
  return g ? { frame, pixelMean: pn.mean, pixelScale: pn.scale, keyMean: kn.mean, keyScale: kn.scale, g } : null;
}

// fits the picture to the keys. the near-edge taps fix the front edge and the far-end taps fix which way and how far the
// keys run back in this picture. a camera at a slant shortens that distance and the fit takes it as it is
export function calibrate(taps: readonly CalibrationTap[], lowest: number, highest: number, frame: Frame): Calibrated {
  if (!(frame.width > 0 && frame.height > 0)) return { ok: false, reason: "The camera did not say how big its picture is." };
  const near = taps.filter((t) => t.edge === "near");
  const far = taps.filter((t) => t.edge === "far");
  if (near.length < NEAR_TAPS || far.length < FAR_TAPS) return { ok: false, reason: `${ASK} Six taps are needed so the Studio can check each one against the others.` };
  if (taps.some((t) => isBlackKey(t.note))) return { ok: false, reason: "Use white keys for calibration. Their edges are easy to touch." };
  if (!taps.every((t) => finite(t.at))) return { ok: false, reason: "The hand was not seen on one of the taps. Try that key again." };
  const nearKeys = new Set(near.map((t) => t.note));
  const farKeys = new Set(far.map((t) => t.note));
  // two taps on one key leave too few places to fit, which would otherwise be reported as a back end that was not seen
  if (nearKeys.size < near.length || farKeys.size < far.length) return { ok: false, reason: `The same key was touched twice on one edge. ${ASK}` };
  if ([...nearKeys].some((n) => farKeys.has(n))) return { ok: false, reason: `Use different keys for the front edge and the back end. ${ASK}` };
  const range = rangeWidth(lowest, highest);
  const spread = (ts: readonly CalibrationTap[]): number => {
    const xs = ts.map((t) => keyBox(t.note, lowest).centre);
    return Math.max(...xs) - Math.min(...xs);
  };
  if (spread(near) < range * SPREAD_SHARE || spread(far) < range * SPREAD_SHARE) return { ok: false, reason: `The keys touched are too close together. ${ASK}` };
  const keys = taps.map((t) => ({ x: t.edge === "near" ? keyBox(t.note, lowest).centre : backCentre(t.note, lowest, highest), y: t.edge === "near" ? 0 : KEYS_DEPTH }));
  const pixels = taps.map((t) => px(frame, t.at));
  // the back end taps landed on the line of the front edge: depth cannot be told from position along the keys
  const behind = "The back end of the keys was not seen behind their front edge. Touch the back end of three white keys again.";
  const whole = fit(frame, pixels, keys);
  if (!whole) return { ok: false, reason: behind };
  // each tap against a fit of all the others. a tap that names the wrong key or a camera that moved between taps misses
  // by about as far as it is off
  let worstError = 0;
  for (let i = 0; i < taps.length; i++) {
    const others = fit(
      frame,
      pixels.filter((_, j) => j !== i),
      keys.filter((_, j) => j !== i),
    );
    if (!others) return { ok: false, reason: behind };
    const at = toKeys(others, taps[i]!.at);
    worstError = Math.max(worstError, Math.hypot(at.x - keys[i]!.x, at.depth - keys[i]!.y));
  }
  if (!(worstError <= WORST_ERROR)) return { ok: false, reason: "The taps do not line up with the keys named. Keep the camera still and try again." };
  return { ok: true, calibration: { ...whole, lowest, worstError } };
}

// a picture point as a key position (white key widths from the low end) and a depth (white key widths back from the near
// edge). a point beyond the horizon of the keys' surface has no place on them and comes back as NaN
export function toKeys(c: Fit, p: Landmark): { x: number; depth: number } {
  const q = px(c.frame, p);
  const u = (q.x - c.pixelMean.x) * c.pixelScale;
  const v = (q.y - c.pixelMean.y) * c.pixelScale;
  const g = c.g;
  const w = g[6]! * u + g[7]! * v + 1;
  // w is 1 at the middle of the taps, which is on the keys. where it reaches 0 the picture crosses the horizon of the keys'
  // surface
  if (!(w > 1e-9)) return { x: Number.NaN, depth: Number.NaN };
  return { x: (g[0]! * u + g[1]! * v + g[2]!) / w / c.keyScale + c.keyMean.x, depth: (g[3]! * u + g[4]! * v + g[5]!) / w / c.keyScale + c.keyMean.y };
}

const onKeys = (depth: number): boolean => depth >= -0.5 && depth <= KEYS_DEPTH;

// the key under a picture point or null when it is off the keys
export function keyAt(c: Calibration, p: Landmark, highest: number): number | null {
  if (!finite(p)) return null;
  const { x, depth } = toKeys(c, p);
  if (!onKeys(depth)) return null;
  // a black key wins where it is, because it sits above the white keys there
  if (depth >= BLACK_KEYS_FROM) {
    for (let n = c.lowest; n <= highest; n++) {
      if (!isBlackKey(n)) continue;
      const b = keyBox(n, c.lowest);
      if (x >= b.x && x < b.x + b.width) return n;
    }
  }
  for (let n = c.lowest; n <= highest; n++) {
    if (isBlackKey(n)) continue;
    const b = keyBox(n, c.lowest);
    if (x >= b.x && x < b.x + b.width) return n;
  }
  return null;
}

export function validHand(points: readonly Landmark[]): boolean {
  return points.length === LANDMARK_COUNT && points.every((p) => finite(p) && p.x > -0.5 && p.x < 1.5 && p.y > -0.5 && p.y < 1.5);
}

// the key under each fingertip of one hand
export function fingertipKeys(c: Calibration, hand: readonly Landmark[], highest: number): Map<Finger, number | null> {
  const out = new Map<Finger, number | null>();
  for (const f of FINGERS) out.set(f, validHand(hand) ? keyAt(c, hand[FINGERTIP[f]]!, highest) : null);
  return out;
}

// the fingertips on a key and those beside it: on the keys and near its middle without being over it, less than half a
// white key for a white key and 1.3 for a black key. null when the hand cannot be used
function tipsAt(c: Calibration, hand: readonly Landmark[], note: number, highest: number): { over: Finger[]; beside: Finger[] } | null {
  if (!validHand(hand)) return null;
  const centre = keyBox(note, c.lowest).centre;
  // a tip on a raised black key can be read up to 1.26 white keys off it (the limit at the top of this file), so for a
  // black key a tip that far away may still be the one that played
  const reach = isBlackKey(note) ? 1.3 : 0.5;
  const over: Finger[] = [];
  const beside: Finger[] = [];
  for (const f of FINGERS) {
    const tip = hand[FINGERTIP[f]]!;
    if (keyAt(c, tip, highest) === note) {
      over.push(f);
      continue;
    }
    const at = toKeys(c, tip);
    // a tip in front of the keys or past their far end is not playing anything
    if (onKeys(at.depth) && Math.abs(at.x - centre) < reach) beside.push(f);
  }
  return { over, beside };
}

// which finger played a key: the one tip over it, when no other tip is over it or beside it. otherwise nothing and never
// the nearest tip. a wrong verdict is worse than none: a tip on a raised black key can be read on the white key next to it
// (the limit at the top of this file)
const verdict = (tips: { over: Finger[]; beside: Finger[] }): Finger | null => (tips.over.length === 1 && tips.beside.length === 0 ? tips.over[0]! : null);

export function fingerOn(c: Calibration, hand: readonly Landmark[], note: number, highest: number): Finger | null {
  const tips = tipsAt(c, hand, note, highest);
  return tips ? verdict(tips) : null;
}

// what the player is told. the shape and the words always come together, so no colour is needed to tell them apart
export interface FingerFeedback {
  result: "right" | "wrong" | "unsure";
  // the same marks the keyboard uses for right, wrong and not judged
  shape: "disc" | "cross" | "diamond";
  asked: Finger;
  used: Finger | null;
  words: string;
}

export function fingerFeedback(c: Calibration | null, hand: readonly Landmark[] | null, note: number, asked: Finger, highest: number, names: NameOptions): FingerFeedback {
  const key = noteLabel(note, names);
  const ask = `${asked} (${FINGER_NAME[asked]})`;
  const unsure = (why: string): FingerFeedback => ({ result: "unsure", shape: "diamond", asked, used: null, words: `Not checked: ${why}. Use finger ${ask}.` });
  if (!c) return { result: "unsure", shape: "diamond", asked, used: null, words: `Not checked: the camera is not calibrated. Use finger ${ask} for ${key}.` };
  const tips = hand ? tipsAt(c, hand, note, highest) : null;
  if (!tips) return unsure(`the hand was not seen on ${key}`);
  const used = verdict(tips);
  if (used === null) return unsure(tips.over.length + tips.beside.length > 1 ? `more than one fingertip was on or beside ${key}` : `no fingertip was found on ${key}`);
  if (used === asked) return { result: "right", shape: "disc", asked, used, words: `Correct finger: ${ask} on ${key}.` };
  return { result: "wrong", shape: "cross", asked, used, words: `Use finger ${ask} for ${key}. You used ${used} (${FINGER_NAME[used]}).` };
}
