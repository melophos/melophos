import { describe, expect, it } from "vitest";
import { POLL, pollImport, type PollDeps } from "./import-poll";
import type { Reply, ServerSong } from "./server";

const song = (importState: ServerSong["importState"], progress: number | null = null): ServerSong => ({ id: "s", title: "t", importState, importError: null, noteCount: null, handsMethod: null, handsEdited: false, progress });

// a clock and a page the test moves by hand. hold answers what the page's link check would say before each try
function harness(replies: Reply<ServerSong>[], hold: (() => string | null) | null = null) {
  const timers: { at: number; run: () => void; id: number }[] = [];
  let now = 0;
  let id = 0;
  let shown = true;
  let onShow: (() => void) | null = null;
  const log: string[] = [];
  const asked: number[] = [];
  const deps: PollDeps = {
    get: async () => {
      asked.push(now);
      return replies.shift() ?? { ok: true, value: song("running") };
    },
    ...(hold ? { hold } : {}),
    onSong: (s) => log.push(`song ${s.importState}${s.progress === null ? "" : ` ${s.progress}`}`),
    onError: (r) => log.push(`error ${r}`),
    onStop: (why, reason) => log.push(`stop ${why}${reason ? `: ${reason}` : ""}`),
    now: () => now,
    visible: () => shown,
    onVisible: (cb) => {
      onShow = cb;
      return () => (onShow = null);
    },
    setTimer: (run, ms) => {
      timers.push({ at: now + ms, run, id: ++id });
      return id;
    },
    clearTimer: (h) => {
      const i = timers.findIndex((t) => t.id === h);
      if (i >= 0) timers.splice(i, 1);
    },
  };
  const flush = () => new Promise((r) => setTimeout(r, 0));
  const advance = async (ms: number): Promise<void> => {
    const end = now + ms;
    for (;;) {
      timers.sort((a, b) => a.at - b.at);
      const t = timers[0];
      if (!t || t.at > end) break;
      timers.shift();
      now = t.at;
      t.run();
      await flush();
    }
    now = end;
  };
  return {
    deps,
    log,
    asked,
    advance,
    pending: () => timers.length,
    hide: () => void (shown = false),
    show: async () => {
      shown = true;
      onShow?.();
      await flush();
    },
  };
}

describe("checking on a sent file", () => {
  it("waits longer each time and stops when the file is ready", async () => {
    const h = harness([{ ok: true, value: song("queued") }, { ok: true, value: song("running", 0.5) }, { ok: true, value: song("ready") }]);
    pollImport(h.deps);
    await h.advance(60_000);
    expect(h.asked).toEqual([1000, 3000, 7000]);
    expect(h.log).toEqual(["song queued", "song running 0.5", "song ready", "stop finished"]);
    expect(h.pending()).toBe(0);
  });

  it("stops on a failed file and never waits more than the longest gap", async () => {
    const replies: Reply<ServerSong>[] = Array.from({ length: 8 }, () => ({ ok: true as const, value: song("running") }));
    replies.push({ ok: true, value: song("failed") });
    const h = harness(replies);
    pollImport(h.deps);
    await h.advance(10 * 60_000);
    const gaps = h.asked.map((t, i) => t - (h.asked[i - 1] ?? 0));
    expect(gaps).toEqual([1000, 2000, 4000, 8000, 16000, 30000, 30000, 30000, 30000]);
    expect(h.log.at(-1)).toBe("stop finished");
  });

  it("keeps going after an error, says what it was once and gives up after a bound", async () => {
    const h = harness(Array.from({ length: 100 }, () => ({ ok: false as const, reason: "The server is busy, try again in a moment.", status: 503 })));
    pollImport(h.deps);
    await h.advance(60 * 60_000);
    expect(h.asked).toHaveLength(POLL.maxTries);
    expect(h.log).toEqual(["error The server is busy, try again in a moment.", "stop gave-up"]);
  });

  it("says a failure again only when the reason changes or after a try that worked", async () => {
    const busy = { ok: false as const, reason: "The server is busy, try again in a moment.", status: 503 };
    const down = { ok: false as const, reason: "The server could not be reached.", status: null };
    // the same failure after a try that worked is new news, so it is said again
    const h = harness([busy, busy, down, down, { ok: true, value: song("running") }, down, { ok: true, value: song("ready") }]);
    pollImport(h.deps);
    await h.advance(10 * 60_000);
    expect(h.log).toEqual([`error ${busy.reason}`, `error ${down.reason}`, "song running", `error ${down.reason}`, "song ready", "stop finished"]);
  });

  for (const [status, reason] of [
    [401, "The server wants you to sign in again."],
    [403, "The server did not allow that."],
    [404, "The server does not have that."],
  ] as const) {
    it(`stops at once on ${status}, since asking again cannot change that answer`, async () => {
      const h = harness([{ ok: true, value: song("running") }, { ok: false, reason, status }]);
      pollImport(h.deps);
      await h.advance(10 * 60_000);
      expect(h.asked).toEqual([1000, 3000]);
      expect(h.log).toEqual(["song running", `stop refused: ${reason}`]);
      expect(h.pending()).toBe(0);
    });
  }

  it("waits at least as long as the server asks after 429 or 503", async () => {
    const h = harness([
      { ok: false, reason: "The server says there have been too many tries. Wait a few minutes and try again.", status: 429, retryAfterMs: 45_000 },
      { ok: false, reason: "The server is busy, try again in a moment.", status: 503, retryAfterMs: 500 },
      { ok: true, value: song("ready") },
    ]);
    pollImport(h.deps);
    await h.advance(10 * 60_000);
    // 45 s asked for in place of the 2 s wait, then a wait shorter than the next one changes nothing
    expect(h.asked).toEqual([1000, 46_000, 50_000]);
    expect(h.log.at(-1)).toBe("stop finished");
  });

  it("keeps to the server's wait when the page is shown again", async () => {
    const h = harness([{ ok: false, reason: "The server is busy, try again in a moment.", status: 503, retryAfterMs: 20_000 }, { ok: true, value: song("ready") }]);
    pollImport(h.deps);
    await h.advance(1000);
    h.hide();
    await h.advance(5000);
    await h.show();
    // shown 5 s into a 20 s wait: nothing is asked until the wait is over
    expect(h.asked).toEqual([1000]);
    await h.advance(60_000);
    expect(h.asked).toEqual([1000, 21_000]);
  });

  it("stops before a try once the player has signed out or changed server, with the reason", async () => {
    let reason: string | null = null;
    const h = harness([], () => reason);
    pollImport(h.deps);
    await h.advance(1000);
    expect(h.asked).toEqual([1000]);
    reason = "You have signed out of your server.";
    await h.advance(60_000);
    expect(h.asked).toEqual([1000]);
    expect(h.log).toEqual(["song running", "stop refused: You have signed out of your server."]);
    expect(h.pending()).toBe(0);
  });

  it("asks nothing while the page is hidden and asks at once when it is shown", async () => {
    const h = harness([{ ok: true, value: song("running") }, { ok: true, value: song("ready") }]);
    pollImport(h.deps);
    await h.advance(1000);
    expect(h.asked).toEqual([1000]);
    h.hide();
    await h.advance(10 * 60_000);
    expect(h.asked).toEqual([1000]);
    await h.show();
    expect(h.asked).toEqual([1000, 601_000]);
    expect(h.log.at(-1)).toBe("stop finished");
  });

  it("stops when told to and asks nothing more", async () => {
    const h = harness([]);
    const stop = pollImport(h.deps);
    stop();
    await h.advance(60_000);
    expect(h.asked).toEqual([]);
    expect(h.pending()).toBe(0);
  });
});
