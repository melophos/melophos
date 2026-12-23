// the hub's own reading of a profile, copied from the firmware so the Studio refuses exactly what the hub refuses and in
// the hub's words: firmware/lib/jsonlite/jsonlite.cpp (the JSON reader), firmware/lib/profile/profile.cpp (the fields,
// the cross checks and the LED count) and firmware/lib/keymap and fretmap (how LEDs are counted). it reads bytes, as the
// hub does, so a limit in bytes is the same limit here.
//
// one difference is on purpose. the hub refuses a number with more than six decimal places. here such a number on a
// measurement (the key width and the LED density) is rounded to six instead, because a width worked out as 164/7 is
// ordinary input and the hub keeps widths to 0.01 mm anyway. the line that is sent carries the rounded number, so the
// hub reads the same value that was checked here. anywhere else such a number is refused where the hub's reader
// refuses it, before any field rule, so 21.0000004 in frets is never rounded into 21 and the words are the hub's.
// the line also leaves out the "$schema" field, which is for editors and which the hub ignores.
import { leftEdge, whiteKeysBelow } from "./geometry";
import { isBlackKey } from "./notes";

export const PROFILE_JSON_BYTES = 1024;
export const KEY_LEDS_MAX = 180;
export const FRET_LEDS_MAX = 150;
const ID_MAX = 32;
const NAME_MAX = 64;
const MAX_STRINGS = 8;
const MAX_FRETS = 36;
const OFFSET_MAX = 32;
// JsonLimits in profile.cpp: strings up to 95 bytes, the reader's most, reach the field checks
const MAX_DEPTH = 4;
const MAX_STRING = 95;
const MAX_ARRAY = MAX_STRINGS + 1;
const PATH_MAX = 64;
// the C buffers a string is copied into, with room for the ending NUL
const KEY_CAP = 48;
const VALUE_CAP = 96;
const MAX_WHOLE = 2 ** 53;
export const DECIMALS = 6;

export interface HubProfile {
  id: string;
  name: string;
  type: "keyboard" | "fretboard";
  layout: "per-key" | "strip" | "grid";
  lowest: number;
  highest: number;
  // 2350 is 23.5 mm and 1440 is 144 LEDs a metre, as the hub stores them
  whiteKeyCentiMm: number;
  densityDeciPerM: number;
  offset: number;
  reversed: boolean;
  serpentine: boolean;
  roomLightsDdp: boolean;
  strings: number[];
  frets: number;
}

export type Read = { ok: true; profile: HubProfile; line: string; rounded: boolean } | { ok: false; message: string };

type Kind = "string" | "number" | "bool" | "null";

// the fields a profile has set, as profile.cpp marks them
const ID = 1 << 0;
const NAME = 1 << 1;
const TYPE = 1 << 2;
const LOWEST = 1 << 3;
const HIGHEST = 1 << 4;
const WHITE_KEY = 1 << 5;
const STRINGS = 1 << 6;
const FRETS = 1 << 7;
const LAYOUT = 1 << 8;
const DENSITY = 1 << 9;
const OFFSET = 1 << 10;
const REVERSED = 1 << 11;
const SERPENTINE = 1 << 12;
const SCHEMA_REF = 1 << 13;
const NOTES = 1 << 14;
const GEOMETRY = 1 << 15;
const LEDS = 1 << 16;
const ROOM_LIGHTS = 1 << 17;
const ROOM_LIGHTS_DDP = 1 << 18;

// what a field holds, for the sentence that names a value of the wrong kind
type Want = "text" | "number" | "bool" | "object" | "notes";
const WORDS: Record<Want, string> = { text: "text", number: "a number", bool: "true or false", object: "an object", notes: "a list of notes" };

// every field the schema has. a path that is not here is an unknown field
const FIELDS: Record<string, { bit: number; want: Want }> = {
  $schema: { bit: SCHEMA_REF, want: "text" },
  id: { bit: ID, want: "text" },
  name: { bit: NAME, want: "text" },
  type: { bit: TYPE, want: "text" },
  notes: { bit: NOTES, want: "object" },
  "notes.lowest": { bit: LOWEST, want: "number" },
  "notes.highest": { bit: HIGHEST, want: "number" },
  geometry: { bit: GEOMETRY, want: "object" },
  "geometry.white_key_mm": { bit: WHITE_KEY, want: "number" },
  strings: { bit: STRINGS, want: "notes" },
  frets: { bit: FRETS, want: "number" },
  leds: { bit: LEDS, want: "object" },
  "leds.layout": { bit: LAYOUT, want: "text" },
  "leds.density_per_m": { bit: DENSITY, want: "number" },
  "leds.offset": { bit: OFFSET, want: "number" },
  "leds.reversed": { bit: REVERSED, want: "bool" },
  "leds.serpentine": { bit: SERPENTINE, want: "bool" },
  room_lights: { bit: ROOM_LIGHTS, want: "object" },
  "room_lights.ddp": { bit: ROOM_LIGHTS_DDP, want: "bool" },
};
const SCHEMA_REF_MAX = 80;

const isWhole = (v: number): boolean => v === Math.floor(v);
// the hub's reader stops on these before any field rule, so the words come first on a whole-number field
const TOO_MANY_DECIMALS = "a number has too many decimal places";
// the measurements a number with more than six decimal places is rounded on. every other field refuses one
const ROUNDED_FIELDS = new Set(["geometry.white_key_mm", "leds.density_per_m"]);
// lround for the positive values it is used on
const lround = (v: number): number => Math.round(v);

// the text here is a string of bytes, one character for each byte, so lengths and limits count bytes as the hub does
function toBytes(text: string): string {
  let out = "";
  for (const b of new TextEncoder().encode(text)) out += String.fromCharCode(b);
  return out;
}
const fromBytes = (bytes: string): string => new TextDecoder().decode(Uint8Array.from(bytes, (c) => c.charCodeAt(0)));

function validId(s: string): boolean {
  if (s.length === 0 || s.length > ID_MAX) return false;
  let dashBefore = true;
  for (const c of s) {
    const alnum = (c >= "a" && c <= "z") || (c >= "0" && c <= "9");
    if (alnum) dashBefore = false;
    else if (c === "-" && !dashBefore) dashBefore = true;
    else return false;
  }
  return !dashBefore;
}

// printable ASCII without " or \, 1 to max characters
function printable(s: string, max: number): boolean {
  if (s.length === 0 || s.length > max) return false;
  for (let i = 0; i < s.length; i++) {
    const c = s.charCodeAt(i);
    if (c < 0x20 || c > 0x7e || c === 0x22 || c === 0x5c) return false;
  }
  return true;
}

class ProfileSink {
  p: HubProfile = { id: "", name: "", type: "keyboard", layout: "per-key", lowest: 0, highest: 0, whiteKeyCentiMm: 0, densityDeciPerM: 0, offset: 0, reversed: false, serpentine: false, roomLightsDdp: false, strings: [], frets: 0 };
  seen = 0;
  error = "";

  // an object or a list is marked as seen even when empty, as the schema sees it: "strings":[] is a strings field
  container(path: string, list: boolean): boolean {
    if (path === "") return !list || this.fail("a profile must be a JSON object");
    // a list or an object inside strings is not a note
    if (path.startsWith("strings[")) return this.fail("strings must be a list of notes");
    const r = FIELDS[path];
    if (!r) return this.unknown(path);
    if (!this.mark(r.bit, path)) return false;
    if (r.want !== (list ? "notes" : "object")) return this.typeError(path, WORDS[r.want]);
    return true;
  }

  leaf(path: string, kind: Kind, text: string, num: number, flag: boolean): boolean {
    const p = this.p;
    if (path === "") return this.fail("a profile must be a JSON object");
    if (path.startsWith("strings[")) return this.note(path, kind, num);
    const r = FIELDS[path];
    if (!r) return this.unknown(path);
    if (!this.mark(r.bit, path)) return false;
    const want: Kind = r.want === "text" ? "string" : r.want === "bool" ? "bool" : "number";
    if (kind !== want || r.want === "object" || r.want === "notes") return this.typeError(path, WORDS[r.want]);
    switch (r.bit) {
      case SCHEMA_REF:
        // not stored: held to the schema's rule so a file the schema refuses is refused here too
        return printable(text, SCHEMA_REF_MAX) || this.fail('$schema must be 1 to 80 printable ASCII characters other than " and \\');
      case ID:
        if (!validId(text)) return this.fail("id must be 1 to 32 lowercase letters or digits joined by single dashes");
        p.id = text;
        return true;
      case NAME:
        if (!printable(text, NAME_MAX)) return this.fail('name must be 1 to 64 printable ASCII characters other than " and \\');
        p.name = text;
        return true;
      case TYPE:
        if (text !== "keyboard" && text !== "fretboard") return this.fail("type must be keyboard or fretboard");
        p.type = text;
        return true;
      case LOWEST:
        return this.midi(path, num, (v) => (p.lowest = v));
      case HIGHEST:
        return this.midi(path, num, (v) => (p.highest = v));
      case WHITE_KEY:
        if (num < 5 || num > 50) return this.fail("geometry.white_key_mm must be between 5 and 50");
        p.whiteKeyCentiMm = lround(num * 100);
        return true;
      case FRETS:
        if (num < 1 || num > MAX_FRETS || !isWhole(num)) return this.fail("frets must be a whole number from 1 to 36");
        p.frets = num;
        return true;
      case LAYOUT:
        if (text !== "per-key" && text !== "strip" && text !== "grid") return this.fail("leds.layout must be per-key, strip or grid");
        p.layout = text;
        return true;
      case DENSITY:
        if (num < 10 || num > 300) return this.fail("leds.density_per_m must be between 10 and 300");
        p.densityDeciPerM = lround(num * 10);
        return true;
      case OFFSET:
        if (num < 0 || num > OFFSET_MAX || !isWhole(num)) return this.fail("leds.offset must be a whole number from 0 to 32");
        p.offset = num;
        return true;
      case REVERSED:
        p.reversed = flag;
        return true;
      case SERPENTINE:
        p.serpentine = flag;
        return true;
      case ROOM_LIGHTS_DDP:
        p.roomLightsDdp = flag;
        return true;
      default:
        return this.unknown(path);
    }
  }

  // one note of strings, which must land at the next free index of the list already seen
  private note(path: string, kind: Kind, num: number): boolean {
    let d = 8;
    let index = 0;
    while (d < path.length && path[d]! >= "0" && path[d]! <= "9" && index <= MAX_STRINGS) index = index * 10 + (path.charCodeAt(d++) - 48);
    if (d === 8 || path[d] !== "]" || d + 1 !== path.length || !(this.seen & STRINGS) || index !== this.p.strings.length) return this.fail("strings must be a list of notes");
    if (index >= MAX_STRINGS) return this.fail("strings may hold at most 8 notes");
    if (kind !== "number" || num < 0 || num > 127 || !isWhole(num)) return this.fail("strings must be whole MIDI notes from 0 to 127");
    this.p.strings.push(num);
    return true;
  }

  private unknown(path: string): false {
    return this.fail(`unknown field ${path.slice(0, 40)}`);
  }
  private fail(m: string): false {
    this.error = m.slice(0, 95);
    return false;
  }
  // the reader refuses a key given twice, so this only holds the rule as profile.cpp does
  private mark(bit: number, path: string): boolean {
    if (this.seen & bit) return this.fail(`${path.slice(0, 40)} appears twice`);
    this.seen |= bit;
    return true;
  }
  private typeError(path: string, want: string): false {
    return this.fail(`${path.slice(0, 40)} must be ${want}`);
  }
  private midi(path: string, num: number, set: (v: number) => void): boolean {
    if (num < 0 || num > 127 || !isWhole(num)) return this.fail(`${path.slice(0, 40)} must be a whole MIDI note from 0 to 127`);
    set(num);
    return true;
  }
}

// a number's digits rounded to six decimal places, half away from zero, as text the hub reads
function roundDigits(whole: string, fraction: string): { whole: string; fraction: string } {
  let w = whole;
  let f = fraction.slice(0, DECIMALS);
  if (fraction.charCodeAt(DECIMALS) - 48 >= 5) {
    const digits = (w + f).split("");
    let i = digits.length - 1;
    for (; i >= 0 && digits[i] === "9"; i--) digits[i] = "0";
    if (i >= 0) digits[i] = String.fromCharCode(digits[i]!.charCodeAt(0) + 1);
    else digits.unshift("1");
    w = digits.slice(0, digits.length - DECIMALS).join("");
    f = digits.slice(-DECIMALS).join("");
  }
  return { whole: w, fraction: f.replace(/0+$/, "") };
}

class Walker {
  private at = 0;
  private path = "";
  private error = "";
  out = "";
  rounded = false;

  constructor(
    private readonly text: string,
    private readonly sink: ProfileSink,
  ) {}

  run(): string | null {
    if (!this.value(0)) return this.error || "not valid JSON";
    this.skip();
    if (this.at !== this.text.length) return "extra content after the document";
    return null;
  }

  private fail(message: string): false {
    if (!this.error) this.error = message.slice(0, 79);
    return false;
  }
  private peek(): string {
    return this.text[this.at] ?? "";
  }
  private skip(): void {
    while (this.at < this.text.length && " \t\n\r".includes(this.text[this.at]!)) this.at++;
  }
  private literal(word: string): boolean {
    if (!this.text.startsWith(word, this.at)) return this.fail("not valid JSON");
    this.at += word.length;
    this.out += word;
    return true;
  }

  // the bytes between the quotes. cap is the size of the C buffer it goes into
  private string(cap: number): string | null {
    this.at++;
    const start = this.at;
    let n = 0;
    while (this.at < this.text.length && this.text[this.at] !== '"') {
      const c = this.text.charCodeAt(this.at);
      if (c < 0x20) return (this.fail("control character inside a string"), null);
      if (c === 0x5c) return (this.fail("string escapes are not supported"), null);
      if (n >= MAX_STRING || n + 1 >= cap) return (this.fail("a string is too long"), null);
      n++;
      this.at++;
    }
    if (this.at >= this.text.length) return (this.fail("a string is not closed"), null);
    const s = this.text.slice(start, this.at);
    this.at++;
    return s;
  }

  private digits(): string {
    const start = this.at;
    while (this.at < this.text.length && this.text[this.at]! >= "0" && this.text[this.at]! <= "9") this.at++;
    return this.text.slice(start, this.at);
  }

  // the whole part counted exactly, as the hub does, so 2^53 + 1 is too large and not rounded down
  private wholeValue(whole: string): number | null {
    let value = 0;
    for (const ch of whole) {
      const digit = ch.charCodeAt(0) - 48;
      if (value > Math.floor((MAX_WHOLE - digit) / 10)) return (this.fail("a number is too large"), null);
      value = value * 10 + digit;
    }
    return value;
  }

  private number(): number | null {
    const negative = this.peek() === "-";
    if (negative) this.at++;
    // JSON allows no digit after a leading 0: 012 is not twelve
    if (this.text.length - this.at >= 2 && this.text[this.at] === "0" && this.text[this.at + 1]! >= "0" && this.text[this.at + 1]! <= "9") return (this.fail("not valid JSON"), null);
    let whole = this.digits();
    if (whole.length === 0) return (this.fail("not valid JSON"), null);
    if (this.wholeValue(whole) === null) return null;
    let fraction: string | null = null;
    if (this.peek() === ".") {
      this.at++;
      fraction = this.digits();
      if (fraction.length === 0) return (this.fail("not valid JSON"), null);
    }
    if (this.peek() === "e" || this.peek() === "E") return (this.fail("exponent numbers are not supported"), null);
    if (fraction !== null && fraction.length > DECIMALS) {
      // only a measurement is rounded. the hub's reader refuses every other such number here, before any field rule
      if (!ROUNDED_FIELDS.has(this.path)) return (this.fail(TOO_MANY_DECIMALS), null);
      ({ whole, fraction } = roundDigits(whole, fraction));
      this.rounded = true;
    }
    // the value as the hub works it out from the digits it is sent: the whole part, then each decimal place in turn
    const value = this.wholeValue(whole);
    if (value === null) return null;
    let part = 0;
    let scale = 0.1;
    for (const ch of fraction ?? "") {
      part += (ch.charCodeAt(0) - 48) * scale;
      scale /= 10;
    }
    this.out += `${negative ? "-" : ""}${whole}${fraction ? `.${fraction}` : ""}`;
    return negative ? -(value + part) : value + part;
  }

  private emit(kind: Kind, text: string, num: number, flag: boolean): boolean {
    return this.sink.leaf(this.path, kind, text, num, flag) || this.fail("the value was refused");
  }

  private value(depth: number): boolean {
    if (depth > MAX_DEPTH) return this.fail("the document is nested too deeply");
    this.skip();
    if (this.at >= this.text.length) return this.fail("the document ends too early");
    const c = this.peek();
    if (c === "{") return this.object(depth);
    if (c === "[") return this.array(depth);
    if (c === '"') {
      const s = this.string(VALUE_CAP);
      if (s === null) return false;
      this.out += `"${s}"`;
      return this.emit("string", s, 0, false);
    }
    if (c === "t") return this.literal("true") && this.emit("bool", "", 0, true);
    if (c === "f") return this.literal("false") && this.emit("bool", "", 0, false);
    if (c === "n") return this.literal("null") && this.emit("null", "", 0, false);
    const num = this.number();
    if (num === null) return false;
    return this.emit("number", "", num, false);
  }

  // tells the sink a container begins here, before anything inside it
  private open(list: boolean): boolean {
    this.at++;
    this.out += list ? "[" : "{";
    this.skip();
    if (!this.sink.container(this.path, list)) return this.fail("the value was refused");
    return true;
  }

  // true when key already names a field of the object whose members begin at from, before to. every quote opens or
  // closes a string as no escapes are read. a key is the first string after the opening or after a comma at the
  // object's own level
  private repeated(from: number, to: number, key: string): boolean {
    let depth = 0;
    let atKey = true;
    for (let q = from; q < to; q++) {
      const c = this.text[q];
      if (c === '"') {
        const s = ++q;
        while (q < to && this.text[q] !== '"') q++;
        if (depth === 0 && atKey && this.text.slice(s, q) === key) return true;
        atKey = atKey && depth !== 0;
      } else if (c === "{" || c === "[") depth++;
      else if (c === "}" || c === "]") depth--;
      else if (c === "," && depth === 0) atKey = true;
    }
    return false;
  }

  private object(depth: number): boolean {
    if (!this.open(false)) return false;
    if (this.peek() === "}") {
      this.at++;
      this.out += "}";
      return true;
    }
    const base = this.path;
    const members = this.at;
    let wrote = false;
    for (;;) {
      this.skip();
      if (this.peek() !== '"') return this.fail("an object key is missing");
      const keyAt = this.at;
      const key = this.string(KEY_CAP);
      if (key === null) return false;
      // an empty key adds nothing to the path and a dot or a bracket reads as a step into another field: either would
      // reach the field checks as a path the document does not have
      if (key === "") return this.fail("a field name is empty");
      if (/[.[\]]/.test(key)) return this.fail("a field name has a character that is not allowed");
      if (base.length + key.length + (base ? 1 : 0) + 1 > PATH_MAX) return this.fail("a field name path is too long");
      this.path = base ? `${base}.${key}` : key;
      // a key given twice would reach the field checks twice
      if (this.repeated(members, keyAt, key)) return this.fail(`${this.path.slice(0, 60)} appears twice`);
      this.skip();
      if (this.peek() !== ":") return this.fail("a colon is missing");
      this.at++;
      const mark = this.out.length;
      this.out += `${wrote ? "," : ""}"${key}":`;
      if (!this.value(depth + 1)) return false;
      if (this.path === "$schema") this.out = this.out.slice(0, mark);
      else wrote = true;
      this.path = base;
      this.skip();
      if (this.peek() === ",") {
        this.at++;
        continue;
      }
      if (this.peek() === "}") {
        this.at++;
        this.out += "}";
        return true;
      }
      return this.fail("an object is not closed");
    }
  }

  private array(depth: number): boolean {
    if (!this.open(true)) return false;
    if (this.peek() === "]") {
      this.at++;
      this.out += "]";
      return true;
    }
    const base = this.path;
    for (let index = 0; ; index++) {
      if (index >= MAX_ARRAY) return this.fail("an array has too many items");
      const suffix = `[${index}]`;
      if (base.length + suffix.length + 1 > PATH_MAX) return this.fail("a field name path is too long");
      this.path = base + suffix;
      if (index > 0) this.out += ",";
      if (!this.value(depth + 1)) return false;
      this.path = base;
      this.skip();
      if (this.peek() === ",") {
        this.at++;
        continue;
      }
      if (this.peek() === "]") {
        this.at++;
        this.out += "]";
        return true;
      }
      return this.fail("an array is not closed");
    }
  }
}

const f32 = Math.fround;

// the LEDs a profile needs, offset included (profileLedCount in profile.cpp): fretmap.cpp's count for a fretboard and
// keymap.cpp's for a keyboard, step by step in the hub's 32 bit floats so a profile on the edge gets the hub's answer.
// a strip runs from the left edge of the lowest key to the right edge of a white highest key or the centre line of a
// black one: the hub adds no margin above a black highest key
export function hubLedCount(p: HubProfile): number {
  if (p.type === "fretboard") {
    const usable = p.strings.length >= 1 && p.strings.length <= MAX_STRINGS && p.frets >= 1;
    return usable ? p.offset + p.strings.length * p.frets : 0;
  }
  if (p.layout !== "strip") return p.highest - p.lowest + 1 + p.offset;
  if (p.densityDeciPerM === 0) return 0;
  const whiteKeyMm = f32(p.whiteKeyCentiMm / 100);
  const widthMm = f32(f32((whiteKeysBelow(p.highest) + (isBlackKey(p.highest) ? 0 : 1)) * whiteKeyMm) - f32(leftEdge(p.lowest) * whiteKeyMm));
  const pitchMm = f32(1000 / f32(p.densityDeciPerM / 10));
  return Math.ceil(f32(widthMm / pitchMm)) + p.offset;
}

// the checks that need several fields at once (crossCheck in profile.cpp)
function crossCheck(p: HubProfile): string | null {
  if (p.type === "keyboard") {
    if (p.lowest > p.highest) return "notes.lowest must not be above notes.highest";
    if (p.layout === "grid") return "a keyboard cannot use the grid layout";
    if (p.whiteKeyCentiMm === 0) return "a keyboard needs geometry.white_key_mm";
    if (p.layout === "strip" && p.densityDeciPerM === 0) return "the strip layout needs leds.density_per_m";
    const leds = hubLedCount(p);
    if (leds < 1 || leds > KEY_LEDS_MAX) return `the profile needs more LEDs than the hub can drive (${KEY_LEDS_MAX})`;
  } else {
    if (p.strings.length === 0 || p.frets === 0) return "a fretboard needs strings and frets";
    if (p.layout !== "grid") return "a fretboard must use the grid layout";
    const leds = hubLedCount(p);
    if (leds < 1 || leds > FRET_LEDS_MAX) return `the grid needs more LEDs than the hub can drive (${FRET_LEDS_MAX})`;
  }
  return null;
}

// reads a profile as the hub's parseProfile does. on success it also gives the one line to send
export function readProfile(text: string): Read {
  const bytes = toBytes(text);
  if (bytes.length === 0) return { ok: false, message: "the document is empty" };
  const sink = new ProfileSink();
  const walker = new Walker(bytes, sink);
  const walked = walker.run();
  if (walked !== null) return { ok: false, message: fromBytes(sink.error || walked) };
  const need = ID | NAME | TYPE | LAYOUT;
  if ((sink.seen & need) !== need) return { ok: false, message: "a profile needs id, name, type and leds.layout" };
  const p = sink.p;
  if (p.type === "keyboard") {
    if (!(sink.seen & LOWEST) || !(sink.seen & HIGHEST) || !(sink.seen & WHITE_KEY)) return { ok: false, message: "a keyboard needs notes.lowest, notes.highest and geometry.white_key_mm" };
    if (sink.seen & (STRINGS | FRETS | SERPENTINE)) return { ok: false, message: "strings, frets and serpentine belong to a fretboard" };
  } else {
    if (!(sink.seen & STRINGS) || !(sink.seen & FRETS)) return { ok: false, message: "a fretboard needs strings and frets" };
    if (sink.seen & (NOTES | GEOMETRY)) return { ok: false, message: "notes and geometry belong to a keyboard" };
  }
  if (p.layout === "strip" && !(sink.seen & DENSITY)) return { ok: false, message: "the strip layout needs leds.density_per_m" };
  const why = crossCheck(p);
  if (why) return { ok: false, message: why };
  return { ok: true, profile: { ...p, id: fromBytes(p.id), name: fromBytes(p.name) }, line: fromBytes(walker.out), rounded: walker.rounded };
}

export const lineBytes = (line: string): number => new TextEncoder().encode(line).length;
