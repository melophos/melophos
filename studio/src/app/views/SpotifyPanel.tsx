// the Spotify link on the player's own server: its status, linking, unlinking and the outcome when Spotify sends the
// browser back. spotify.ts has the flow and why the link finishes in the tab that started it.
import { useEffect, useRef, useState, type ReactNode } from "react";
import { awaitReturn, browserBus, finishHeld, outcomeWords, spotifyAuthorise, spotifyStatus, spotifyUnlink, type Outcome, type SpotifyStatus } from "../spotify";
import { tokenFor, useLink } from "../serverLink";
import { Icon } from "../ui";

const SCOPE_WORDS: Record<string, string> = {
  "user-top-read": "your most played tracks",
  "user-read-recently-played": "what you played recently",
};

const longDate = (iso: string | null): string => {
  const d = iso ? new Date(iso) : null;
  return d && !Number.isNaN(d.getTime()) ? ` on ${d.toLocaleDateString("en-GB", { day: "numeric", month: "long", year: "numeric" })}` : "";
};

const wait = (ms: number): Promise<void> => new Promise((r) => setTimeout(r, ms));
const newId = (): string => (typeof crypto !== "undefined" && "randomUUID" in crypto ? crypto.randomUUID() : String(Math.random()).slice(2));

export function SpotifyPanel(): ReactNode {
  const link = useLink();
  const [status, setStatus] = useState<SpotifyStatus | null>(null);
  const [problem, setProblem] = useState<string | null>(null);
  const [outcome, setOutcome] = useState<Outcome | null>(null);
  const [spotifyUrl, setSpotifyUrl] = useState<string | null>(null);
  const [busy, setBusy] = useState(false);
  const stopWaiting = useRef<(() => void) | null>(null);

  const refresh = async (): Promise<void> => {
    if (!link?.token) return setStatus(null);
    const r = await spotifyStatus(link);
    if (r.ok) {
      setStatus(r.value);
      setProblem(null);
    } else setProblem(r.reason);
  };

  // a return from Spotify kept at start-up is finished once, here or in the tab that started the link
  useEffect(() => {
    let live = true;
    const pending = finishHeld(link, { bus: browserBus(), wait, id: newId });
    void pending?.then((o) => {
      if (!live) return;
      setOutcome(o);
      void refresh();
    });
    return () => {
      live = false;
    };
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, []);

  useEffect(() => {
    void refresh();
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [link?.token, link?.base]);

  useEffect(() => () => stopWaiting.current?.(), []);

  const start = async (): Promise<void> => {
    if (!link?.token) return;
    setBusy(true);
    setOutcome(null);
    setProblem(null);
    const r = await spotifyAuthorise(link);
    setBusy(false);
    if (!r.ok) return setProblem(r.reason);
    setSpotifyUrl(r.value.url);
    const bus = browserBus();
    if (!bus) return setProblem("This browser cannot pass the answer from Spotify back to this tab, so the link cannot be finished here.");
    stopWaiting.current?.();
    const base = link.base;
    stopWaiting.current = awaitReturn(
      bus,
      r.value.state,
      () => ({ base, token: tokenFor(base) }),
      (o) => {
        setSpotifyUrl(null);
        setOutcome(o);
        void refresh();
      },
    );
  };

  const unlink = async (): Promise<void> => {
    if (!link?.token) return;
    setBusy(true);
    const r = await spotifyUnlink(link);
    setBusy(false);
    if (!r.ok) return setProblem(r.reason);
    setOutcome(null);
    setProblem(null);
    await refresh();
  };

  const redirect = typeof location === "undefined" ? "" : `${location.origin}${location.pathname}`;

  return (
    <section className="panel" aria-labelledby="spotify-title" data-testid="spotify">
      <h2 id="spotify-title">Spotify</h2>
      <p>Your server can read the titles and artists of the tracks you play most and played recently on Spotify, to suggest pieces to learn. No audio comes from Spotify and nothing else is read. Linking is optional.</p>
      <p className="state-line" role="status" aria-live="polite" data-kind={outcome === "linked" ? "ok" : outcome ? "problem" : "ok"} data-testid="spotify-outcome">
        {outcome ? (
          <>
            <Icon name={outcome === "linked" ? "tick" : "warning"} />
            <span>{outcomeWords(outcome)}</span>
          </>
        ) : null}
      </p>
      {!link ? null : !link.token ? (
        <p>Sign in to your server above to see or change the Spotify link.</p>
      ) : !status ? (
        <p className="muted">{problem ?? "Asking your server about Spotify."}</p>
      ) : !status.configured ? (
        <p>
          Spotify is not set up on your server. Its owner sets <code>SPOTIFY_CLIENT_ID</code>, <code>SPOTIFY_CLIENT_SECRET</code> and <code>SPOTIFY_REDIRECT_URI</code>. For this Studio the redirect address is <code>{redirect}</code>.
        </p>
      ) : status.linked ? (
        <>
          <p data-testid="spotify-status">
            Linked{longDate(status.linkedAt)}. Your server may read {status.scope.map((s) => SCOPE_WORDS[s] ?? s).join(" and ") || "your listening"}.
          </p>
          <div className="actions">
            <button type="button" onClick={() => void unlink()} disabled={busy} data-testid="spotify-unlink">
              Unlink Spotify
            </button>
          </div>
        </>
      ) : (
        <>
          <p data-testid="spotify-status">Not linked.</p>
          <div className="actions">
            <button type="button" className="button-primary" onClick={() => void start()} disabled={busy} data-testid="spotify-link">
              {busy ? "Asking your server" : "Link Spotify"}
            </button>
            {spotifyUrl ? (
              <a className="button" href={spotifyUrl} target="_blank" rel="noopener noreferrer" data-testid="spotify-continue">
                Continue on Spotify&apos;s page
              </a>
            ) : null}
          </div>
          {spotifyUrl ? <p className="muted">Spotify&apos;s page opens in a new tab. Keep this tab open and signed in: it finishes the link when Spotify sends you back.</p> : null}
        </>
      )}
      {status && problem ? (
        <p className="state-line" data-kind="problem" role="alert">
          <Icon name="warning" />
          <span>{problem}</span>
        </p>
      ) : null}
    </section>
  );
}
