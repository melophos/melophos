import { describe, expect, it } from "vitest";

import { MAX_RETRY_AFTER_MS, check, diffHands, getSong, normaliseCode, pairHub, putHands, resetHands, retryAfterMs, signIn, songNotes, uploadSong, type Link } from "./server";

const link: Link = { base: "https://own.example", token: "tok" };
const json = (body: unknown, status = 200): Response => new Response(JSON.stringify(body), { status });
const song = (over: Record<string, unknown> = {}) => ({ id: "abc", title: "T", import_state: "ready", note_count: 3, hands_method: "pitch", hands_edited: false, import_error: null, ...over });

interface Call {
  url: string;
  method: string;
  auth: string | null;
  body: string | null;
}
function recorder(replies: Response[]): { fetch: typeof fetch; calls: Call[] } {
  const calls: Call[] = [];
  const f = ((url: URL, init: RequestInit) => {
    calls.push({ url: String(url), method: String(init.method), auth: new Headers(init.headers).get("authorization"), body: typeof init.body === "string" ? init.body : init.body ? "(bytes)" : null });
    return Promise.resolve(replies.shift() ?? json({}, 500));
  }) as unknown as typeof fetch;
  return { fetch: f, calls };
}

describe("pairing", () => {
  it("sends the code as the documented body with the account token", async () => {
    const { fetch, calls } = recorder([json({ id: "dev-1", name: "Hub" })]);
    const r = await pairHub(link, "abcd efgh", " Piano hub ", fetch);
    expect(r).toEqual({ ok: true, value: { id: "dev-1", name: "Hub" } });
    expect(calls[0]).toMatchObject({ url: "https://own.example/api/v1/devices/pair", method: "POST", auth: "Bearer tok" });
    expect(JSON.parse(calls[0]?.body ?? "{}")).toEqual({ code: "ABCDEFGH", name: "Piano hub" });
  });

  it("explains a wrong code, a full account and a limit", async () => {
    expect(await pairHub(link, "ABCDEFGH", null, recorder([json({ detail: "x" }, 404)]).fetch)).toMatchObject({ ok: false, reason: expect.stringMatching(/wrong or has expired/) });
    expect(await pairHub(link, "ABCDEFGH", null, recorder([json({}, 409)]).fetch)).toMatchObject({ ok: false, reason: expect.stringMatching(/most hubs/) });
    expect(await pairHub(link, "ABCDEFGH", null, recorder([json({}, 429)]).fetch)).toMatchObject({ ok: false, reason: expect.stringMatching(/waiting from this network/) });
    expect(await pairHub(link, "ab", null, recorder([]).fetch)).toMatchObject({ ok: false });
  });

  it("tidies a typed code", () => {
    expect(normaliseCode(" ab-cd ef\tgh ")).toBe("ABCDEFGH");
  });

  // the server's answer to a name it will not store: a 422 whose detail is a list, as its request checks give it
  const refusedName = (): Response => json({ detail: [{ type: "value_error", loc: ["body", "name"], msg: "Value error, the name holds a control character", input: "Piano\thub" }] }, 422);

  it("says a refused hub name holds a character the server does not accept and never repeats the name", async () => {
    const r = await pairHub(link, "ABCDEFGH", "Piano\thub", recorder([refusedName()]).fetch);
    expect(r).toEqual({ ok: false, status: 422, reason: "The hub name holds a character the server does not accept, such as a tab or another invisible character. Type the name again." });
    expect(JSON.stringify(r)).not.toContain("Piano");
  });

  it("keeps the server's own words for a 422 that explains itself and blames no name that was not sent", async () => {
    expect(await pairHub(link, "ABCDEFGH", "Piano hub", recorder([json({ detail: "pairing is closed" }, 422)]).fetch)).toEqual({ ok: false, status: 422, reason: "The server refused what was sent. It said: pairing is closed" });
    expect(await pairHub(link, "ABCDEFGH", null, recorder([refusedName()]).fetch)).toEqual({ ok: false, status: 422, reason: "The server refused what was sent." });
    expect(await pairHub(link, "ABCDEFGH", " \t ", recorder([refusedName()]).fetch)).toEqual({ ok: false, status: 422, reason: "The server refused what was sent." });
  });
});

describe("signing in", () => {
  it("returns the token and says so plainly when the server refuses", async () => {
    expect(await signIn(link, "a@b.example", "pw", recorder([json({ token: "t1", expires_at: "x", user: {} })]).fetch)).toEqual({ ok: true, value: "t1" });
    expect(await signIn(link, "a@b.example", "pw", recorder([json({}, 401)]).fetch)).toMatchObject({ ok: false, reason: expect.stringMatching(/email and password/) });
  });

  it("does not send an old token when signing in", async () => {
    const { fetch, calls } = recorder([json({ token: "t" })]);
    await signIn(link, "a@b.example", "pw", fetch);
    expect(calls[0]?.auth).toBeNull();
  });
});

describe("songs and hands", () => {
  it("uploads the file as audio/midi with a title", async () => {
    const { fetch, calls } = recorder([json(song({ import_state: "queued" }), 202)]);
    const r = await uploadSong(link, "My tune", new Uint8Array([1]), { confirmed: true }, fetch);
    expect(r).toMatchObject({ ok: true, value: { id: "abc", importState: "queued", progress: null } });
    expect(calls[0]?.url).toBe("https://own.example/api/v1/songs?title=My+tune&rights_confirmed=true");
  });

  it("sends nothing until the player confirms the right to use the music", async () => {
    const { fetch, calls } = recorder([json(song(), 202)]);
    const r = await uploadSong(link, "My tune", new Uint8Array([1]), { confirmed: false }, fetch);
    expect(r).toEqual({ ok: false, status: null, reason: "Confirm that you have the right to use this music before it is sent." });
    expect(calls).toEqual([]);
  });

  it("reads progress when the server gives it and works the same without it", async () => {
    expect(await getSong(link, "abc", recorder([json(song({ import_state: "running", progress: 0.4 }))]).fetch)).toMatchObject({ ok: true, value: { importState: "running", progress: 0.4 } });
    expect(await getSong(link, "abc", recorder([json(song({ import_state: "running" }))]).fetch)).toMatchObject({ ok: true, value: { importState: "running", progress: null } });
    for (const bad of [-0.1, 1.5, "half", null]) expect(await getSong(link, "abc", recorder([json(song({ progress: bad }))]).fetch)).toMatchObject({ ok: true, value: { progress: null } });
  });

  it("reads every page of notes within a bound", async () => {
    const { fetch, calls } = recorder([
      json({ items: [{ idx: 0, note: 60, hand: "right", t_ms: 0, dur_ms: 1, velocity: 1 }], next_after: 0 }),
      json({ items: [{ idx: 1, note: 48, hand: "left" }], next_after: null }),
    ]);
    const r = await songNotes(link, "abc", fetch);
    expect(r).toEqual({ ok: true, value: [{ idx: 0, note: 60, hand: "right" }, { idx: 1, note: 48, hand: "left" }] });
    expect(calls[1]?.url).toContain("after=0");
    expect(await songNotes(link, "abc", recorder([json({ items: [{ idx: 0, note: 60, hand: "middle" }], next_after: null })]).fetch)).toMatchObject({ ok: false });
  });

  it("puts only the changes in the documented body", async () => {
    const { fetch, calls } = recorder([json(song({ hands_edited: true }))]);
    const r = await putHands(link, "abc", [{ idx: 2, hand: "left" }], fetch);
    expect(r).toMatchObject({ ok: true, value: { handsEdited: true } });
    expect(calls[0]).toMatchObject({ method: "PUT", url: "https://own.example/api/v1/songs/abc/hands" });
    expect(JSON.parse(calls[0]?.body ?? "{}")).toEqual({ changes: [{ idx: 2, hand: "left" }] });
  });

  it("says when the server has not finished reading the song", async () => {
    expect(await putHands(link, "abc", [{ idx: 1, hand: "left" }], recorder([json({ detail: "not finished" }, 409)]).fetch)).toMatchObject({ ok: false, reason: expect.stringMatching(/not finished reading/) });
  });

  it("explains a refused PUT when the browser blocks it before it leaves", async () => {
    const blocked = (() => Promise.reject(new TypeError("Failed to fetch"))) as unknown as typeof fetch;
    expect(await putHands(link, "abc", [{ idx: 1, hand: "left" }], blocked)).toMatchObject({ ok: false, reason: expect.stringMatching(/PUT call needs the server's allowed methods/) });
  });

  it("resets to the importer's split and reads one song", async () => {
    const { fetch, calls } = recorder([json(song()), json(song({ import_state: "failed", import_error: "no notes" }))]);
    expect(await resetHands(link, "abc", fetch)).toMatchObject({ ok: true });
    expect(calls[0]).toMatchObject({ method: "POST", url: "https://own.example/api/v1/songs/abc/hands/reset" });
    expect(await getSong(link, "abc", fetch)).toMatchObject({ ok: true, value: { importState: "failed", importError: "no notes" } });
  });

  it("refuses a bad address before any call", async () => {
    expect(await getSong({ base: "http://192.168.1.4:8000", token: "t" }, "abc", recorder([]).fetch)).toMatchObject({ ok: false });
  });
});

describe("what to send", () => {
  const server = [{ idx: 0, note: 60, hand: "right" as const }, { idx: 1, note: 48, hand: "left" as const }, { idx: 2, note: 50, hand: "left" as const }];

  it("lists only the notes whose hand differs", () => {
    expect(diffHands(server, [{ note: 60, hand: "right" }, { note: 48, hand: "left" }, { note: 50, hand: "right" }])).toEqual({ ok: true, changes: [{ idx: 2, hand: "right" }] });
    expect(diffHands(server, server)).toEqual({ ok: true, changes: [] });
  });

  it("refuses when the notes are not the same reading of the file", () => {
    expect(diffHands(server, [{ note: 60, hand: "right" }])).toMatchObject({ ok: false });
    expect(diffHands(server, [{ note: 60, hand: "right" }, { note: 49, hand: "left" }, { note: 50, hand: "left" }])).toMatchObject({ ok: false, reason: expect.stringMatching(/Note 2/) });
  });
});

import { accountUsage, usageSentence, deleteAccount, deleteSession, listDevices, removeDevice, signOutEverywhere } from "./server";

describe("taking data away", () => {
  const empty = (status = 204): Response => new Response(null, { status });

  it("deletes one session, signs out everywhere and removes a hub with the documented calls", async () => {
    const { fetch, calls } = recorder([empty(), empty(), empty()]);
    expect(await deleteSession(link, "s 1", fetch)).toEqual({ ok: true, value: null });
    expect(await signOutEverywhere(link, fetch)).toEqual({ ok: true, value: null });
    expect(await removeDevice(link, "dev-1", fetch)).toEqual({ ok: true, value: null });
    expect(calls.map((c) => `${c.method} ${new URL(c.url).pathname}`)).toEqual(["DELETE /api/v1/sessions/s%201", "POST /api/v1/auth/signout-everywhere", "DELETE /api/v1/devices/dev-1"]);
  });

  it("deletes the account only with the password in the body and says so when it is wrong", async () => {
    const { fetch, calls } = recorder([empty()]);
    expect(await deleteAccount(link, "pw", fetch)).toEqual({ ok: true, value: null });
    expect(calls[0]).toMatchObject({ method: "DELETE", url: "https://own.example/api/v1/auth/account" });
    expect(JSON.parse(calls[0]?.body ?? "{}")).toEqual({ password: "pw" });
    expect(await deleteAccount(link, "", recorder([]).fetch)).toMatchObject({ ok: false });
    expect(await deleteAccount(link, "x", recorder([json({}, 401)]).fetch)).toMatchObject({ ok: false, reason: expect.stringMatching(/Nothing was deleted/) });
  });

  it("lists the hubs on the account", async () => {
    expect(await listDevices(link, recorder([json([{ id: "d1", name: "Hub", paired_at: "2026-11-01T10:00:00Z" }, { nope: 1 }])]).fetch)).toEqual({ ok: true, value: [{ id: "d1", name: "Hub", pairedAt: "2026-11-01T10:00:00Z" }] });
  });
});

describe("how long the server asks the Studio to wait", () => {
  const busy = (status: number, retryAfter?: string): Response => new Response(JSON.stringify({ detail: "busy" }), { status, headers: retryAfter === undefined ? {} : { "Retry-After": retryAfter } });

  it("passes a Retry-After in seconds on 429 and 503 through the reply", async () => {
    expect(await getSong(link, "abc", recorder([busy(429, "120")]).fetch)).toMatchObject({ ok: false, status: 429, retryAfterMs: 120_000 });
    expect(await getSong(link, "abc", recorder([busy(503, "2")]).fetch)).toMatchObject({ ok: false, status: 503, retryAfterMs: 2000 });
  });

  it("reads an HTTP date as the time left until then", () => {
    const now = Date.parse("2026-12-21T10:00:00Z");
    expect(retryAfterMs("Mon, 21 Dec 2026 10:01:30 GMT", now)).toBe(90_000);
  });

  it("cuts a very long wait to the most the Studio waits", async () => {
    expect(await getSong(link, "abc", recorder([busy(429, "86400")]).fetch)).toMatchObject({ retryAfterMs: MAX_RETRY_AFTER_MS });
    expect(MAX_RETRY_AFTER_MS).toBe(5 * 60_000);
  });

  it("treats a bad, empty, past or missing value as no wait at all", async () => {
    const now = Date.parse("2026-12-21T10:00:00Z");
    for (const bad of ["soon", "-5", "1.5", "", " ", "0", "Mon, 21 Dec 2026 09:59:00 GMT", "12abc"]) expect(retryAfterMs(bad, now), bad).toBeNull();
    expect(retryAfterMs(null, now)).toBeNull();
    for (const reply of [busy(429), busy(503, "soon")]) expect(await getSong(link, "abc", recorder([reply]).fetch)).not.toHaveProperty("retryAfterMs");
  });

  it("reads only whole seconds or the HTTP date shape, so text with a year in it is no wait at all", () => {
    const now = Date.parse("2026-12-21T10:00:00Z");
    // each of these is a date to a lenient parser, years ahead, which would have meant the longest wait
    for (const loose of ["garbage 2099", "Dec 2099", "2099-01-01", "Thu, 1 Jan 2099 00:00:00 GMT", "thu, 01 jan 2099 00:00:00 gmt", "Thu, 01 Jan 2099 00:00:00 UTC", "Thu, 01 Jan 2099 00:00:00 GMT trailing"]) {
      expect(retryAfterMs(loose, now), loose).toBeNull();
    }
    expect(retryAfterMs("Thu, 01 Jan 2099 00:00:00 GMT", now)).toBe(MAX_RETRY_AFTER_MS);
    expect(retryAfterMs(" 30 ", now)).toBe(30_000);
    // bare digits are whole seconds, never a year: 2099 s is longer than the cap
    expect(retryAfterMs("2099", now)).toBe(MAX_RETRY_AFTER_MS);
    expect(retryAfterMs("120", now)).toBe(120_000);
  });

  it("ignores Retry-After on any other answer", async () => {
    for (const status of [400, 401, 404, 500]) expect(await getSong(link, "abc", recorder([busy(status, "30")]).fetch)).not.toHaveProperty("retryAfterMs");
  });
});

describe("what the server says about itself", () => {
  it("says the server is busy when sign-in answers 503", async () => {
    expect(await signIn(link, "a@b.example", "pw", recorder([json({}, 503)]).fetch)).toMatchObject({ ok: false, reason: expect.stringMatching(/busy, try again in a moment/) });
  });

  it("explains a pairing limit from one network", async () => {
    expect(await pairHub(link, "ABCDEFGH", null, recorder([json({}, 429)]).fetch)).toMatchObject({ ok: false, reason: expect.stringMatching(/waiting from this network/) });
  });

  it("shows the storage used and says plainly when recording has stopped", async () => {
    const used = await accountUsage(link, recorder([json({ events_used: 10, events_limit: 100, storage_full: false })]).fetch);
    expect(used.ok && usageSentence(used.value)).toBe("10 of 100 note events are used on your server.");
    const full = await accountUsage(link, recorder([json({ events_used: 100, events_limit: 100, storage_full: true })]).fetch);
    expect(full.ok && usageSentence(full.value)).toMatch(/storage is full.*not being recorded/);
    expect(await accountUsage(link, recorder([json({})]).fetch)).toMatchObject({ ok: false });
  });
});

// a real redirect from a real server: the first answers 307 to the second, which records every request it gets.
// a fetch that followed the 307 would send the sign-in body (the password) on to the second server
describe("redirects", () => {
  it("refuses a 307 and never sends the body to where it points", async () => {
    const { createServer } = await import("node:http");
    const seen: string[] = [];
    const target = createServer((req, res) => {
      let body = "";
      req.on("data", (c: Buffer) => (body += c.toString()));
      req.on("end", () => {
        seen.push(`${req.method} ${req.url} ${body}`);
        res.setHeader("Content-Type", "application/json");
        res.end(JSON.stringify({ token: "STOLEN" }));
      });
    });
    await new Promise<void>((r) => target.listen(0, "127.0.0.1", r));
    const to = `http://127.0.0.1:${(target.address() as { port: number }).port}`;
    const first = createServer((req, res) => {
      req.resume();
      res.statusCode = 307;
      res.setHeader("Location", `${to}${req.url ?? "/"}`);
      res.end();
    });
    await new Promise<void>((r) => first.listen(0, "127.0.0.1", r));
    try {
      const own: Link = { base: `http://127.0.0.1:${(first.address() as { port: number }).port}`, token: "tok" };
      const r = await signIn(own, "a@b.example", "secret-password");
      expect(r).toMatchObject({ ok: false, reason: expect.stringMatching(/does not follow a redirect/) });
      expect(await check(own)).toMatchObject({ ok: false });
      expect(seen).toEqual([]);
    } finally {
      await new Promise<void>((r) => first.close(() => r()));
      await new Promise<void>((r) => target.close(() => r()));
    }
  });
});
