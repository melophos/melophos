import { readFileSync, readdirSync } from "node:fs";
import { describe, expect, it } from "vitest";
import { PROFILE_BYTES, ProfileClient, UNREADABLE, checkProfile, command, overLimit, readList, type HubReply, type LineTransport } from "./hub-profiles";
import { HUB_PROFILES_MAX, HUB_WORDS } from "../tests/hub-words";
import { hubLedCount, readProfile, type HubProfile } from "./hub-reader";

const DIR = new URL("../../profiles/", import.meta.url);
const read = (name: string): string => readFileSync(new URL(name, DIR), "utf8");
const shipped = readdirSync(DIR).filter((f) => f.endsWith(".json") && f !== "schema.json");
const invalid = readdirSync(new URL("invalid/", DIR)).filter((f) => f.endsWith(".json"));

// profiles/invalid/expected.tsv, one line a file: its name, the schema's reason, then a phrase the hub's message contains
const EXPECTED = new Map<string, string>(
  read("invalid/expected.tsv")
    .split("\n")
    .filter((l) => l.trim() !== "" && !l.startsWith("#"))
    .map((l) => {
      const [file = "", , phrase = ""] = l.split("\t");
      return [`${file}.json`, phrase] as const;
    }),
);

// the files the hub refuses as they are that the Studio sends in a form the hub takes, on purpose: a number with more
// than six decimal places goes rounded to six. the document goes without the spaces that made it too long
const NORMALISED = new Set(["decimal-places.json", "too-large.json"]);

const keyboard = (over: Record<string, unknown> = {}): Record<string, unknown> => ({ id: "keys", name: "Keys", type: "keyboard", notes: { lowest: 21, highest: 108 }, geometry: { white_key_mm: 23.5 }, leds: { layout: "per-key" }, ...over });
const fretboard = (over: Record<string, unknown> = {}): Record<string, unknown> => ({ id: "frets", name: "Frets", type: "fretboard", strings: [40, 45, 50, 55, 59, 64], frets: 22, leds: { layout: "grid" }, ...over });
const refusal = (text: string): string => {
  const r = checkProfile(text);
  return r.ok ? "accepted" : r.message;
};

describe("the profile check reads a file as the hub does", () => {
  it("accepts every shipped profile", () => {
    expect(shipped.length).toBeGreaterThanOrEqual(5);
    for (const f of shipped) {
      const r = checkProfile(read(f));
      expect(r, f).toMatchObject({ ok: true, rounded: false });
      if (!r.ok) continue;
      const { $schema: _schema, ...rest } = JSON.parse(read(f)) as Record<string, unknown>;
      expect(JSON.parse(r.line), f).toEqual(rest);
    }
  });

  it("refuses every file of the invalid corpus in the hub's words", () => {
    expect(EXPECTED.size).toBeGreaterThanOrEqual(49);
    expect([...invalid].sort()).toEqual([...EXPECTED.keys()].sort());
    const wrong: string[] = [];
    for (const f of invalid) {
      if (NORMALISED.has(f)) continue;
      const r = checkProfile(read(`invalid/${f}`));
      if (r.ok || !r.message.includes(EXPECTED.get(f)!)) wrong.push(`${f}: ${r.ok ? "accepted" : r.message}`);
    }
    expect(wrong).toEqual([]);
  });

  it("sends the two files the hub refuses only for their form in a form it takes", () => {
    for (const f of NORMALISED) {
      expect(EXPECTED.has(f), f).toBe(true);
      const r = checkProfile(read(`invalid/${f}`));
      expect(r.ok, f).toBe(true);
      // the line sent needs no change of its own: the hub's reader takes it as it is
      if (r.ok) expect(checkProfile(r.line), f).toEqual({ ...r, rounded: false });
    }
    const rounded = checkProfile(read("invalid/decimal-places.json"));
    if (rounded.ok) expect(rounded.line).toContain('"white_key_mm":23.5}');
  });

  it("holds names to printable ASCII and every string to no escapes and no control characters", () => {
    const name = 'name must be 1 to 64 printable ASCII characters other than " and \\';
    expect(refusal(JSON.stringify(keyboard({ name: "Flügel" })))).toBe(name);
    expect(refusal(JSON.stringify(keyboard({ name: "x".repeat(65) })))).toBe(name);
    expect(refusal(JSON.stringify(keyboard({ name: "" })))).toBe(name);
    expect(refusal(JSON.stringify(keyboard({ name: "x".repeat(64) })))).toBe("accepted");
    expect(refusal(JSON.stringify(keyboard({ name: "The 'grand' piano #1 [left]" })))).toBe("accepted");
    expect(refusal(JSON.stringify(keyboard({ name: "a\tb" })))).toBe("string escapes are not supported");
    expect(refusal(JSON.stringify(keyboard({ name: "a\tb" })).replace("\\t", "\t"))).toBe("control character inside a string");
    expect(refusal(JSON.stringify(keyboard({ $schema: "https://example.org/a/b" })).replace("a/b", "a\\/b"))).toBe("string escapes are not supported");
    // the "$schema" field is not sent but is held to the schema's rule, as the hub holds it
    expect(refusal(JSON.stringify(keyboard({ $schema: "s".repeat(80) })))).toBe("accepted");
    expect(refusal(JSON.stringify(keyboard({ $schema: "s".repeat(81) })))).toBe('$schema must be 1 to 80 printable ASCII characters other than " and \\');
    // up to 95 bytes a string reaches the field rule. past that the hub's reader stops before any field rule
    expect(refusal(JSON.stringify(keyboard({ $schema: "s".repeat(95) })))).toBe('$schema must be 1 to 80 printable ASCII characters other than " and \\');
    expect(refusal(JSON.stringify(keyboard({ $schema: "s".repeat(96) })))).toBe("a string is too long");
    // a key goes into a 48-byte buffer with its ending NUL, so 47 bytes reach the field rule and 48 do not
    expect(refusal(JSON.stringify(keyboard({ ["k".repeat(47)]: 1 })))).toBe(`unknown field ${"k".repeat(40)}`);
    expect(refusal(JSON.stringify(keyboard({ ["k".repeat(48)]: 1 })))).toBe("a string is too long");
  });

  it("reads numbers as the hub does", () => {
    const frets = (n: string): string => JSON.stringify(fretboard()).replace('"frets":22', `"frets":${n}`);
    expect(refusal(frets("9007199254740993"))).toBe("a number is too large");
    expect(refusal(frets("9007199254740992"))).toBe("frets must be a whole number from 1 to 36");
    expect(refusal(frets("2e1"))).toBe("exponent numbers are not supported");
    expect(refusal(frets("22.0"))).toBe("accepted");
    expect(refusal(frets("+22"))).toBe("not valid JSON");
    // JSON has no leading zeros and the hub holds to that
    expect(refusal(frets("022"))).toBe("not valid JSON");
    expect(refusal(frets("0"))).toBe("frets must be a whole number from 1 to 36");
  });

  it("rounds a number with more than six decimal places to six instead of refusing it", () => {
    const wide = checkProfile(JSON.stringify(keyboard({ geometry: { white_key_mm: 164 / 7 } })));
    expect(wide).toMatchObject({ ok: true, rounded: true });
    if (wide.ok) expect(wide.line).toContain('"white_key_mm":23.428571}');
    // rounding can bring a number into range and the line then says so
    const five = checkProfile(JSON.stringify(keyboard({ geometry: { white_key_mm: 4.9999999 } })));
    expect(five).toMatchObject({ ok: true, rounded: true });
    if (five.ok) expect(five.line).toContain('"white_key_mm":5}');
    expect(refusal(JSON.stringify(keyboard({ geometry: { white_key_mm: 4.9999994 } })))).toBe("geometry.white_key_mm must be between 5 and 50");
    expect(refusal(JSON.stringify(keyboard({ geometry: { white_key_mm: 50.0000004 } })))).toBe("accepted");
    expect(refusal(JSON.stringify(keyboard({ geometry: { white_key_mm: 50.0000005 } })))).toBe("geometry.white_key_mm must be between 5 and 50");
    expect(checkProfile(read("piano-61.json"))).toMatchObject({ ok: true, rounded: false });
  });

  it("refuses a number with more than six decimal places on a whole-number field, as the hub does", () => {
    // rounding would turn these into whole numbers the field takes, but the hub refuses them as sent and so does the schema
    const decimals = "a number has too many decimal places";
    const frets = (n: string): string => JSON.stringify(fretboard()).replace('"frets":22', `"frets":${n}`);
    expect(refusal(frets("21.9999999"))).toBe(decimals);
    expect(refusal(frets("21.0000004"))).toBe(decimals);
    expect(refusal(frets("21.0000000"))).toBe(decimals);
    expect(refusal(frets("21.000000"))).toBe("accepted");
    expect(refusal(JSON.stringify(fretboard()).replace("[40,", "[40.0000004,"))).toBe(decimals);
    expect(refusal(JSON.stringify(keyboard()).replace('"lowest":21', '"lowest":21.0000004'))).toBe(decimals);
    expect(refusal(JSON.stringify(keyboard()).replace('"highest":108', '"highest":107.9999999'))).toBe(decimals);
    expect(refusal(JSON.stringify(keyboard({ leds: { layout: "per-key", offset: 1 } })).replace('"offset":1', '"offset":1.0000004'))).toBe(decimals);
    // a measurement keeps its rounding
    expect(refusal(JSON.stringify(keyboard()).replace('"white_key_mm":23.5', '"white_key_mm":23.5000004'))).toBe("accepted");
    // the hub's reader refuses before any field rule, so a field that is unknown, of the wrong type or past a limit
    // gets the same words
    expect(refusal(JSON.stringify(keyboard()).replace('"lowest":21', '"x":9.9999999,"lowest":21'))).toBe(decimals);
    expect(refusal(JSON.stringify(keyboard()).replace('"layout":"per-key"', '"layout":23.4999995'))).toBe(decimals);
    expect(refusal(JSON.stringify(keyboard({ leds: { layout: "per-key", serpentine: false } })).replace('"serpentine":false', '"serpentine":23.4999995'))).toBe(decimals);
    expect(refusal(JSON.stringify(fretboard({ strings: [40, 45, 50, 55, 59, 64, 1, 2] })).replace("2]", "2,60.1234567]"))).toBe(decimals);
  });

  it("counts LEDs as the hub does, after rounding the key width to 0.01 mm and the density to 0.1 a metre", () => {
    const strip = (white_key_mm: number, density_per_m: number): string => JSON.stringify(keyboard({ geometry: { white_key_mm }, leds: { layout: "strip", density_per_m } }));
    // 88 keys are 52 white keys: 1222 mm at 23.5 mm. 147.25 a metre is stored as 147.3, which needs 181 LEDs
    expect(refusal(strip(23.5, 147.2))).toBe("accepted");
    expect(refusal(strip(23.5, 147.25))).toBe("the profile needs more LEDs than the hub can drive (180)");
    // 24.0384 mm is stored as 24.04 mm, which needs 181 LEDs at 144 a metre where 24.0384 would need 180
    expect(refusal(strip(24.03, 144))).toBe("accepted");
    expect(refusal(strip(24.0384, 144))).toBe("the profile needs more LEDs than the hub can drive (180)");
    expect(refusal(JSON.stringify(keyboard({ notes: { lowest: 0, highest: 127 }, leds: { layout: "per-key", offset: 32 } })))).toBe("accepted");
    // a fretboard's offset counts too: 6 strings by 24 frets is 144 and 7 more is over 150
    expect(refusal(JSON.stringify(fretboard({ frets: 24, leds: { layout: "grid", offset: 6 } })))).toBe("accepted");
    expect(refusal(JSON.stringify(fretboard({ frets: 24, leds: { layout: "grid", offset: 7 } })))).toBe("the grid needs more LEDs than the hub can drive (150)");
  });

  it("reads room_lights.ddp as the hub does: off when left out, on only when true", () => {
    const on = readProfile(JSON.stringify(keyboard({ room_lights: { ddp: true } })));
    expect(on.ok && on.profile.roomLightsDdp).toBe(true);
    // the line sent to the hub keeps the setting
    expect(on.ok && (JSON.parse(on.line) as Record<string, unknown>)["room_lights"]).toEqual({ ddp: true });
    const absent = readProfile(JSON.stringify(keyboard()));
    expect(absent.ok && absent.profile.roomLightsDdp).toBe(false);
    expect(refusal(JSON.stringify(fretboard({ room_lights: { ddp: true } })))).toBe("accepted");
    expect(refusal(JSON.stringify(keyboard({ room_lights: { ddp: 1 } })))).toBe("room_lights.ddp must be true or false");
    expect(refusal(JSON.stringify(keyboard({ room_lights: true })))).toBe("room_lights must be an object");
  });

  it("counts a keyboard's LEDs with the hub's own numbers", () => {
    // every count here is the hub's: from firmware/test/test_keymap/test_main.cpp (wip/fw-store 7eef2ab) with the same
    // settings, apart from the last, which is the hub's keymap.cpp itself run on a computer with and without fused
    // multiply-add. 64 bit sums give 163 there and the hub's 32 bit floats 162
    const keys = (lowest: number, highest: number, over: Partial<HubProfile> = {}): HubProfile => ({ id: "k", name: "K", type: "keyboard", layout: "per-key", lowest, highest, whiteKeyCentiMm: 2350, densityDeciPerM: 0, offset: 0, reversed: false, serpentine: false, roomLightsDdp: false, strings: [], frets: 0, ...over });
    const strip = (lowest: number, highest: number, over: Partial<HubProfile> = {}): HubProfile => keys(lowest, highest, { layout: "strip", densityDeciPerM: 1440, ...over });
    expect([keys(21, 108), strip(21, 108), keys(36, 96, { offset: 3 }), strip(21, 108, { offset: 3 }), strip(21, 108, { offset: 3, reversed: true })].map(hubLedCount)).toEqual([88, 176, 64, 179, 179]);
    // a black lowest key starts the strip half a white key below it and a black highest key ends it on its centre
    // line: 5.5 white keys from A#0 to F#1, where a margin above F#1 would make 20
    expect([keys(22, 30), strip(22, 30)].map(hubLedCount)).toEqual([9, 19]);
    // A#1's centre is the very end of this strip: 8 LEDs and not 9
    expect(hubLedCount(strip(21, 34, { whiteKeyCentiMm: 2500, densityDeciPerM: 400 }))).toBe(8);
    expect([strip(36, 96), strip(28, 103), keys(28, 103), keys(36, 96)].map(hubLedCount)).toEqual([122, 153, 76, 61]);
    expect(hubLedCount(strip(21, 108, { whiteKeyCentiMm: 2171, densityDeciPerM: 1435 }))).toBe(162);
  });

  it("counts the hub's LEDs for every shipped keyboard profile", () => {
    // the hub's table in test_keymap: a new keyboard profile fails here until it has a line
    const table = new Map([
      ["piano-88.json", 88],
      ["piano-88-strip-144.json", 176],
      ["piano-76.json", 76],
      ["piano-61.json", 61],
    ]);
    const counted = new Map<string, number>();
    for (const f of shipped) {
      const r = readProfile(read(f));
      if (r.ok && r.profile.type === "keyboard") counted.set(f, hubLedCount(r.profile));
    }
    expect(counted).toEqual(table);
  });

  it("uses the hub's own sentences for what is missing or misplaced", () => {
    const { geometry: _g, ...noGeometry } = keyboard();
    expect(refusal(JSON.stringify(noGeometry))).toBe("a keyboard needs notes.lowest, notes.highest and geometry.white_key_mm");
    expect(refusal(JSON.stringify(keyboard({ geometry: {} })))).toBe("a keyboard needs notes.lowest, notes.highest and geometry.white_key_mm");
    const { leds: _l, ...noLeds } = keyboard();
    expect(refusal(JSON.stringify(noLeds))).toBe("a profile needs id, name, type and leds.layout");
    expect(refusal(JSON.stringify(fretboard({ notes: { lowest: 1, highest: 2 } })))).toBe("notes and geometry belong to a keyboard");
    expect(refusal(JSON.stringify(fretboard({ leds: { layout: "per-key" } })))).toBe("a fretboard must use the grid layout");
    expect(refusal(JSON.stringify(keyboard({ leds: { layout: "grid" } })))).toBe("a keyboard cannot use the grid layout");
    expect(refusal(JSON.stringify(keyboard({ frets: 3 })))).toBe("strings, frets and serpentine belong to a fretboard");
    expect(refusal("[1,2]")).toBe("a profile must be a JSON object");
    expect(refusal(JSON.stringify(keyboard({ notes: 5 })))).toBe("notes must be an object");
    expect(refusal(JSON.stringify(fretboard({ strings: { a: 1 } })))).toBe("strings must be a list of notes");
    expect(refusal("")).toBe("the document is empty");
    expect(refusal('{"a.b":1}')).toBe("a field name has a character that is not allowed");
  });

  it("counts an empty object or list as the field given, as the hub does", () => {
    expect(refusal(JSON.stringify(fretboard({ notes: {} })))).toBe("notes and geometry belong to a keyboard");
    expect(refusal(JSON.stringify(keyboard({ strings: [] })))).toBe("strings, frets and serpentine belong to a fretboard");
    expect(refusal(JSON.stringify(fretboard({ strings: [40, [], 45] })))).toBe("strings must be a list of notes");
    expect(refusal(JSON.stringify(fretboard({ strings: [] })))).toBe("a fretboard needs strings and frets");
  });

  it("refuses a line over the hub's 1024 bytes with the size in words", () => {
    expect(overLimit("x".repeat(PROFILE_BYTES))).toBeNull();
    expect(overLimit("x".repeat(PROFILE_BYTES + 1))).toBe(`the profile is ${PROFILE_BYTES + 1} bytes without its spaces and the hub takes at most ${PROFILE_BYTES}`);
    // bytes, not characters
    expect(overLimit("é".repeat(PROFILE_BYTES / 2 + 1))).toContain(`${PROFILE_BYTES + 2} bytes`);
    // spaces are not sent, so a long file with short content is fine
    expect(checkProfile(JSON.stringify(fretboard(), null, 200)).ok).toBe(true);
  });

  it("refuses a key given twice or left empty anywhere in the file, as the hub's reader does", () => {
    expect(refusal('{"id":"a","name":"b","id":"c"}')).toBe("id appears twice");
    // the hub refuses the repeat at its name: what follows is never read
    expect(refusal('{"id":"a","name":"b","id":01}')).toBe("id appears twice");
    expect(refusal('{"frets":2,"frets":1e1}')).toBe("frets appears twice");
    expect(refusal(JSON.stringify(keyboard()).replace('"leds":{', '"leds":{"layout":"strip",'))).toBe("leds.layout appears twice");
    // the same name inside a different object is not a repeat
    expect(refusal(JSON.stringify(keyboard({ leds: { layout: "per-key" } })))).toBe("accepted");
    expect(refusal('{"":1}')).toBe("a field name is empty");
  });

  it("sends one line with no $schema key and no line break", () => {
    const r = checkProfile(read("piano-61.json"));
    expect(r.ok).toBe(true);
    if (r.ok) {
      expect(r.line).not.toContain("$schema");
      expect(r.line).not.toMatch(/[\r\n]/);
      // no spaces between the parts, only inside the text
      expect(r.line).toBe(JSON.stringify(JSON.parse(r.line)));
      expect(command.put(r.line).startsWith("profile put {")).toBe(true);
    }
  });
});

// a hub in memory that answers the way firmware/lib/profilecmd does: the same answers and the same refusals in the
// hub's own words
class FakeHub implements LineTransport {
  sent: string[] = [];
  active = "piano-88";
  stored = new Map([["piano-88", "88-key keyboard (A0 to C8)"]]);
  closed = false;
  async request(line: string): Promise<HubReply<string>> {
    this.sent.push(line);
    const [, verb = "", ...rest] = line.split(" ");
    const arg = rest.join(" ");
    const say = (answer: object): HubReply<string> => ({ ok: true, value: JSON.stringify(answer) });
    if (verb === "list") return say({ ok: true, active: this.active, profiles: [...this.stored].map(([id, name]) => ({ id, name })) });
    if (verb === "switch") {
      if (!this.stored.has(arg)) return say({ ok: false, message: HUB_WORDS.notFound });
      this.active = arg;
      return say({ ok: true, active: arg });
    }
    if (verb === "put") {
      const p = JSON.parse(arg) as { id: string; name: string };
      if (!this.stored.has(p.id) && this.stored.size >= HUB_PROFILES_MAX) return say({ ok: false, message: HUB_WORDS.full });
      this.stored.set(p.id, p.name);
      return say({ ok: true, id: p.id });
    }
    if (verb === "remove") {
      if (!this.stored.delete(arg)) return say({ ok: false, message: HUB_WORDS.notFound });
      // removing the active profile clears it: the hub goes back to its built-in keyboard and reports "" as active
      if (this.active === arg) this.active = "";
      return say({ ok: true });
    }
    return say({ ok: false, message: HUB_WORDS.unknown });
  }
  async close(): Promise<void> {
    this.closed = true;
  }
}

// every .cpp and .h file of the firmware as one text
function firmwareSource(): string {
  const root = new URL("../../firmware/", import.meta.url);
  return ["src/", "lib/"]
    .flatMap((dir) => (readdirSync(new URL(dir, root), { recursive: true }) as string[]).filter((f) => /\.(cpp|h)$/.test(f)).map((f) => readFileSync(new URL(`${dir}${f}`, root), "utf8")))
    .join("\n");
}

describe("the profile client", () => {
  it("is tested against fakes that say only what the hub's firmware says", () => {
    const source = firmwareSource();
    for (const [what, words] of Object.entries(HUB_WORDS)) expect(source.includes(`"${words}"`), what).toBe(true);
    expect(source).toContain(`kMaxProfiles = ${HUB_PROFILES_MAX}`);
  });

  it("lists, uploads, switches and removes with the hub's commands", async () => {
    const hub = new FakeHub();
    const c = new ProfileClient(hub);
    expect(await c.list()).toEqual({ ok: true, value: { active: "piano-88", profiles: [{ id: "piano-88", name: "88-key keyboard (A0 to C8)" }] } });
    expect(await c.put(read("piano-61.json"))).toEqual({ ok: true, value: "piano-61" });
    expect(await c.switchTo("piano-61")).toEqual({ ok: true, value: "piano-61" });
    expect(await c.remove("piano-88")).toEqual({ ok: true, value: null });
    expect(hub.sent.map((l) => l.split(" ").slice(0, 2).join(" "))).toEqual(["profile list", "profile put", "profile switch", "profile remove"]);
  });

  it("never sends a profile the hub would refuse and gives the reason", async () => {
    const hub = new FakeHub();
    const r = await new ProfileClient(hub).put(read("invalid/offset-negative.json"));
    expect(r).toEqual({ ok: false, message: "This profile cannot be used: leds.offset must be a whole number from 0 to 32. Nothing was sent to the hub." });
    expect(hub.sent).toEqual([]);
  });

  it("passes on the hub's own refusal in words and refuses an id it could not send", async () => {
    const hub = new FakeHub();
    const c = new ProfileClient(hub);
    expect(await c.switchTo("piano-76")).toEqual({ ok: false, message: "The hub said: no profile with that id." });
    expect(await c.switchTo("Bad id\nprofile remove piano-88")).toEqual({ ok: false, message: "That is not a profile id the hub knows." });
    expect(hub.sent).toEqual(["profile switch piano-76"]);
  });

  it("reads a list it cannot trust without failing", () => {
    expect(readList("not json")).toEqual({ ok: false, message: UNREADABLE });
    expect(readList('{"ok":true,"active":"a","profiles":[{"id":"BAD"},{"id":"good","name":3},7]}')).toEqual({ ok: true, value: { active: "a", profiles: [{ id: "good", name: "good" }] } });
    // the hub reports an empty active when it is not using the profile stored as active
    expect(readList('{"ok":true,"active":"","profiles":[]}')).toEqual({ ok: true, value: { active: "", profiles: [] } });
  });

  it("takes an answer only when it carries what its command returns", async () => {
    // each of these is the answer to some other command, as a late answer would be
    const answering = (line: string): LineTransport => ({ request: async () => ({ ok: true, value: line }), close: async () => undefined });
    const list = '{"ok":true,"active":"b","profiles":[{"id":"b","name":"B"}]}';
    expect(await new ProfileClient(answering('{"ok":true}')).switchTo("b")).toEqual({ ok: false, message: UNREADABLE });
    expect(await new ProfileClient(answering(list)).switchTo("b")).toEqual({ ok: false, message: UNREADABLE });
    expect(await new ProfileClient(answering('{"ok":true,"active":"c"}')).switchTo("b")).toEqual({ ok: false, message: UNREADABLE });
    expect(await new ProfileClient(answering('{"ok":true,"active":"b"}')).switchTo("b")).toEqual({ ok: true, value: "b" });
    expect(await new ProfileClient(answering('{"ok":true,"active":"b"}')).remove("b")).toEqual({ ok: false, message: UNREADABLE });
    expect(await new ProfileClient(answering('{"ok":true}')).remove("b")).toEqual({ ok: true, value: null });
    expect(await new ProfileClient(answering('{"ok":true}')).put(read("piano-61.json"))).toEqual({ ok: false, message: UNREADABLE });
    expect(await new ProfileClient(answering('{"ok":true,"id":"piano-76"}')).put(read("piano-61.json"))).toEqual({ ok: false, message: UNREADABLE });
    expect(await new ProfileClient(answering('{"ok":true,"id":"piano-61"}')).put(read("piano-61.json"))).toEqual({ ok: true, value: "piano-61" });
    expect(await new ProfileClient(answering('{"ok":true}')).list()).toEqual({ ok: false, message: UNREADABLE });
    expect(await new ProfileClient(answering('{"ok":true,"profiles":[]}')).list()).toEqual({ ok: false, message: UNREADABLE });
  });
});
