// linking a Spotify account on the player's own server, finished by the Studio with the account's own sign-in. the
// server's redirect address (SPOTIFY_REDIRECT_URI) is this page's address with no # part: an OAuth redirect address may
// not carry a fragment. the bare page is served by any static host with no rewrite rules. Spotify sends the browser
// back to it with ?code=&state= or ?error=&state=. the entry point sees a state in the query and loads this module,
// which takes the three values out of the address at once so the code is never kept in history.
//
// the sign-in token lives in this page's memory only, so the tab Spotify sends back to is a fresh page with no token. the
// link is started from a signed-in tab and Spotify's page opens in a new one. the returning tab hands the code over a
// same-origin BroadcastChannel to the tab that asked for that state, which sends {state, code} to the server with its
// own sign-in. no tab answers within a few seconds: the person is told to sign in and link again and nothing is sent.
// the server checks the state belongs to the signed-in account, so a code from someone else's link is refused there too.
//
// the finish route: POST {state, code} with the account's token. it answers 200 {linked, scope}, 400 for a state that has
// expired, was used or belongs to another account and for wider scopes than asked, 401, 422 for a code or state too
// long, 429 after 20 tries an hour, 502 when Spotify did not answer and 503 when Spotify is not set up.
import { call, type Link, type Reply } from "./server";

export const SPOTIFY_PATH = "/api/v1/integrations/spotify";
export const SPOTIFY_FINISH_PATH = `${SPOTIFY_PATH}/finish`;
// where the Studio shows the outcome once the address is cleaned
export const RETURN_ROUTE = "#/settings/server";
export const CHANNEL = "melophos-spotify";
// how long the returning tab waits for the tab that started the link
export const HANDOFF_MS = 3000;

export interface SpotifyStatus {
  configured: boolean;
  linked: boolean;
  scope: string[];
  linkedAt: string | null;
}

// what Spotify put on the redirect address. code and error are never both set
export interface SpotifyReturn {
  state: string;
  code: string | null;
  error: string | null;
}

export type Outcome = "linked" | "refused" | "other" | "invalid" | "busy" | "unreachable" | "signin" | "unset" | { problem: string };

export const OUTCOME_WORDS: Record<Exclude<Outcome, { problem: string }>, string> = {
  linked: "Spotify is linked to your account on your server.",
  refused: "You said no on Spotify's page, so nothing was linked.",
  other: "This link was started by another account, has expired or was used already, so nothing was linked. Start linking again from this page.",
  invalid: "The answer from Spotify was not one your server accepts, so nothing was linked. Start linking again from this page.",
  busy: "Your server says there have been too many tries to link Spotify this hour. Try again later.",
  unreachable: "Your server could not reach Spotify, so nothing was linked. Try again later.",
  signin: "Sign in to your server on this page, then link Spotify again. Nothing was sent.",
  unset: "Spotify is not set up on your server, so it cannot be linked.",
};

export const outcomeWords = (o: Outcome): string => (typeof o === "string" ? OUTCOME_WORDS[o] : o.problem);

// the server makes the state with 32 random bytes in URL-safe base64. a little room either way, nothing else
const STATE = /^[A-Za-z0-9_-]{16,100}$/;
// Spotify's codes are URL-safe text. the server refuses one over 1024 characters
const CODE = /^[A-Za-z0-9._~-]{1,1024}$/;
const ERROR = /^[a-z_]{1,64}$/;

// the three values from an address's query. null when they are not a Spotify return
export function readReturn(search: string): SpotifyReturn | null {
  const q = new URLSearchParams(search);
  const state = q.get("state") ?? "";
  const code = q.get("code");
  const error = q.get("error");
  if (!STATE.test(state)) return null;
  if (code !== null && error === null && CODE.test(code)) return { state, code, error: null };
  if (error !== null && code === null && ERROR.test(error)) return { state, code: null, error };
  return null;
}

let held: SpotifyReturn | null = null;

// called once at start-up when the query has a state: keeps the return in memory and replaces the address with the
// settings page, so the code leaves the address bar and the history entry at once
export function takeReturn(at: Pick<Location, "pathname" | "search"> = location, hist: Pick<History, "replaceState"> = history, notify: () => void = () => window.dispatchEvent(new HashChangeEvent("hashchange"))): boolean {
  const r = readReturn(at.search);
  if (!r) return false;
  held = r;
  hist.replaceState(null, "", `${at.pathname}${RETURN_ROUTE}`);
  notify();
  return true;
}

// the return kept at start-up, handed out once
export function heldReturn(): SpotifyReturn | null {
  const r = held;
  held = null;
  return r;
}

export async function spotifyStatus(link: Link, fetchImpl?: typeof fetch): Promise<Reply<SpotifyStatus>> {
  const r = await call<Record<string, unknown>>(link, "GET", SPOTIFY_PATH, {}, fetchImpl);
  if (!r.ok) return r.status === 404 ? { ...r, reason: "Your server does not have the Spotify link. It needs a newer version of the MELOPHOS server." } : r;
  const v = r.value;
  if (typeof v["configured"] !== "boolean" || typeof v["linked"] !== "boolean") return { ok: false, status: 200, reason: "Your server answered with something that is not a Spotify status." };
  const scope = Array.isArray(v["scope"]) ? v["scope"].filter((s): s is string => typeof s === "string").slice(0, 8) : [];
  return { ok: true, value: { configured: v["configured"], linked: v["linked"], scope, linkedAt: typeof v["linked_at"] === "string" ? v["linked_at"] : null } };
}

// the address of Spotify's own page for this link and the state it carries. only Spotify's accounts host is accepted
export async function spotifyAuthorise(link: Link, fetchImpl?: typeof fetch): Promise<Reply<{ url: string; state: string }>> {
  const r = await call<{ url?: unknown }>(link, "GET", `${SPOTIFY_PATH}/authorise`, {}, fetchImpl);
  if (!r.ok) {
    if (r.status === 503) return { ...r, reason: OUTCOME_WORDS.unset };
    if (r.status === 429) return { ...r, reason: OUTCOME_WORDS.busy };
    return r;
  }
  let url: URL;
  try {
    url = new URL(String(r.value.url));
  } catch {
    return { ok: false, status: 200, reason: "Your server answered with an address that is not Spotify's." };
  }
  const state = url.searchParams.get("state") ?? "";
  if (url.protocol !== "https:" || url.host !== "accounts.spotify.com" || !STATE.test(state)) return { ok: false, status: 200, reason: "Your server answered with an address that is not Spotify's." };
  return { ok: true, value: { url: url.href, state } };
}

export async function spotifyUnlink(link: Link, fetchImpl?: typeof fetch): Promise<Reply<null>> {
  return call<null>(link, "DELETE", SPOTIFY_PATH, {}, fetchImpl);
}

// sends the code to the server with this tab's sign-in and puts the answer in one of the outcomes
export async function finishLink(link: Link, r: SpotifyReturn, fetchImpl?: typeof fetch): Promise<Outcome> {
  if (r.error !== null || r.code === null) return "refused";
  if (!link.token) return "signin";
  const reply = await call<unknown>(link, "POST", SPOTIFY_FINISH_PATH, { body: JSON.stringify({ state: r.state, code: r.code }), headers: { "Content-Type": "application/json" } }, fetchImpl);
  if (reply.ok) return "linked";
  switch (reply.status) {
    case 400:
    case 403:
    case 404:
    case 409:
    case 410:
      return "other";
    case 401:
      return "signin";
    case 422:
      return "invalid";
    case 429:
      return "busy";
    case 502:
    case 504:
      return "unreachable";
    case 503:
      return "unset";
    default:
      return { problem: reply.reason };
  }
}

// ---- the hand-over between the returning tab and the tab that started the link

export interface Bus {
  post(message: unknown): void;
  listen(handler: (message: unknown) => void): () => void;
}

export function browserBus(): Bus | null {
  if (typeof BroadcastChannel === "undefined") return null;
  const channel = new BroadcastChannel(CHANNEL);
  return {
    post: (m) => channel.postMessage(m),
    listen: (handler) => {
      const on = (e: MessageEvent): void => handler(e.data);
      channel.addEventListener("message", on);
      return () => channel.removeEventListener("message", on);
    },
  };
}

type Handed = { t: "return"; id: string; state: string; code: string | null; error: string | null };
type Answered = { t: "result"; id: string; outcome: Outcome };

const isObject = (v: unknown): v is Record<string, unknown> => typeof v === "object" && v !== null;
const readHanded = (m: unknown): Handed | null =>
  isObject(m) && m["t"] === "return" && typeof m["id"] === "string" && typeof m["state"] === "string" && (typeof m["code"] === "string" || m["code"] === null) && (typeof m["error"] === "string" || m["error"] === null)
    ? { t: "return", id: m["id"], state: m["state"], code: m["code"], error: m["error"] }
    : null;
const readOutcome = (o: unknown): Outcome | null => (typeof o === "string" && o in OUTCOME_WORDS ? (o as Outcome) : isObject(o) && typeof o["problem"] === "string" ? { problem: o["problem"].slice(0, 300) } : null);

// the tab that asked for a link waits for its one state. any other state is left alone. the state is used
// once
export function awaitReturn(bus: Bus, state: string, link: () => Link | null, done: (o: Outcome) => void, fetchImpl?: typeof fetch): () => void {
  const stop = bus.listen((m) => {
    const handed = readHanded(m);
    if (!handed || handed.state !== state) return;
    stop();
    const now = link();
    const r = { state: handed.state, code: handed.code, error: handed.error };
    void (now ? finishLink(now, r, fetchImpl) : Promise.resolve<Outcome>(r.error !== null ? "refused" : "signin")).then((outcome) => {
      const answer: Answered = { t: "result", id: handed.id, outcome };
      bus.post(answer);
      done(outcome);
    });
  });
  return stop;
}

export interface FinishDeps {
  bus: Bus | null;
  wait: (ms: number) => Promise<void>;
  id: () => string;
  fetchImpl?: typeof fetch;
}

// the returning tab: a refusal needs nothing sent. signed in here, it finishes the link itself. otherwise it hands the
// return to the tab that started it and shows what that tab got back. it asks for a sign-in when none answers
export async function finishReturn(r: SpotifyReturn, link: Link | null, deps: FinishDeps): Promise<Outcome> {
  if (link?.token && r.error === null) return finishLink(link, r, deps.fetchImpl);
  const bus = deps.bus;
  if (!bus) return r.error !== null ? "refused" : "signin";
  const id = deps.id();
  const got: { outcome: Outcome | null } = { outcome: null };
  const stop = bus.listen((m) => {
    if (isObject(m) && m["t"] === "result" && m["id"] === id) got.outcome = readOutcome(m["outcome"]);
  });
  const handed: Handed = { t: "return", id, ...r };
  bus.post(handed);
  if (r.error !== null) {
    stop();
    return "refused";
  }
  const step = 100;
  for (let waited = 0; waited < HANDOFF_MS && got.outcome === null; waited += step) await deps.wait(step);
  stop();
  return got.outcome ?? "signin";
}

let finishing: Promise<Outcome> | null = null;

// finishes the return kept at start-up once, however many times the panel showing it is drawn
export function finishHeld(link: Link | null, deps: FinishDeps): Promise<Outcome> | null {
  if (finishing) return finishing;
  const r = heldReturn();
  if (!r) return null;
  finishing = finishReturn(r, link, deps);
  return finishing;
}
