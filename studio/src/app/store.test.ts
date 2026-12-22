import { describe, expect, it } from "vitest";

import { exportJson, importSentence, memoryStore, parseExport, readBest, readBests, readRecords, unreadableSentence, validPiece, validRecord, whereSent, type SessionRecord, type StoredPiece } from "./store";

const record = (id: string, when: string): SessionRecord => ({
  id,
  pieceId: "twinkle",
  pieceTitle: "Twinkle, Twinkle, Little Star",
  startedAt: when,
  durationMs: 60000,
  mode: "melody",
  hand: "both",
  fromBar: null,
  toBar: null,
  speedPct: 100,
  total: 14,
  firstTime: 12,
  wrongPresses: 2,
  longestRun: 9,
  score: { expected: 14, hits: 14, misses: 0, wrong: 2, repeats: 0, accuracy: 0.875, timingMs: null },
  laps: 1,
  missed: [{ note: 67, count: 2 }],
});

describe("session store", () => {
  it("keeps records in time order and clears them", async () => {
    const s = memoryStore();
    await s.add(record("b", "2026-11-02T10:00:00Z"));
    await s.add(record("a", "2026-11-01T10:00:00Z"));
    expect((await s.list()).map((r) => r.id)).toEqual(["a", "b"]);
    await s.clear();
    expect(await s.list()).toEqual([]);
  });
});

describe("export and import", () => {
  it("round trips every record", () => {
    const records = [record("a", "2026-11-01T10:00:00Z"), record("b", "2026-11-02T10:00:00Z")];
    const parsed = parseExport(exportJson(records, new Date("2026-11-03T00:00:00Z")));
    expect(parsed).toEqual({ ok: true, sessions: records, bests: [], skipped: [], skippedBests: 0 });
  });

  it("says why a file is refused", () => {
    expect(parseExport("not json")).toMatchObject({ ok: false });
    expect(parseExport('{"format":"other"}')).toMatchObject({ ok: false });
    expect(parseExport('{"format":"melophos-studio-export","version":2,"sessions":[]}')).toMatchObject({ ok: false, reason: expect.stringMatching(/newer Studio/) });
    expect(parseExport('{"format":"melophos-studio-export","version":1}')).toMatchObject({ ok: false });
  });

  it("skips a bad record and keeps the good ones", () => {
    const good = record("a", "2026-11-01T10:00:00Z");
    const text = JSON.stringify({ format: "melophos-studio-export", version: 1, sessions: [good, { id: "x" }, { ...good, id: "", mode: "free" }] });
    expect(parseExport(text)).toEqual({
      ok: true,
      sessions: [good],
      bests: [],
      skipped: [
        { index: 1, id: "x", reason: "its piece id is missing or longer than 200 characters" },
        { index: 2, id: null, reason: "its id is missing or longer than 80 characters" },
      ],
      skippedBests: 0,
    });
  });

  it("refuses a file that is too big", () => {
    expect(parseExport("x".repeat(21 * 1024 * 1024))).toMatchObject({ ok: false, reason: expect.stringMatching(/20 MB/) });
  });
});

describe("records of an old shape", () => {
  it("are left out one by one and never hide the rest", () => {
    const good = record("a", "2026-11-01T10:00:00Z");
    expect([{ id: "old-shape" }, good, null, "text", { ...good, startedAt: 7 }].map(validRecord).filter(Boolean)).toEqual([good]);
  });

  it("applies to pieces too", () => {
    const piece = { id: "p", title: "t", fileName: "t.mid", importedAt: "2026-11-01T10:00:00Z", tempo: 100, beatsPerBar: 4, lengthMs: 1, method: "pitch", notes: [[0, 1, 60, 0, 0]], guess: ["r"], corrections: {}, serverId: null, file: null };
    expect(validPiece(piece)).toBe(true);
    expect(validPiece({ ...piece, guess: [] })).toBe(false);
    expect(validPiece({ id: "p" })).toBe(false);
  });
});

import { wipeEverything, type WipeEnv } from "./store";

describe("deleting everything says done only after looking", () => {
  const clean = (over: Partial<WipeEnv> = {}): WipeEnv => ({ deleteDatabase: async () => undefined, clearLocal: () => undefined, clearCaches: async () => undefined, unregisterWorkers: async () => undefined, look: async () => [], ...over });

  it("is done when the look finds nothing", async () => {
    expect(await wipeEverything(clean())).toEqual({ ok: true, remaining: [] });
  });

  it("is not done when every step reported success but the look finds something left", async () => {
    const r = await wipeEverything(clean({ look: async () => ["The saved record is still there."] }));
    expect(r.ok).toBe(false);
    expect(r.remaining).toEqual(["The saved record is still there."]);
  });

  it("is not done when a step fails and says which", async () => {
    const r = await wipeEverything(clean({ clearCaches: async () => { throw new Error("no"); }, deleteDatabase: async () => { throw new Error("Another tab of the Studio is holding the record."); } }));
    expect(r.ok).toBe(false);
    expect(r.remaining.join(" ")).toMatch(/Another tab.*saved copy of the app could not be removed/);
  });

  it("looks after the steps and not before", async () => {
    const order: string[] = [];
    await wipeEverything(clean({ deleteDatabase: async () => void order.push("delete"), clearCaches: async () => void order.push("caches"), look: async () => (order.push("look"), []) }));
    expect(order).toEqual(["delete", "caches", "look"]);
  });
});

import { bestId, makeBest, type Best } from "../game";

// a best as the game writes it: its id is made from the song, the difficulty and the engine. "a" and "b" differ in speed
const aBest = (key: string, accuracy = 0.9): Best => {
  const difficulty = { hand: "both" as const, speedPct: key === "a" ? 100 : 50, fromBar: null, toBar: null };
  return { id: bestId("twinkle", difficulty, "v1"), songId: "twinkle", songTitle: "Twinkle", difficulty, engine: "v1", achievedAt: "2026-11-01T10:00:00Z", accuracy, hits: 9, late: 0, misses: 1, wrong: 0, expected: 10, notJudged: 0 };
};

describe("personal bests in the record", () => {
  it("are stored, replaced by id and cleared with everything else", async () => {
    const s = memoryStore();
    await s.putBest(aBest("a"));
    await s.putBest(aBest("a", 0.95));
    await s.putBest(aBest("b"));
    expect((await s.listBests()).map((b) => [b.difficulty.speedPct, b.accuracy])).toEqual([[100, 0.95], [50, 0.9]]);
    await s.clear();
    expect(await s.listBests()).toEqual([]);
  });

  it("travel with an export and an import and a bad one is skipped", () => {
    const text = exportJson([], new Date("2026-11-03T00:00:00Z"), [aBest("a")]);
    const parsed = parseExport(text);
    expect(parsed).toMatchObject({ ok: true, bests: [aBest("a")] });
    const tampered = JSON.stringify({ format: "melophos-studio-export", version: 1, sessions: [], bests: [aBest("a"), { id: "x" }, { ...aBest("b"), accuracy: 7 }] });
    expect(parseExport(tampered)).toMatchObject({ ok: true, bests: [aBest("a")], skippedBests: 2 });
  });

  it("an export made before the game has none", () => {
    expect(parseExport('{"format":"melophos-studio-export","version":1,"sessions":[]}')).toMatchObject({ ok: true, bests: [] });
  });

  it("are added together with the sessions in one go", async () => {
    const s = memoryStore();
    await s.addMany([], [aBest("a")]);
    expect(await s.listBests()).toHaveLength(1);
  });

  it("an import never replaces a stored best with a worse or equal one", async () => {
    const s = memoryStore();
    await s.putBest(aBest("a", 0.9));
    await s.addMany([], [{ ...aBest("a", 0.9), achievedAt: "2026-12-01T10:00:00Z" }]);
    await s.addMany([], [aBest("a", 0.8)]);
    expect((await s.listBests()).map((b) => [b.accuracy, b.achievedAt])).toEqual([[0.9, "2026-11-01T10:00:00Z"]]);
    await s.addMany([], [aBest("a", 0.95), aBest("b", 0.5)]);
    expect((await s.listBests()).map((b) => b.accuracy)).toEqual([0.95, 0.5]);
  });
});

describe("a personal best is read strictly", () => {
  const base = aBest("a");
  const json = (over: Record<string, unknown>): unknown => JSON.parse(JSON.stringify({ ...base, ...over }));
  // the id is made again for the changed fields, so only the field under test can be the reason it is refused
  const withId = (b: Best): unknown => JSON.parse(JSON.stringify({ ...b, id: bestId(b.songId, b.difficulty, b.engine) }));
  const difficulty = (over: Record<string, unknown>): unknown => withId({ ...base, difficulty: { ...base.difficulty, ...over } as Best["difficulty"] });

  it("passes every best the game writes", () => {
    const run = { ...record("r1", "2026-11-01T10:00:00Z"), pieceTitle: "x".repeat(200) };
    for (const d of [{ hand: "left" as const, speedPct: 25, fromBar: 2, toBar: 5 }, { hand: "right" as const, speedPct: 125, fromBar: null, toBar: null }]) {
      const b = makeBest(run, d, { accuracy: 1, hits: 1_000_000, late: 0, misses: 0, wrong: 0, expected: 1_000_000, notJudged: 3 }, "melophos-core 0.1.0+abc");
      expect(readBest(JSON.parse(JSON.stringify(b)))).toEqual(b);
    }
    expect(readBest(json({ accuracy: 0 }))).toMatchObject({ accuracy: 0 });
  });

  it("is rebuilt field by field, so nothing else comes with it", () => {
    const raw = JSON.parse(`{"__proto__":{"polluted":true},"extra":"x",${JSON.stringify(base).slice(1)}`) as Record<string, unknown>;
    const b = readBest(raw);
    expect(b).toEqual(base);
    expect(Object.keys(b ?? {}).sort()).toEqual(Object.keys(base).sort());
    expect(Object.getPrototypeOf(b)).toBe(Object.prototype);
    expect(Object.keys(readBest(json({ difficulty: { ...base.difficulty, more: 1 } }))?.difficulty ?? {}).sort()).toEqual(["fromBar", "hand", "speedPct", "toBar"]);
  });

  it("reads an older best with no count of unjudged presses as none", () => {
    const old = json({}) as Record<string, unknown>;
    delete old["notJudged"];
    expect(readBest(old)).toEqual(base);
  });

  it("refuses text, numbers and settings outside what the game writes", () => {
    const refused: unknown[] = [
      null, "best", [], json({ id: "a" }), json({ id: bestId("twinkle", base.difficulty, "v2") }),
      json({ songTitle: "x".repeat(201) }), json({ songTitle: 7 }), withId({ ...base, engine: "e".repeat(81) }), withId({ ...base, engine: "" }), json({ achievedAt: "soon" }),
      json({ hits: 1e300 }), json({ hits: 1_000_001 }), json({ misses: 2.5 }), json({ wrong: -1 }), json({ late: "0" }), json({ expected: null }), json({ notJudged: 1.5 }),
      json({ accuracy: -0.01 }), json({ accuracy: 1.01 }), json({ accuracy: "0.9" }),
      difficulty({ hand: "middle" }), difficulty({ speedPct: 0 }), difficulty({ speedPct: 1001 }), difficulty({ fromBar: 2.5 }), difficulty({ toBar: -1 }), json({ difficulty: null }),
    ];
    for (const r of refused) expect(readBest(r), JSON.stringify(r)).toBeNull();
    const long = { ...base, songId: "s".repeat(201) };
    expect(readBest({ ...long, id: bestId(long.songId, base.difficulty, "v1") })).toBeNull();
    const longest = { ...base, songId: "s".repeat(200), songTitle: "t".repeat(200), engine: "e".repeat(80) };
    expect(readBest({ ...longest, id: bestId(longest.songId, base.difficulty, longest.engine) })).not.toBeNull();
    const fast = { ...base, difficulty: { ...base.difficulty, speedPct: 1000 } };
    expect(readBest({ ...fast, id: bestId("twinkle", fast.difficulty, "v1") })).not.toBeNull();
    expect(readBest(json({ hits: 1_000_000 }))).not.toBeNull();
    // a date the browser can read but longer than the game ever writes is refused for its length alone
    const wordy = "Sunday, 1 November 2026 10:00:00 GMT+0000 (Greenwich Mean Time)";
    expect(Number.isNaN(Date.parse(wordy))).toBe(false);
    expect(readBest(json({ achievedAt: wordy }))).toBeNull();
    // a piece with no title still makes a best, so an empty song title is kept
    expect(readBest(withId({ ...base, songTitle: "" }))).toMatchObject({ songTitle: "" });
  });

  it("named twice in one file keeps the better one, wherever it comes", () => {
    const file = (bests: Best[]): string => JSON.stringify({ format: "melophos-studio-export", version: 1, sessions: [], bests });
    for (const order of [[aBest("a", 0.9), aBest("a", 0.5)], [aBest("a", 0.5), aBest("a", 0.9)]]) {
      expect(parseExport(file(order))).toMatchObject({ ok: true, bests: [aBest("a", 0.9)], skippedBests: 0 });
    }
  });

  it("is checked on import and on reading the database", () => {
    const huge = json({ songTitle: "x".repeat(3_000_000), hits: 1e300 });
    const parsed = parseExport(JSON.stringify({ format: "melophos-studio-export", version: 1, sessions: [], bests: [huge, { ...base, extra: 1 }] }));
    expect(parsed).toEqual({ ok: true, sessions: [], bests: [base], skipped: [], skippedBests: 1 });
    expect(readBests([huge, { ...base, extra: 1 }, "x"])).toEqual([base]);
  });

  it("past the first 5000 in a file are counted as skipped", () => {
    const parsed = parseExport(JSON.stringify({ format: "melophos-studio-export", version: 1, sessions: [], bests: Array.from({ length: 5001 }, (_, i) => ({ ...base, songId: `song-${i}`, id: bestId(`song-${i}`, base.difficulty, base.engine) })) }));
    if (!parsed.ok) throw new Error(parsed.reason);
    expect(parsed.bests).toHaveLength(5000);
    expect(parsed.skippedBests).toBe(1);
  });
});

describe("an imported record is read strictly", () => {
  const good = record("a", "2026-11-01T10:00:00Z");

  it("keeps only the fields a record has", () => {
    const read = validRecord({ ...good, extra: "<img src=x>", score: { ...good.score, injected: 1 }, missed: [{ note: 60, count: 1, more: true }] });
    expect(read).toEqual(good.missed && { ...good, missed: [{ note: 60, count: 1 }] });
    expect(read).not.toHaveProperty("extra");
    expect(read?.score).not.toHaveProperty("injected");
    expect(read?.missed[0]).not.toHaveProperty("more");
  });

  it("bounds the lengths of the text fields", () => {
    expect(validRecord({ ...good, pieceId: "" })).toBeNull();
    expect(validRecord({ ...good, pieceId: "p".repeat(201) })).toBeNull();
    expect(validRecord({ ...good, startedAt: `2026-11-01T10:00:00Z${" ".repeat(100)}` })).toBeNull();
    expect(validRecord({ ...good, scoreProblem: "x".repeat(501) })).toBeNull();
    expect(validRecord({ ...good, scoreProblem: "The engine refused the run." })?.scoreProblem).toBe("The engine refused the run.");
  });

  it("refuses numbers outside what a run can hold", () => {
    for (const bad of [
      { durationMs: -1 }, { durationMs: 8 * 86_400_000 }, { speedPct: 0 }, { speedPct: 10_000 }, { total: -1 }, { total: 1.5 },
      { firstTime: 2_000_000 }, { wrongPresses: -3 }, { longestRun: Number.MAX_SAFE_INTEGER }, { laps: 0 }, { laps: 1e9 },
      { fromBar: -1 }, { toBar: "4" }, { fromBar: 2.5 },
    ]) expect(validRecord({ ...good, ...bad }), JSON.stringify(bad)).toBeNull();
  });

  it("refuses a score that is not a score and keeps a missing one as none", () => {
    for (const score of [{ ...good.score, accuracy: 4 }, { ...good.score, hits: "14" }, { ...good.score, timingMs: 1e9 }, { ...good.score, late: -1 }, "high", 7])
      expect(validRecord({ ...good, score }), JSON.stringify(score)).toBeNull();
    const { score: _drop, ...noScore } = good;
    expect(validRecord(noScore)?.score).toBeNull();
    expect(validRecord({ ...good, score: null })?.score).toBeNull();
    expect(validRecord({ ...good, score: { ...good.score, late: 2, notJudged: 1, timingMs: -12 } })?.score).toMatchObject({ late: 2, notJudged: 1, timingMs: -12 });
  });

  it("drops a missed key that is not a key", () => {
    const read = validRecord({ ...good, missed: [{ note: 200, count: 1 }, { note: 60, count: -1 }, { note: 61.5, count: 1 }, { note: 62, count: 3 }] });
    expect(read?.missed).toEqual([{ note: 62, count: 3 }]);
  });

  it("an import of the strict shape still reads a file this Studio wrote", () => {
    const text = exportJson([good, { ...good, id: "b", fromBar: 2, toBar: 5, scoreProblem: "x", score: { ...good.score!, late: 1, notJudged: 0 } }], new Date("2026-11-03T00:00:00Z"));
    expect(parseExport(text)).toMatchObject({ ok: true, skipped: [], skippedBests: 0 });
  });
});

describe("a stored piece is read strictly", () => {
  const piece = { id: "p", title: "t", fileName: "f.mid", importedAt: "2026-11-01T10:00:00Z", tempo: 100, beatsPerBar: 4, lengthMs: 1000, method: "pitch", notes: [[0, 1, 60, 0, 0], [10, 5, 64, 1, 9]], guess: ["r", "l"], corrections: { "1": "right" }, serverId: null, file: null };

  it("accepts a piece the importer made", () => {
    expect(validPiece(piece)).toBe(true);
  });

  it("refuses a note that is not a note", () => {
    for (const note of [[0, 1, 60, 0], [0, 1, 128, 0, 0], [-1, 1, 60, 0, 0], [0, -1, 60, 0, 0], [0, 1, 60, 0, 16], [0, 1, 60, 64, 0], [0, 1, "60", 0, 0], "C4", null, [0, 1, 60.5, 0, 0], [3e9, 1, 60, 0, 0]])
      expect(validPiece({ ...piece, notes: [note, [10, 5, 64, 1, 9]] }), JSON.stringify(note)).toBe(false);
  });

  it("refuses a hand that is not a hand and a correction past the notes", () => {
    expect(validPiece({ ...piece, guess: ["r", "x"] })).toBe(false);
    expect(validPiece({ ...piece, corrections: { "1": "middle" } })).toBe(false);
    expect(validPiece({ ...piece, corrections: { "9": "left" } })).toBe(false);
    expect(validPiece({ ...piece, corrections: { a: "left" } })).toBe(false);
  });

  it("bounds the id, the title and the number of notes", () => {
    expect(validPiece({ ...piece, id: "" })).toBe(false);
    expect(validPiece({ ...piece, id: "i".repeat(201) })).toBe(false);
    expect(validPiece({ ...piece, title: "t".repeat(201) })).toBe(false);
    expect(validPiece({ ...piece, tempo: -1 })).toBe(false);
    const many = Array.from({ length: 50_001 }, (_, i) => [i, 1, 60, 0, 0]);
    expect(validPiece({ ...piece, notes: many, guess: many.map(() => "r") })).toBe(false);
  });
});

describe("a record that cannot be read", () => {
  const good = record("a", "2026-11-01T10:00:00Z");

  it("is counted on reading and never hides the rest", () => {
    const later = record("b", "2026-11-02T10:00:00Z");
    expect(readRecords([later, { ...good, speedPct: 99_999 }, good, "text"])).toEqual({ records: [good, later], unreadable: 2 });
    expect(readRecords([])).toEqual({ records: [], unreadable: 0 });
  });

  it("is named in words, one or many", () => {
    expect(unreadableSentence(1)).toBe("1 saved record could not be read and is kept but not shown.");
    expect(unreadableSentence(3)).toBe("3 saved records could not be read and are kept but not shown.");
  });

  it("in an import is named by an id with no control or direction characters and no longer than 80", () => {
    const sessions = [{ ...good, id: "evil\u202Egnp.exe\u0007\u200B", mode: "free" }, { ...good, id: "x".repeat(100), mode: "free" }, { ...good, id: "\u202E", mode: "free" }];
    const parsed = parseExport(JSON.stringify({ format: "melophos-studio-export", version: 1, sessions }));
    if (!parsed.ok) throw new Error(parsed.reason);
    expect(parsed.skipped.map((k) => k.id)).toEqual(["evilgnp.exe", "x".repeat(80), null]);
  });

  it("in an import is listed with where it was, its id and why, for the first three", () => {
    const sessions = [good, { ...good, id: "s2", speedPct: 0 }, { ...good, id: "s3", mode: "free" }, "text", { ...good, id: "s5", laps: 0 }, { ...good, id: "s6", startedAt: "soon" }];
    const parsed = parseExport(JSON.stringify({ format: "melophos-studio-export", version: 1, sessions, bests: [aBest("a"), { id: "x" }] }));
    if (!parsed.ok) throw new Error(parsed.reason);
    expect(parsed.skipped).toEqual([
      { index: 1, id: "s2", reason: "its speed is not between 0 and 1000 per cent" },
      { index: 2, id: "s3", reason: "its mode is not Melody, Rhythm or Listen" },
      { index: 3, id: null, reason: "it is not a record" },
      { index: 4, id: "s5", reason: "its number of laps is not between 1 and 10000" },
      { index: 5, id: "s6", reason: "its start time is not a date" },
    ]);
    expect(parsed.skippedBests).toBe(1);
    expect(importSentence(parsed)).toBe(
      "Imported 1 session. 5 could not be read and were skipped. Record 2 (s2): its speed is not between 0 and 1000 per cent. Record 3 (s3): its mode is not Melody, Rhythm or Listen. Record 4: it is not a record. And 2 more. 1 personal best could not be read and was skipped.",
    );
    expect(importSentence({ sessions: [good, good], skipped: [], skippedBests: 0 })).toBe("Imported 2 sessions.");
  });
});

describe("the exact bounds", () => {
  const good = record("a", "2026-11-01T10:00:00Z");
  const piece = { id: "p", title: "t", fileName: "f.mid", importedAt: "2026-11-01T10:00:00Z", tempo: 100, beatsPerBar: 4, lengthMs: 1000, method: "pitch", notes: [[0, 1, 60, 0, 0], [10, 5, 64, 31, 15]], guess: ["r", "l"], corrections: { "1": "left" }, serverId: null, file: null };

  it("hold at their edges", () => {
    expect(validPiece(piece)).toBe(true);
    // a correction past the last note of a two-note piece
    expect(validPiece({ ...piece, corrections: { "2": "left" } })).toBe(false);
    // tracks run from 0 to 31
    expect(validPiece({ ...piece, notes: [[0, 1, 60, 32, 0], [10, 5, 64, 1, 9]] })).toBe(false);
    // a missed key needs at least one miss
    expect(validRecord({ ...good, missed: [{ note: 60, count: 0 }, { note: 61, count: 1 }] })?.missed).toEqual([{ note: 61, count: 1 }]);
  });

  it("refuse a method that is not one of the four, which would name something else in the explanations", () => {
    for (const method of ["constructor", "toString", "__proto__", "", 7]) expect(validPiece({ ...piece, method }), String(method)).toBe(false);
    for (const method of ["track_name", "track_pitch", "channel_pitch", "pitch"]) expect(validPiece({ ...piece, method })).toBe(true);
  });

  it("refuse a hole in the notes or the guess", () => {
    const holeyNotes = [[0, 1, 60, 0, 0], [10, 5, 64, 1, 9]];
    delete (holeyNotes as unknown[])[1];
    expect(validPiece({ ...piece, notes: holeyNotes })).toBe(false);
    const holeyGuess = ["r", "l"];
    delete (holeyGuess as unknown[])[0];
    expect(validPiece({ ...piece, guess: holeyGuess })).toBe(false);
  });

  it("bound the file name, the import date, the length, the server id and the kept file", () => {
    expect(validPiece({ ...piece, fileName: "f".repeat(201) })).toBe(false);
    expect(validPiece({ ...piece, importedAt: "yesterday" })).toBe(false);
    expect(validPiece({ ...piece, lengthMs: 2 * 60 * 60 * 1000 + 1 })).toBe(false);
    expect(validPiece({ ...piece, serverId: "" })).toBe(false);
    expect(validPiece({ ...piece, serverId: "server-id" })).toBe(true);
    expect(validPiece({ ...piece, serverId: "s".repeat(200) })).toBe(true);
    expect(validPiece({ ...piece, serverId: "s".repeat(201) })).toBe(false);
    expect(validPiece({ ...piece, file: "bytes" })).toBe(false);
    expect(validPiece({ ...piece, file: new Uint8Array(1024 * 1024 + 1) })).toBe(false);
    expect(validPiece({ ...piece, file: new Uint8Array([0x4d, 0x54]) })).toBe(true);
    expect(validPiece({ ...piece, serverId: "server-id", serverBase: "https://own.test" })).toBe(true);
    expect(validPiece({ ...piece, serverId: "server-id", serverBase: 7 })).toBe(false);
    expect(validPiece({ ...piece, serverId: "server-id", serverBase: "" })).toBe(false);
    const longHost = `https://${"a".repeat(60)}.${"b".repeat(60)}.${"c".repeat(60)}.example.net:8443`;
    expect(longHost.length).toBeGreaterThan(200);
    expect(validPiece({ ...piece, serverId: "server-id", serverBase: longHost })).toBe(true);
    expect(validPiece({ ...piece, serverId: "server-id", serverBase: "x".repeat(301) })).toBe(false);
  });
});

describe("a piece on the player's own server", () => {
  const piece = (over: Partial<StoredPiece> = {}): StoredPiece => ({
    id: "p",
    title: "my tune",
    fileName: "my_tune.mid",
    importedAt: "2026-12-01T10:00:00Z",
    tempo: 100,
    beatsPerBar: 4,
    lengthMs: 1000,
    method: "track_name",
    notes: [[0, 250, 60, 0, 0]],
    guess: ["r"],
    corrections: {},
    serverId: null,
    file: null,
    ...over,
  });

  it("is on the server linked now only when it was sent to that address", () => {
    expect(whereSent(piece(), "https://own.test")).toBe("nowhere");
    expect(whereSent(piece({ serverId: "song-1", serverBase: "https://own.test" }), "https://own.test")).toBe("here");
    expect(whereSent(piece({ serverId: "song-1", serverBase: "https://own.test" }), "https://other.test")).toBe("elsewhere");
  });

  it("counts a piece sent before the address was kept as on the server linked now, as it was then", () => {
    expect(whereSent(piece({ serverId: "song-1" }), "https://own.test")).toBe("here");
    expect(whereSent(piece({ serverId: "song-1" }), "https://other.test")).toBe("here");
  });

  it("changes only the fields given, on the piece as it is stored now. it never brings back a deleted piece", async () => {
    const s = memoryStore();
    await s.putPiece(piece());
    // a correction saved while the upload was on its way
    await s.putPiece(piece({ corrections: { 0: "left" } as StoredPiece["corrections"] }));
    expect(await s.updatePiece("p", { serverId: "song-1", serverBase: "https://own.test" })).toBe(true);
    expect(await s.listPieces()).toEqual([piece({ corrections: { 0: "left" } as StoredPiece["corrections"], serverId: "song-1", serverBase: "https://own.test" })]);
    await s.deletePiece("p");
    expect(await s.updatePiece("p", { serverId: "song-2" })).toBe(false);
    expect(await s.listPieces()).toEqual([]);
  });
});
