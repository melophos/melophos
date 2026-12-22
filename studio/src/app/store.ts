// practice records, kept on this device. IndexedDB holds them, with a plain in-memory list as the fallback where
// IndexedDB is blocked, so the app still works and the record lasts for the visit. nothing is sent anywhere.
import { bestId, type Best } from "../game";
import type { Corrections, Method } from "../hands";
import { MAX_BYTES, MAX_DURATION_MS, MAX_NOTES, MAX_TRACKS } from "../midi-file";
import type { Mode } from "./types";

export interface MissedKey {
  note: number;
  count: number;
}

export interface LapScore {
  expected: number;
  hits: number;
  // notes matched outside the timing window. absent in records made before the engine reported them
  late?: number;
  // presses the engine was not sure about. they count neither for nor against. absent in older records
  notJudged?: number;
  misses: number;
  wrong: number;
  repeats: number;
  accuracy: number;
  // set in Rhythm mode only, after calibration, rounded to 10 ms
  timingMs: number | null;
}

// a finished run. a simulated run is never stored
export interface SessionRecord {
  id: string;
  pieceId: string;
  pieceTitle: string;
  // an ISO 8601 date and time with a zone
  startedAt: string;
  durationMs: number;
  mode: Mode;
  hand: "both" | "left" | "right";
  fromBar: number | null;
  toBar: number | null;
  // the speed as a percentage of the written tempo
  speedPct: number;
  // counts of steps, kept by the stepper: notes in the run and notes right first time
  total: number;
  firstTime: number;
  wrongPresses: number;
  longestRun: number;
  // the figures from the scoring engine. null when the engine could not load
  score: LapScore | null;
  laps: number;
  // set when the engine refused the run, in its own words
  scoreProblem?: string;
  missed: MissedKey[];
}

// a piece the player imported from a MIDI file. the notes are kept as the file gave them and the split into hands is kept
// as the first guess plus the player's corrections, so a correction can always be taken back
export interface StoredPiece {
  id: string;
  title: string;
  fileName: string;
  importedAt: string;
  tempo: number;
  beatsPerBar: number;
  lengthMs: number;
  method: Method;
  // each note as [start ms, length ms, key, track, channel], in the file's sorted order. a note's place here is its idx
  notes: [number, number, number, number, number][];
  // the first guess, one entry per note: "l" or "r"
  guess: ("l" | "r")[];
  corrections: Corrections;
  // the id the piece has on the player's own server once it has been sent there
  serverId: string | null;
  // the address of the server that id belongs to. absent on a piece sent before the address was kept (see whereSent)
  serverBase?: string;
  // the original file, kept so it can be sent to the player's own server. never exported
  file: Uint8Array | null;
}

export interface SessionStore {
  // personal bests of the rhythm game, one for each song, difficulty and version of the scoring engine
  listBests(): Promise<Best[]>;
  putBest(best: Best): Promise<void>;
  // adds or replaces records and bests all together or not at all, so a full disk part way through leaves the record as it was
  addMany(records: SessionRecord[], bests?: Best[]): Promise<void>;
  // lets go of the database so it can be deleted
  close(): void;
  listPieces(): Promise<StoredPiece[]>;
  putPiece(piece: StoredPiece): Promise<void>;
  // changes only these fields of a piece, as it is stored at that moment, so a change saved meanwhile is kept. false when
  // the piece is gone, which is then not brought back
  updatePiece(id: string, change: Partial<StoredPiece>): Promise<boolean>;
  deletePiece(id: string): Promise<void>;
  list(): Promise<SessionRecord[]>;
  // saved records the last list() could not read. they stay in the database and are never deleted by reading
  readonly unreadable: number;
  add(record: SessionRecord): Promise<void>;
  clear(): Promise<void>;
  readonly durable: boolean;
}

const DB = "melophos";
const STORE = "sessions";
const PIECES = "pieces";
const BESTS = "bests";

function wrap<T>(request: IDBRequest<T>): Promise<T> {
  return new Promise((resolve, reject) => {
    request.onsuccess = () => resolve(request.result);
    request.onerror = () => reject(request.error ?? new Error("IndexedDB failed"));
  });
}

class IdbStore implements SessionStore {
  readonly durable = true;
  unreadable = 0;
  private db: Promise<IDBDatabase> | null = null;

  // the connection is made when it is needed and made again when another tab has made this one let go. a tab left open
  // while another deletes everything therefore still saves its next run
  private connect(): Promise<IDBDatabase> {
    if (!this.db) {
      this.db = new Promise((resolve, reject) => {
        const open = indexedDB.open(DB, 3);
        open.onupgradeneeded = () => {
          const names = open.result.objectStoreNames;
          if (!names.contains(STORE)) open.result.createObjectStore(STORE, { keyPath: "id" });
          if (!names.contains(PIECES)) open.result.createObjectStore(PIECES, { keyPath: "id" });
          if (!names.contains(BESTS)) open.result.createObjectStore(BESTS, { keyPath: "id" });
        };
        open.onsuccess = () => {
          // when something asks to delete or upgrade the database this connection lets go, so it is never in the way
          open.result.onversionchange = () => {
            open.result.close();
            this.db = null;
          };
          resolve(open.result);
        };
        open.onerror = () => {
          this.db = null;
          reject(open.error ?? new Error("IndexedDB could not open"));
        };
        open.onblocked = () => {
          this.db = null;
          reject(new Error("IndexedDB is blocked"));
        };
      });
    }
    return this.db;
  }

  constructor() {
    void this.connect().catch(() => undefined);
  }

  private async store(mode: IDBTransactionMode, name = STORE): Promise<IDBObjectStore> {
    return (await this.connect()).transaction(name, mode).objectStore(name);
  }

  async listPieces(): Promise<StoredPiece[]> {
    const all = (await wrap((await this.store("readonly", PIECES)).getAll())) as unknown[];
    // one piece of an old shape never hides the rest
    return all.filter(validPiece) as StoredPiece[];
  }

  close(): void {
    const open = this.db;
    this.db = null;
    void open?.then((d) => d.close()).catch(() => undefined);
  }

  async listBests(): Promise<Best[]> {
    const all = (await wrap((await this.store("readonly", BESTS)).getAll())) as unknown[];
    return readBests(all);
  }

  async putBest(best: Best): Promise<void> {
    await wrap((await this.store("readwrite", BESTS)).put(best));
  }

  async addMany(records: SessionRecord[], bests: Best[] = []): Promise<void> {
    const db = await this.connect();
    await new Promise<void>((resolve, reject) => {
      const tx = db.transaction([STORE, BESTS], "readwrite");
      const os = tx.objectStore(STORE);
      const bs = tx.objectStore(BESTS);
      tx.oncomplete = () => resolve();
      tx.onerror = () => reject(tx.error ?? new Error("The records could not be saved."));
      tx.onabort = () => reject(tx.error ?? new Error("The records could not be saved."));
      try {
        for (const r of records) os.put(r);
        for (const b of bests) {
          const have = bs.get(b.id);
          have.onsuccess = () => {
            if (replaces(readBest(have.result) ?? undefined, b)) bs.put(b);
          };
        }
      } catch (error) {
        tx.abort();
        reject(error instanceof Error ? error : new Error("The records could not be saved."));
      }
    });
  }

  async putPiece(piece: StoredPiece): Promise<void> {
    await wrap((await this.store("readwrite", PIECES)).put(piece));
  }

  async updatePiece(id: string, change: Partial<StoredPiece>): Promise<boolean> {
    const db = await this.connect();
    // read and written in one transaction, so no other write to the piece can land between the two
    return new Promise<boolean>((resolve, reject) => {
      const tx = db.transaction(PIECES, "readwrite");
      const os = tx.objectStore(PIECES);
      let found = false;
      const read = os.get(id);
      read.onsuccess = () => {
        const piece: unknown = read.result;
        if (!validPiece(piece)) return;
        found = true;
        os.put({ ...piece, ...change });
      };
      tx.oncomplete = () => resolve(found);
      tx.onerror = () => reject(tx.error ?? new Error("The piece could not be saved."));
      tx.onabort = () => reject(tx.error ?? new Error("The piece could not be saved."));
    });
  }

  async deletePiece(id: string): Promise<void> {
    await wrap((await this.store("readwrite", PIECES)).delete(id));
  }

  async list(): Promise<SessionRecord[]> {
    const all = (await wrap((await this.store("readonly")).getAll())) as unknown[];
    // every record is checked as it is read. one that cannot be read is counted and left where it is, so the rest
    // still show and nothing is lost by reading
    const read = readRecords(all);
    this.unreadable = read.unreadable;
    return read.records;
  }

  async add(record: SessionRecord): Promise<void> {
    await wrap((await this.store("readwrite")).put(record));
  }

  async clear(): Promise<void> {
    await wrap((await this.store("readwrite")).clear());
    await wrap((await this.store("readwrite", PIECES)).clear());
  }

}

class MemoryStore implements SessionStore {
  readonly durable = false;
  // a record only gets here through add, so every one can be read
  readonly unreadable = 0;
  private records: SessionRecord[] = [];
  private pieces: StoredPiece[] = [];
  private bests: Best[] = [];

  listBests(): Promise<Best[]> {
    return Promise.resolve([...this.bests]);
  }

  putBest(best: Best): Promise<void> {
    this.bests = [...this.bests.filter((b) => b.id !== best.id), best];
    return Promise.resolve();
  }

  listPieces(): Promise<StoredPiece[]> {
    return Promise.resolve([...this.pieces]);
  }

  putPiece(piece: StoredPiece): Promise<void> {
    this.pieces = [...this.pieces.filter((p) => p.id !== piece.id), piece];
    return Promise.resolve();
  }

  updatePiece(id: string, change: Partial<StoredPiece>): Promise<boolean> {
    if (!this.pieces.some((p) => p.id === id)) return Promise.resolve(false);
    this.pieces = this.pieces.map((p) => (p.id === id ? { ...p, ...change } : p));
    return Promise.resolve(true);
  }

  deletePiece(id: string): Promise<void> {
    this.pieces = this.pieces.filter((p) => p.id !== id);
    return Promise.resolve();
  }

  list(): Promise<SessionRecord[]> {
    return Promise.resolve([...this.records].sort((a, b) => a.startedAt.localeCompare(b.startedAt)));
  }

  add(record: SessionRecord): Promise<void> {
    this.records = [...this.records.filter((r) => r.id !== record.id), record];
    return Promise.resolve();
  }

  clear(): Promise<void> {
    this.records = [];
    this.pieces = [];
    this.bests = [];
    return Promise.resolve();
  }

  addMany(records: SessionRecord[], bests: Best[] = []): Promise<void> {
    const next = new Map(this.records.map((r) => [r.id, r] as const));
    for (const r of records) next.set(r.id, r);
    this.records = [...next.values()];
    const nb = new Map(this.bests.map((b) => [b.id, b] as const));
    for (const b of bests) if (replaces(nb.get(b.id), b)) nb.set(b.id, b);
    this.bests = [...nb.values()];
    return Promise.resolve();
  }

  close(): void {}
}

// IndexedDB is tried once. if it fails for any reason the memory store takes over and the interface says so
let chosen: SessionStore | null = null;

let opening: Promise<SessionStore> | null = null;

export function openStore(): Promise<SessionStore> {
  // one opening at a time: two calls at once share it, so there is only ever one connection to close
  opening ??= open_().finally(() => {
    opening = null;
  });
  return opening;
}

async function open_(): Promise<SessionStore> {
  if (chosen) return chosen;
  if (typeof indexedDB === "undefined") return (chosen = new MemoryStore());
  try {
    const store = new IdbStore();
    // opening is the test. reading is not: a record of an old shape is skipped and a read that fails is shown by the caller
    await store.list().catch(() => []);
    chosen = store;
  } catch {
    chosen = new MemoryStore();
  }
  return chosen;
}

export interface WipeReport {
  ok: boolean;
  // what is still there, in words, when it is not ok
  remaining: string[];
}

// the steps of a wipe and the look afterwards, as one object so a test can give each a failure
export interface WipeEnv {
  deleteDatabase(): Promise<void>;
  clearLocal(): void;
  clearCaches(): Promise<void>;
  unregisterWorkers(): Promise<void>;
  // what is still there, in words. an empty list means nothing is
  look(): Promise<string[]>;
}

export function browserWipeEnv(): WipeEnv {
  return {
    deleteDatabase: () =>
      typeof indexedDB === "undefined"
        ? Promise.resolve()
        : new Promise<void>((resolve, reject) => {
            const request = indexedDB.deleteDatabase(DB);
            request.onerror = () => reject(request.error ?? new Error("The database could not be deleted."));
            // a connection in another tab closes itself when asked, so a block is only waited out, with a limit
            request.onblocked = () => {
              AbortSignal.timeout(4000).addEventListener("abort", () => reject(new Error("Another tab of the Studio is holding the record. Close it and try again.")));
            };
            request.onsuccess = () => resolve();
          }),
    clearLocal: () => {
      localStorage.clear();
      sessionStorage.clear();
    },
    clearCaches: async () => {
      if (typeof caches !== "undefined") for (const key of await caches.keys()) await caches.delete(key);
    },
    unregisterWorkers: async () => {
      for (const r of (await navigator.serviceWorker?.getRegistrations?.()) ?? []) await r.unregister();
    },
    look: async () => {
      const left: string[] = [];
      try {
        if (typeof indexedDB !== "undefined" && indexedDB.databases) {
          if ((await indexedDB.databases()).some((d) => d.name === DB)) left.push("The saved record is still there.");
        }
        if (localStorage.length > 0) left.push("Saved settings are still there.");
        if (typeof caches !== "undefined" && (await caches.keys()).length > 0) left.push("The saved copy of the app is still there.");
        if (((await navigator.serviceWorker?.getRegistrations?.()) ?? []).length > 0) left.push("The app's background worker is still registered.");
      } catch {
        // a browser that cannot be asked cannot be checked: what could be checked has been
      }
      return left;
    },
  };
}

// deletes everything this app keeps in the browser and then looks to see that it is gone: the database itself, the saved
// settings, the cached files and the service worker. it reports success only after that look
export async function wipeEverything(env: WipeEnv = browserWipeEnv()): Promise<WipeReport> {
  const remaining: string[] = [];
  const open = chosen;
  chosen = null;
  open?.close();
  const attempt = async (what: string, step: () => Promise<void> | void): Promise<void> => {
    try {
      await step();
    } catch (error) {
      remaining.push(error instanceof Error && what === "record" ? error.message : `The ${what} could not be removed.`);
    }
  };
  await attempt("record", () => env.deleteDatabase());
  await attempt("saved settings", () => env.clearLocal());
  await attempt("saved copy of the app", () => env.clearCaches());
  await attempt("background worker", () => env.unregisterWorkers());
  // the look: nothing may be left of any of it
  remaining.push(...(await env.look()));
  return { ok: remaining.length === 0, remaining };
}

// forgets the connection, so the next use opens a fresh one
export function resetStore(): void {
  chosen = null;
  opening = null;
}

export function memoryStore(): SessionStore {
  return new MemoryStore();
}

// asks the browser to keep the data when space is short. the answer is shown as it is, never assumed
export async function requestPersistence(): Promise<boolean | null> {
  try {
    if (!navigator.storage?.persist) return null;
    return await navigator.storage.persist();
  } catch {
    return null;
  }
}

export async function persistenceStatus(): Promise<boolean | null> {
  try {
    if (!navigator.storage?.persisted) return null;
    return await navigator.storage.persisted();
  } catch {
    return null;
  }
}

// the export file: one JSON document the player owns
export interface ExportFile {
  format: "melophos-studio-export";
  version: 1;
  exportedAt: string;
  sessions: SessionRecord[];
  // personal bests. absent in files made before the game
  bests?: Best[];
}

export function exportJson(records: SessionRecord[], now: Date = new Date(), bests: Best[] = []): string {
  const file: ExportFile = { format: "melophos-studio-export", version: 1, exportedAt: now.toISOString(), sessions: records, bests };
  return JSON.stringify(file, null, 2);
}

const isNumber = (v: unknown): v is number => typeof v === "number" && Number.isFinite(v);
const inRange = (v: unknown, min: number, max: number): v is number => isNumber(v) && v >= min && v <= max;
const isCount = (v: unknown, max = 1_000_000): v is number => Number.isInteger(v) && inRange(v, 0, max);
const isText = (v: unknown, min: number, max: number): v is string => typeof v === "string" && v.length >= min && v.length <= max;

// the bounds an imported or stored record must keep. a run longer than a week or a count over a million is not one this
// Studio wrote, so it is refused rather than drawn on a chart
const LIMITS = { durationMs: 7 * 86_400_000, speedPct: 1000, bar: 100_000, laps: 10_000, timingMs: 10_000, text: 200, problem: 500, origin: 300 } as const;

function validScore(raw: unknown): LapScore | null | undefined {
  if (raw === null || raw === undefined) return null;
  if (typeof raw !== "object") return undefined;
  const s = raw as Record<string, unknown>;
  if (!["expected", "hits", "misses", "wrong", "repeats"].every((k) => isCount(s[k]))) return undefined;
  if (!inRange(s["accuracy"], 0, 1)) return undefined;
  if (s["timingMs"] !== null && !inRange(s["timingMs"], -LIMITS.timingMs, LIMITS.timingMs)) return undefined;
  if ((s["late"] !== undefined && !isCount(s["late"])) || (s["notJudged"] !== undefined && !isCount(s["notJudged"]))) return undefined;
  const score: LapScore = { expected: s["expected"] as number, hits: s["hits"] as number, misses: s["misses"] as number, wrong: s["wrong"] as number, repeats: s["repeats"] as number, accuracy: s["accuracy"] as number, timingMs: s["timingMs"] as number | null };
  if (s["late"] !== undefined) score.late = s["late"] as number;
  if (s["notJudged"] !== undefined) score.notJudged = s["notJudged"] as number;
  return score;
}

// a record from an export file or the database is rebuilt field by field, so nothing the Studio does not know is kept and
// every length and number is inside what a real run can hold. a bar range or a score missing from an older record is
// none. what cannot be read comes back as the reason, in words that finish "Record 3: ..."
export function readRecord(raw: unknown): SessionRecord | string {
  if (typeof raw !== "object" || raw === null || Array.isArray(raw)) return "it is not a record";
  const r = raw as Record<string, unknown>;
  const modes = ["melody", "rhythm", "listen"];
  const hands = ["both", "left", "right"];
  if (!isText(r["id"], 1, 80)) return "its id is missing or longer than 80 characters";
  if (!isText(r["pieceId"], 1, LIMITS.text)) return "its piece id is missing or longer than 200 characters";
  if (!isText(r["pieceTitle"], 0, LIMITS.text)) return "its piece title is missing or longer than 200 characters";
  if (!isText(r["startedAt"], 1, 40) || Number.isNaN(Date.parse(r["startedAt"]))) return "its start time is not a date";
  if (!modes.includes(r["mode"] as string)) return "its mode is not Melody, Rhythm or Listen";
  if (!hands.includes(r["hand"] as string)) return "its hand is not left, right or both";
  if (!inRange(r["durationMs"], 0, LIMITS.durationMs)) return "its length is not between 0 and a week";
  if (!(inRange(r["speedPct"], 0, LIMITS.speedPct) && r["speedPct"] > 0)) return "its speed is not between 0 and 1000 per cent";
  if (!["total", "firstTime", "wrongPresses", "longestRun"].every((k) => isCount(r[k]))) return "its note counts are not whole numbers up to a million";
  if (!Number.isInteger(r["laps"]) || !inRange(r["laps"], 1, LIMITS.laps)) return "its number of laps is not between 1 and 10000";
  const bar = (v: unknown): number | null | undefined => (v === null || v === undefined ? null : Number.isInteger(v) && inRange(v, 0, LIMITS.bar) ? v : undefined);
  const fromBar = bar(r["fromBar"]);
  const toBar = bar(r["toBar"]);
  if (fromBar === undefined || toBar === undefined) return "its bar range is not whole bars";
  const score = validScore(r["score"]);
  if (score === undefined) return "its score is not one the scoring engine gives";
  if (r["scoreProblem"] !== undefined && !isText(r["scoreProblem"], 0, LIMITS.problem)) return "its note from the scoring engine is longer than 500 characters";
  if (!Array.isArray(r["missed"]) || r["missed"].length > 128) return "its list of missed keys is not a list of up to 128";
  const missed: MissedKey[] = [];
  for (let i = 0; i < r["missed"].length; i++) {
    const m: unknown = r["missed"][i];
    if (typeof m !== "object" || m === null) continue;
    const { note, count } = m as Record<string, unknown>;
    if (Number.isInteger(note) && inRange(note, 0, 127) && Number.isInteger(count) && inRange(count, 1, 1_000_000)) missed.push({ note, count });
  }
  const record: SessionRecord = {
    id: r["id"],
    pieceId: r["pieceId"],
    pieceTitle: r["pieceTitle"],
    startedAt: r["startedAt"],
    durationMs: r["durationMs"],
    mode: r["mode"] as Mode,
    hand: r["hand"] as SessionRecord["hand"],
    fromBar,
    toBar,
    speedPct: r["speedPct"],
    total: r["total"] as number,
    firstTime: r["firstTime"] as number,
    wrongPresses: r["wrongPresses"] as number,
    longestRun: r["longestRun"] as number,
    score,
    laps: r["laps"],
    missed,
  };
  if (typeof r["scoreProblem"] === "string") record.scoreProblem = r["scoreProblem"];
  return record;
}

export function validRecord(raw: unknown): SessionRecord | null {
  const r = readRecord(raw);
  return typeof r === "string" ? null : r;
}

// the records in time order and how many could not be read
export function readRecords(all: readonly unknown[]): { records: SessionRecord[]; unreadable: number } {
  const records: SessionRecord[] = [];
  let unreadable = 0;
  for (let i = 0; i < all.length; i++) {
    const r = validRecord(all[i]);
    if (r) records.push(r);
    else unreadable += 1;
  }
  records.sort((a, b) => a.startedAt.localeCompare(b.startedAt));
  return { records, unreadable };
}

// said on Progress and on export, so a record that cannot be read is never gone without a word
export const unreadableSentence = (n: number): string =>
  n === 1 ? "1 saved record could not be read and is kept but not shown." : `${n} saved records could not be read and are kept but not shown.`;

// a personal best from an export file or the database is rebuilt field by field like a record, so nothing the Studio
// does not know is kept (not even a "__proto__" key) and every text and number is inside what the game writes. its id
// must be the one the game makes from the song, the difficulty and the engine, so it cannot stand in for another best
export function readBest(raw: unknown): Best | null {
  if (typeof raw !== "object" || raw === null || Array.isArray(raw)) return null;
  const b = raw as Record<string, unknown>;
  const d = b["difficulty"];
  if (typeof d !== "object" || d === null || Array.isArray(d)) return null;
  const dd = d as Record<string, unknown>;
  const hand = dd["hand"];
  if (hand !== "both" && hand !== "left" && hand !== "right") return null;
  if (!(inRange(dd["speedPct"], 0, LIMITS.speedPct) && dd["speedPct"] > 0)) return null;
  const bar = (v: unknown): number | null | undefined => (v === null ? null : Number.isInteger(v) && inRange(v, 0, LIMITS.bar) ? v : undefined);
  const fromBar = bar(dd["fromBar"]);
  const toBar = bar(dd["toBar"]);
  if (fromBar === undefined || toBar === undefined) return null;
  const songId = b["songId"];
  const songTitle = b["songTitle"];
  const engine = b["engine"];
  const achievedAt = b["achievedAt"];
  if (!isText(songId, 1, LIMITS.text) || !isText(songTitle, 0, LIMITS.text) || !isText(engine, 1, 80)) return null;
  if (!isText(achievedAt, 1, 40) || Number.isNaN(Date.parse(achievedAt))) return null;
  if (!inRange(b["accuracy"], 0, 1)) return null;
  const counts = ["hits", "late", "misses", "wrong", "expected"] as const;
  if (!counts.every((k) => isCount(b[k]))) return null;
  if (b["notJudged"] !== undefined && !isCount(b["notJudged"])) return null;
  const difficulty = { hand, speedPct: dd["speedPct"], fromBar, toBar } as Best["difficulty"];
  const id = bestId(songId, difficulty, engine);
  if (b["id"] !== id) return null;
  return {
    id, songId, songTitle, difficulty, engine, achievedAt, accuracy: b["accuracy"],
    hits: b["hits"] as number, late: b["late"] as number, misses: b["misses"] as number, wrong: b["wrong"] as number, expected: b["expected"] as number,
    notJudged: (b["notJudged"] as number | undefined) ?? 0,
  };
}

export function readBests(all: readonly unknown[]): Best[] {
  const bests: Best[] = [];
  for (let i = 0; i < all.length; i++) {
    const b = readBest(all[i]);
    if (b) bests.push(b);
  }
  return bests;
}

// the most bests one import takes. any past it are counted as skipped
const MAX_IMPORT_BESTS = 5000;

// an import keeps a stored best that is as good or better, by the same test as judge() in game.ts
const replaces = (stored: Best | undefined, incoming: Best): boolean => stored === undefined || incoming.accuracy > stored.accuracy;

// the four ways the importer can split the hands (hands.ts)
const METHODS: readonly Method[] = ["track_name", "track_pitch", "channel_pitch", "pitch"];

// a note is held to the importer's own limits (midi-file.ts) for its length and track. a key is 0 to 127 and a channel
// 0 to 15
const validNote = (n: unknown): boolean =>
  Array.isArray(n) && n.length === 5 && inRange(n[0], 0, MAX_DURATION_MS) && inRange(n[1], 0, MAX_DURATION_MS) && Number.isInteger(n[2]) && inRange(n[2], 0, 127) && Number.isInteger(n[3]) && inRange(n[3], 0, MAX_TRACKS - 1) && Number.isInteger(n[4]) && inRange(n[4], 0, 15);

// every element is visited by index, so a hole in an array is refused rather than skipped
function everyIndex(list: readonly unknown[], ok: (v: unknown) => boolean): boolean {
  for (let i = 0; i < list.length; i++) if (!ok(list[i])) return false;
  return true;
}

// whether a piece is on the server linked now: sent there, sent to another server or not sent. a piece sent before the
// address was kept counts as on the server linked now, as it did then: the first check that server answers stores its
// address with the piece (ServerPiece)
export function whereSent(piece: StoredPiece, base: string): "here" | "elsewhere" | "nowhere" {
  if (piece.serverId === null) return "nowhere";
  return piece.serverBase === undefined || piece.serverBase === base ? "here" : "elsewhere";
}

export function validPiece(raw: unknown): raw is StoredPiece {
  if (typeof raw !== "object" || raw === null) return false;
  const p = raw as Record<string, unknown>;
  if (!isText(p["id"], 1, LIMITS.text) || !isText(p["title"], 0, LIMITS.text) || !isText(p["fileName"], 0, LIMITS.text)) return false;
  if (!isText(p["importedAt"], 1, 40) || Number.isNaN(Date.parse(p["importedAt"]))) return false;
  // the method names a key of the explanations, so only the four real ones may pass (never "constructor" or the like)
  if (!METHODS.includes(p["method"] as Method)) return false;
  if (!inRange(p["lengthMs"], 0, MAX_DURATION_MS)) return false;
  if (!(p["serverId"] === null || isText(p["serverId"], 1, LIMITS.text))) return false;
  // the server a piece was sent to (whereSent). older records have none
  // a server origin can be a 253 character host with a scheme and port, so it gets its own bound above the text one
  if (!(p["serverBase"] === undefined || isText(p["serverBase"], 1, LIMITS.origin))) return false;
  if (!(p["file"] === null || (p["file"] instanceof Uint8Array && p["file"].byteLength <= MAX_BYTES))) return false;
  if (!Array.isArray(p["notes"]) || p["notes"].length > MAX_NOTES || !everyIndex(p["notes"], validNote)) return false;
  if (!Array.isArray(p["guess"]) || p["guess"].length !== p["notes"].length || !everyIndex(p["guess"], (h) => h === "l" || h === "r")) return false;
  if (!(inRange(p["tempo"], 0, 1000) && p["tempo"] > 0) || !(Number.isInteger(p["beatsPerBar"]) && inRange(p["beatsPerBar"], 1, 64))) return false;
  const c = p["corrections"];
  if (typeof c !== "object" || c === null || Array.isArray(c)) return false;
  const count = p["notes"].length;
  return Object.entries(c).every(([k, v]) => /^(0|[1-9]\d*)$/.test(k) && Number(k) < count && (v === "left" || v === "right"));
}

export const MAX_IMPORT_BYTES = 20 * 1024 * 1024;
export const MAX_IMPORT_SESSIONS = 20000;

// a record of an import that was not taken: where it was in the file, its id if it had one and why, in words
export interface Skipped {
  index: number;
  id: string | null;
  reason: string;
}

export type ParsedExport = { ok: true; sessions: SessionRecord[]; bests: Best[]; skipped: Skipped[]; skippedBests: number } | { ok: false; reason: string };

// reads an export file and says what is wrong when it cannot. nothing is trusted: size, count and every field is checked
export function parseExport(text: string): ParsedExport {
  if (text.length > MAX_IMPORT_BYTES) return { ok: false, reason: "That file is larger than 20 MB, which is more than a Studio export holds." };
  let data: unknown;
  try {
    data = JSON.parse(text);
  } catch {
    return { ok: false, reason: "That file is not a Studio export. It is not valid JSON." };
  }
  const file = data as Partial<ExportFile> | null;
  if (!file || file.format !== "melophos-studio-export") return { ok: false, reason: "That file is not a Studio export. It does not carry the Studio's format name." };
  if (file.version !== 1) return { ok: false, reason: "That export is from a newer Studio. Update this app and try again." };
  if (!Array.isArray(file.sessions)) return { ok: false, reason: "That export has no list of sessions." };
  if (file.sessions.length > MAX_IMPORT_SESSIONS) return { ok: false, reason: `That export holds more than ${MAX_IMPORT_SESSIONS} sessions.` };
  const sessions: SessionRecord[] = [];
  const skipped: Skipped[] = [];
  for (let index = 0; index < file.sessions.length; index++) {
    const raw: unknown = file.sessions[index];
    const read = readRecord(raw);
    if (typeof read !== "string") {
      sessions.push(read);
      continue;
    }
    const id = typeof raw === "object" && raw !== null ? (raw as { id?: unknown }).id : undefined;
    // control and format characters (a right-to-left override among them) are taken out, so the id shown is the id read
    const shown = typeof id === "string" ? id.replace(/[\p{Cc}\p{Cf}]/gu, "").slice(0, 80) : "";
    skipped.push({ index, id: shown.length > 0 ? shown : null, reason: read });
  }
  const offered: unknown[] = Array.isArray(file.bests) ? file.bests.slice(0, MAX_IMPORT_BESTS) : [];
  // a hand-edited file can name one best twice. only the better one is kept, since the database compares each against
  // what it already holds and not against the others in the same file
  const better = new Map<string, Best>();
  const readable = readBests(offered);
  for (const b of readable) if (replaces(better.get(b.id), b)) better.set(b.id, b);
  const bests = [...better.values()];
  const extra = Array.isArray(file.bests) ? Math.max(0, file.bests.length - MAX_IMPORT_BESTS) : 0;
  return { ok: true, sessions, bests, skipped, skippedBests: offered.length - readable.length + extra };
}

// the sentence after an import: how many came in and, for the first few that did not, which and why
export function importSentence(r: { sessions: readonly SessionRecord[]; skipped: readonly Skipped[]; skippedBests: number }): string {
  const n = r.sessions.length;
  const parts = [`Imported ${n} ${n === 1 ? "session" : "sessions"}.`];
  const k = r.skipped.length;
  if (k > 0) {
    parts.push(`${k} could not be read and ${k === 1 ? "was" : "were"} skipped.`);
    for (const s of r.skipped.slice(0, 3)) parts.push(`Record ${s.index + 1}${s.id ? ` (${s.id})` : ""}: ${s.reason}.`);
    if (k > 3) parts.push(`And ${k - 3} more.`);
  }
  const b = r.skippedBests;
  if (b > 0) parts.push(`${b} personal ${b === 1 ? "best" : "bests"} could not be read and ${b === 1 ? "was" : "were"} skipped.`);
  return parts.join(" ");
}
