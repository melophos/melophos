import { describe, expect, it } from "vitest";
import { HANDOFF_MS, OUTCOME_WORDS, awaitReturn, finishLink, finishReturn, heldReturn, outcomeWords, readReturn, spotifyAuthorise, spotifyStatus, spotifyUnlink, takeReturn, type Bus, type Outcome, type SpotifyReturn } from "./spotify";
import type { Link } from "./server";

const STATE = "Qk7rT2xVb9LmN4pZs8WcY1dHf6Gj3KaEu0RoXiBn5Mq";
const CODE = "AQBx-code_from.spotify~1";
const signedIn: Link = { base: "https://own.example", token: "mpa_teacher" };
const signedOut: Link = { base: "https://own.example", token: null };

// the server's Spotify routes as docs/integrations.md lists them, plus the finish route the Studio sends the code to.
// each call is kept so a test can say exactly what was sent
function server(answers: Partial<Record<string, { status: number; body?: unknown }>> = {}) {
  const calls: { method: string; path: string; auth: string | null; body: unknown }[] = [];
  const fetchImpl = (async (url: URL, init: RequestInit) => {
    const u = new URL(String(url));
    const method = String(init.method);
    calls.push({ method, path: u.pathname, auth: new Headers(init.headers).get("authorization"), body: typeof init.body === "string" ? JSON.parse(init.body) : null });
    const a = answers[`${method} ${u.pathname}`] ?? { status: 404, body: { detail: "Not Found" } };
    return a.status === 204 ? new Response(null, { status: 204 }) : new Response(JSON.stringify(a.body ?? {}), { status: a.status });
  }) as unknown as typeof fetch;
  return { fetchImpl, calls };
}

// tabs of one browser on one origin: a message reaches every other tab, never the one that sent it
function bus() {
  const tabs = new Set<{ handlers: Set<(m: unknown) => void> }>();
  const sent: unknown[] = [];
  const tab = (): Bus => {
    const me = { handlers: new Set<(m: unknown) => void>() };
    tabs.add(me);
    return {
      post: (m) => {
        sent.push(m);
        const copy = structuredClone(m);
        for (const t of tabs) if (t !== me) for (const h of t.handlers) queueMicrotask(() => h(copy));
      },
      listen: (h) => {
        me.handlers.add(h);
        return () => me.handlers.delete(h);
      },
    };
  };
  return { tab, sent };
}

const settle = async (): Promise<void> => {
  for (let i = 0; i < 20; i++) await new Promise((r) => setTimeout(r, 0));
};
// a clock the returning tab waits on, which lets other tabs run between steps
const fakeWait = () => {
  let waited = 0;
  return { wait: async (ms: number) => ((waited += ms), settle()), waited: () => waited };
};

describe("Spotify's return to the Studio", () => {
  it("reads a code or a refusal with its state and nothing else", () => {
    expect(readReturn(`?code=${CODE}&state=${STATE}`)).toEqual({ state: STATE, code: CODE, error: null });
    expect(readReturn(`?error=access_denied&state=${STATE}`)).toEqual({ state: STATE, code: null, error: "access_denied" });
    for (const bad of ["", `?code=${CODE}`, `?state=${STATE}`, `?code=${CODE}&error=access_denied&state=${STATE}`, `?code=${CODE}&state=short`, `?code=${"a".repeat(1025)}&state=${STATE}`, `?code=a%20b&state=${STATE}`, `?error=<b>&state=${STATE}`, `?code=${CODE}&state=${STATE}%2F`])
      expect(readReturn(bad), bad).toBeNull();
  });

  it("takes the code out of the address and its history entry at once", () => {
    const replaced: string[] = [];
    let told = 0;
    expect(takeReturn({ pathname: "/studio/", search: `?code=${CODE}&state=${STATE}` }, { replaceState: (_d, _t, url) => void replaced.push(String(url)) }, () => void told++)).toBe(true);
    expect(replaced).toEqual(["/studio/#/settings/server"]);
    expect(told).toBe(1);
    expect(heldReturn()).toEqual({ state: STATE, code: CODE, error: null });
    // handed out once
    expect(heldReturn()).toBeNull();
    // any other query is left alone
    expect(takeReturn({ pathname: "/", search: "?state=x" }, { replaceState: () => void replaced.push("no") }, () => undefined)).toBe(false);
    expect(replaced).toHaveLength(1);
  });
});

describe("the Spotify routes", () => {
  it("reads the status with the account's token", async () => {
    const s = server({ "GET /api/v1/integrations/spotify": { status: 200, body: { configured: true, linked: true, scope: ["user-top-read", "user-read-recently-played"], linked_at: "2026-12-20T09:00:00Z" } } });
    expect(await spotifyStatus(signedIn, s.fetchImpl)).toEqual({ ok: true, value: { configured: true, linked: true, scope: ["user-top-read", "user-read-recently-played"], linkedAt: "2026-12-20T09:00:00Z" } });
    expect(s.calls).toEqual([{ method: "GET", path: "/api/v1/integrations/spotify", auth: "Bearer mpa_teacher", body: null }]);
    expect(await spotifyStatus(signedIn, server({ "GET /api/v1/integrations/spotify": { status: 200, body: { linked: "yes" } } }).fetchImpl)).toMatchObject({ ok: false });
    expect(await spotifyStatus(signedIn, server().fetchImpl)).toMatchObject({ ok: false, reason: expect.stringContaining("newer version") });
  });

  it("takes only Spotify's own page from the authorise answer, with its state", async () => {
    const url = `https://accounts.spotify.com/authorize?client_id=c&response_type=code&redirect_uri=x&scope=user-top-read&state=${STATE}`;
    const ok = server({ "GET /api/v1/integrations/spotify/authorise": { status: 200, body: { url } } });
    expect(await spotifyAuthorise(signedIn, ok.fetchImpl)).toEqual({ ok: true, value: { url, state: STATE } });
    for (const bad of [`https://evil.example/authorize?state=${STATE}`, `http://accounts.spotify.com/authorize?state=${STATE}`, "https://accounts.spotify.com/authorize", "not a url"])
      expect(await spotifyAuthorise(signedIn, server({ "GET /api/v1/integrations/spotify/authorise": { status: 200, body: { url: bad } } }).fetchImpl), bad).toMatchObject({ ok: false, reason: expect.stringContaining("not Spotify's") });
    expect(await spotifyAuthorise(signedIn, server({ "GET /api/v1/integrations/spotify/authorise": { status: 503, body: { detail: "x" } } }).fetchImpl)).toMatchObject({ ok: false, reason: OUTCOME_WORDS.unset });
    expect(await spotifyAuthorise(signedIn, server({ "GET /api/v1/integrations/spotify/authorise": { status: 429, body: { detail: "x" } } }).fetchImpl)).toMatchObject({ ok: false, reason: expect.stringContaining("too many tries") });
  });

  it("unlinks with a delete", async () => {
    const s = server({ "DELETE /api/v1/integrations/spotify": { status: 204 } });
    expect(await spotifyUnlink(signedIn, s.fetchImpl)).toEqual({ ok: true, value: null });
    expect(s.calls).toEqual([{ method: "DELETE", path: "/api/v1/integrations/spotify", auth: "Bearer mpa_teacher", body: null }]);
  });

  it("finishes the link with the state and code and the account's own sign-in", async () => {
    const s = server({ "POST /api/v1/integrations/spotify/finish": { status: 200, body: { linked: true } } });
    expect(await finishLink(signedIn, { state: STATE, code: CODE, error: null }, s.fetchImpl)).toBe("linked");
    expect(s.calls).toEqual([{ method: "POST", path: "/api/v1/integrations/spotify/finish", auth: "Bearer mpa_teacher", body: { state: STATE, code: CODE } }]);
  });

  it("puts every answer in words", async () => {
    const finish = async (status: number): Promise<Outcome> => finishLink(signedIn, { state: STATE, code: CODE, error: null }, server({ "POST /api/v1/integrations/spotify/finish": { status, body: { detail: "x" } } }).fetchImpl);
    expect(await finish(204)).toBe("linked");
    for (const s of [400, 403, 404, 409, 410]) expect(await finish(s), String(s)).toBe("other");
    expect(await finish(401)).toBe("signin");
    expect(await finish(422)).toBe("invalid");
    expect(await finish(429)).toBe("busy");
    expect(await finish(502)).toBe("unreachable");
    expect(await finish(503)).toBe("unset");
    expect(await finish(500)).toMatchObject({ problem: expect.stringContaining("500") });
    expect(outcomeWords("refused")).toBe("You said no on Spotify's page, so nothing was linked.");
    expect(outcomeWords("other")).toContain("started by another account, has expired or was used already");
    expect(outcomeWords("invalid")).toContain("not one your server accepts");
    expect(outcomeWords("busy")).toContain("too many tries");
    expect(outcomeWords("unreachable")).toContain("could not reach Spotify");
    expect(outcomeWords({ problem: "Odd." })).toBe("Odd.");
  });

  it("sends nothing for a refusal or without a sign-in", async () => {
    const s = server();
    expect(await finishLink(signedIn, { state: STATE, code: null, error: "access_denied" }, s.fetchImpl)).toBe("refused");
    expect(await finishLink(signedOut, { state: STATE, code: CODE, error: null }, s.fetchImpl)).toBe("signin");
    expect(s.calls).toEqual([]);
  });
});

describe("finishing in the tab that started the link", () => {
  const back: SpotifyReturn = { state: STATE, code: CODE, error: null };

  it("hands the code to the signed-in tab that asked for this state, which sends it once", async () => {
    const s = server({ "POST /api/v1/integrations/spotify/finish": { status: 200, body: {} } });
    const b = bus();
    const outcomes: Outcome[] = [];
    // an older tab waits on another state. the second tab asked for this one
    awaitReturn(b.tab(), "x".repeat(43), () => signedIn, (o) => outcomes.push(o), s.fetchImpl);
    awaitReturn(b.tab(), STATE, () => signedIn, (o) => outcomes.push(o), s.fetchImpl);
    const clock = fakeWait();
    // the tab Spotify sent back to has no sign-in: the token lives in memory only
    expect(await finishReturn(back, signedOut, { bus: b.tab(), wait: clock.wait, id: () => "t1" })).toBe("linked");
    expect(outcomes).toEqual(["linked"]);
    expect(s.calls.map((c) => [c.path, c.auth, c.body])).toEqual([["/api/v1/integrations/spotify/finish", "Bearer mpa_teacher", { state: STATE, code: CODE }]]);
    // the state is used once: the same return again reaches nobody
    expect(await finishReturn(back, signedOut, { bus: b.tab(), wait: fakeWait().wait, id: () => "t2" })).toBe("signin");
    expect(s.calls).toHaveLength(1);
  });

  it("asks for a sign-in and sends nothing when no tab started this link", async () => {
    const s = server();
    const b = bus();
    awaitReturn(b.tab(), "y".repeat(43), () => signedIn, () => undefined, s.fetchImpl);
    const clock = fakeWait();
    expect(await finishReturn(back, signedOut, { bus: b.tab(), wait: clock.wait, id: () => "t1" })).toBe("signin");
    expect(clock.waited()).toBe(HANDOFF_MS);
    expect(s.calls).toEqual([]);
  });

  it("does not send from a starting tab that has since signed out", async () => {
    const s = server();
    const b = bus();
    const outcomes: Outcome[] = [];
    awaitReturn(b.tab(), STATE, () => signedOut, (o) => outcomes.push(o), s.fetchImpl);
    expect(await finishReturn(back, signedOut, { bus: b.tab(), wait: fakeWait().wait, id: () => "t1" })).toBe("signin");
    expect(outcomes).toEqual(["signin"]);
    expect(s.calls).toEqual([]);
  });

  it("finishes here when this tab is signed in", async () => {
    const s = server({ "POST /api/v1/integrations/spotify/finish": { status: 409, body: { detail: "not yours" } } });
    const b = bus();
    expect(await finishReturn(back, signedIn, { bus: b.tab(), wait: fakeWait().wait, id: () => "t1", fetchImpl: s.fetchImpl })).toBe("other");
    expect(b.sent).toEqual([]);
    expect(s.calls).toHaveLength(1);
  });

  it("says no was said on Spotify at once and lets the starting tab stop waiting", async () => {
    const s = server();
    const b = bus();
    const outcomes: Outcome[] = [];
    awaitReturn(b.tab(), STATE, () => signedIn, (o) => outcomes.push(o), s.fetchImpl);
    const clock = fakeWait();
    expect(await finishReturn({ state: STATE, code: null, error: "access_denied" }, signedIn, { bus: b.tab(), wait: clock.wait, id: () => "t1" })).toBe("refused");
    expect(clock.waited()).toBe(0);
    await settle();
    expect(outcomes).toEqual(["refused"]);
    expect(s.calls).toEqual([]);
  });

  it("ignores messages that are not a return or a result", async () => {
    const s = server();
    const b = bus();
    const outcomes: Outcome[] = [];
    awaitReturn(b.tab(), STATE, () => signedIn, (o) => outcomes.push(o), s.fetchImpl);
    const other = b.tab();
    for (const m of [null, "return", { t: "return", id: 1, state: STATE, code: CODE, error: null }, { t: "return", id: "a", state: STATE, code: 5, error: null }]) other.post(m);
    await settle();
    expect(outcomes).toEqual([]);
    expect(s.calls).toEqual([]);
  });
});
