// keeps asking the player's own server how far it has got with a sent file, so nobody has to press a button to find out.
// it starts only after a button press (sending a piece or checking on it), waits longer between each question, stops as
// soon as the file is ready or has failed and asks nothing while the page is hidden. it carries on at once when the page
// is shown again. it waits at least as long as the server asks after 429 or 503 and stops for good on an answer that
// asking again cannot change. it also stops once the player has signed out or linked another server
import type { Reply, ServerSong } from "./server";

export const POLL = { firstMs: 1000, factor: 2, maxMs: 30_000, maxTries: 40 } as const;

// signed out, not allowed and no such file: the same question would get the same answer
const FINAL = [401, 403, 404];

export interface PollDeps {
  get: () => Promise<Reply<ServerSong>>;
  // read before every try. a sentence stops the polling with that reason, null carries on
  hold?: () => string | null;
  onSong: (song: ServerSong) => void;
  // a try that failed. the same reason is said once, until a try works or the reason changes
  onError: (reason: string) => void;
  // called once when polling stops by itself: the file is finished, the tries ran out or it was refused, with the reason
  onStop: (why: "finished" | "gave-up" | "refused", reason?: string) => void;
  // the clock the timers run on, so a wait the server asked for still holds when the page is shown again
  now: () => number;
  visible: () => boolean;
  onVisible: (callback: () => void) => () => void;
  setTimer: (callback: () => void, ms: number) => unknown;
  clearTimer: (handle: unknown) => void;
}

export const isFinished = (song: ServerSong): boolean => song.importState === "ready" || song.importState === "failed";

// the wait before the try after this one
export const nextDelay = (delay: number): number => Math.min(POLL.maxMs, delay * POLL.factor);

// the parts of PollDeps the browser gives: its clock, the page's visibility and timers
export type BrowserPollDeps = Pick<PollDeps, "now" | "visible" | "onVisible" | "setTimer" | "clearTimer">;

export function browserPollDeps(): BrowserPollDeps {
  return {
    now: () => performance.now(),
    visible: () => document.visibilityState !== "hidden",
    onVisible: (callback) => {
      const listen = (): void => {
        if (document.visibilityState !== "hidden") callback();
      };
      document.addEventListener("visibilitychange", listen);
      return () => document.removeEventListener("visibilitychange", listen);
    },
    setTimer: (callback, ms) => window.setTimeout(callback, ms),
    clearTimer: (handle) => window.clearTimeout(handle as number),
  };
}

// starts polling and gives back the function that stops it
export function pollImport(deps: PollDeps): () => void {
  let delay: number = POLL.firstMs;
  let tries = 0;
  let timer: unknown = null;
  let stopped = false;
  let inFlight = false;
  // no question before this time: the server's Retry-After
  let notBefore = 0;
  // the failure said last, cleared by a try that works
  let said: string | null = null;

  const stop = (): void => {
    stopped = true;
    if (timer !== null) deps.clearTimer(timer);
    timer = null;
    unlisten();
  };

  const end = (why: "finished" | "gave-up" | "refused", reason?: string): void => {
    stop();
    deps.onStop(why, reason);
  };

  const schedule = (): void => {
    if (stopped) return;
    if (timer !== null) deps.clearTimer(timer);
    // a hidden page asks nothing. the visibility listener starts again when it is shown
    timer = deps.visible() ? deps.setTimer(tick, Math.max(delay, notBefore - deps.now())) : null;
  };

  const tick = async (): Promise<void> => {
    timer = null;
    if (stopped || inFlight) return;
    if (!deps.visible()) return;
    const held = deps.hold?.() ?? null;
    if (held !== null) return end("refused", held);
    if (tries >= POLL.maxTries) return end("gave-up");
    tries += 1;
    inFlight = true;
    const r = await deps.get();
    inFlight = false;
    if (stopped) return;
    if (r.ok) {
      said = null;
      deps.onSong(r.value);
      if (isFinished(r.value)) return end("finished");
    } else {
      if (r.status !== null && FINAL.includes(r.status)) return end("refused", r.reason);
      if (r.reason !== said) {
        said = r.reason;
        deps.onError(r.reason);
      }
      if (r.retryAfterMs) notBefore = deps.now() + r.retryAfterMs;
    }
    delay = nextDelay(delay);
    schedule();
  };

  const unlisten = deps.onVisible(() => {
    if (stopped || inFlight) return;
    // coming back to the page asks at once and starts the waits again from the shortest, unless the server asked for a
    // wait that is not over yet
    delay = POLL.firstMs;
    if (timer !== null) deps.clearTimer(timer);
    timer = null;
    if (deps.now() < notBefore) schedule();
    else void tick();
  });

  schedule();
  return stop;
}
