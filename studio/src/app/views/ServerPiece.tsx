// the imported piece on the player's own server: send it, check how far the server has got and send the corrected split.
// it only appears when a server is linked in Settings. the server's split is the same first guess the Studio made, so
// only the player's corrections need to travel. a file is sent only after the player confirms they have the right to use
// the music. once a file is sent or checked on, the page keeps checking by itself until the server has finished with it
// (import-poll.ts). the checks stop when the player leaves the piece, signs out or links another server. Piece gives
// each piece its own panel, so nothing carries from one piece to the next. a piece is tied to the server it was sent to:
// with another server linked it counts as not sent there. nothing here has run against a real server.
import { useEffect, useId, useRef, useState, type ReactNode } from "react";
import { effectiveHands } from "../../hands";
import { guessOf } from "../../imports";
import { Link } from "../ui";
import { browserPollDeps, isFinished, pollImport } from "../import-poll";
import { diffHands, getSong, putHands, resetHands, songNotes, uploadSong, type Link as ServerLink, type ServerSong } from "../server";
import { whereSent, type StoredPiece } from "../store";
import { updatePiece } from "../runtime";
import { getSettings } from "../settings";
import { signedIn, tokenFor, useLink } from "../serverLink";

const STATE_WORD: Record<ServerSong["importState"], string> = {
  queued: "The server has the file and has not started reading it.",
  running: "The server is reading the file.",
  ready: "The server has read the file.",
  failed: "The server could not read the file.",
};

const SENT = "Sent. The server reads the file in the background. This page shows how far it has got.";

// the state in words, with the server's own reason when it could not read the file
const stateWords = (s: ServerSong): string => `${STATE_WORD[s.importState]}${s.importError ? ` ${s.importError}` : ""}`;

// the link as it is at this moment, read again before every check: the player may have signed out or linked another
// server since the checks began
function linkNow(): ServerLink | null {
  const base = getSettings().serverUrl;
  return base ? { base, token: tokenFor(base) } : null;
}

export function ServerPiece({ piece }: { piece: StoredPiece }): ReactNode {
  const link = useLink();
  const [song, setSong] = useState<ServerSong | null>(null);
  const [message, setMessage] = useState("");
  // why the last check failed. it goes as soon as a check works
  const [trouble, setTrouble] = useState("");
  const [busy, setBusy] = useState(false);
  const [rights, setRights] = useState(false);
  const [watching, setWatching] = useState(false);
  const stopPoll = useRef<(() => void) | null>(null);
  // false once the panel has gone. an upload or a check still on its way when the player leaves must not start the
  // checks after the cleanup below has run, since nothing would ever stop them
  const alive = useRef(true);
  const hint = useId();
  useEffect(() => {
    alive.current = true;
    return () => {
      alive.current = false;
      stopPoll.current?.();
      stopPoll.current = null;
    };
  }, []);
  if (!link) return null;
  const where = whereSent(piece, link.base);
  // the server's id for this piece, only when it belongs to the server linked now
  const serverId = where === "here" ? piece.serverId : null;

  // keeps checking on the file after a button press until the server has finished with it
  const watch = (id: string): void => {
    if (!alive.current) return;
    stopPoll.current?.();
    setWatching(true);
    setTrouble("");
    const base = link.base;
    stopPoll.current = pollImport({
      ...browserPollDeps(),
      hold: () => {
        if (!alive.current) return "The page has been left.";
        const now = linkNow();
        if (now?.base !== base) return "The server in Settings has changed.";
        return now.token ? null : "You have signed out of your server.";
      },
      get: () => getSong(linkNow() ?? link, id),
      onSong: (s) => {
        setSong(s);
        setTrouble("");
        // the end is said in the live region, so a screen reader hears it. it takes the place of anything said before
        if (isFinished(s)) setMessage(stateWords(s));
      },
      onError: setTrouble,
      onStop: (why, reason) => {
        stopPoll.current = null;
        if (!alive.current) return;
        setWatching(false);
        setTrouble("");
        if (why === "gave-up") setMessage("The Studio has stopped checking on its own. Press Check on the server to look again.");
        else if (why === "refused") setMessage(`The Studio has stopped checking on this piece. ${reason ?? ""}`.trim());
      },
    });
  };

  const run = async (work: () => Promise<void>): Promise<void> => {
    setBusy(true);
    try {
      await work();
    } finally {
      setBusy(false);
    }
  };

  const send = (): Promise<void> =>
    run(async () => {
      if (!piece.file) {
        setMessage("The original file is no longer kept with this piece, so it cannot be sent.");
        return;
      }
      const r = await uploadSong(link, piece.title, piece.file, { confirmed: rights });
      if (!r.ok) return setMessage(r.reason);
      // only the id and the address go into the piece as stored now: the player may have corrected hands meanwhile
      await updatePiece(piece.id, { serverId: r.value.id, serverBase: link.base });
      setSong(r.value);
      setMessage(SENT);
      if (!isFinished(r.value)) watch(r.value.id);
    });

  const refresh = (): Promise<void> =>
    run(async () => {
      if (!serverId) return;
      const r = await getSong(link, serverId);
      if (!r.ok) return setMessage(r.reason);
      // a piece sent before addresses were kept is tied to this server once this server knows it
      if (piece.serverBase === undefined) await updatePiece(piece.id, { serverBase: link.base }).catch(() => undefined);
      setSong(r.value);
      setMessage(stateWords(r.value));
      if (!isFinished(r.value)) return watch(serverId);
      // the file is finished, so checks still running from a send have nothing left to find. left running, their last
      // answer would land after whatever the player does next
      stopPoll.current?.();
      stopPoll.current = null;
      setWatching(false);
      setTrouble("");
    });

  const sendCorrections = (): Promise<void> =>
    run(async () => {
      if (!serverId) return;
      const notes = await songNotes(link, serverId);
      if (!notes.ok) return setMessage(notes.reason);
      const hands = effectiveHands(guessOf(piece), piece.corrections);
      const diff = diffHands(notes.value, piece.notes.map(([, , note], i) => ({ note, hand: hands[i] ?? "right" })));
      if (!diff.ok) return setMessage(diff.reason);
      if (diff.changes.length === 0) return setMessage("The server's hands already match yours. There was nothing to send.");
      const r = await putHands(link, serverId, diff.changes);
      if (!r.ok) return setMessage(r.reason);
      setSong(r.value);
      setMessage(`Sent ${diff.changes.length} ${diff.changes.length === 1 ? "change" : "changes"}. The server's split is now marked as corrected by you.`);
    });

  const reset = (): Promise<void> =>
    run(async () => {
      if (!serverId) return;
      const r = await resetHands(link, serverId);
      if (!r.ok) return setMessage(r.reason);
      setSong(r.value);
      setMessage("The server's split is back to its first guess. Your corrections here are unchanged.");
    });

  return (
    <section className="panel" aria-labelledby="server-piece" data-testid="server-piece">
      <h2 id="server-piece">On your own server</h2>
      {!signedIn(link) ? (
        <p>
          You need to be signed in to send this piece. <Link to={["settings", "server"]}>Sign in to your server</Link>
        </p>
      ) : serverId ? (
        <>
          <p>This piece is on your server{song ? `. ${stateWords(song)}` : "."}</p>
          {song && !isFinished(song) && song.progress !== null ? (
            <p className="import-progress" data-testid="server-piece-progress">
              <progress max={100} value={Math.round(song.progress * 100)} aria-label="How much of the file the server has read" />
              <span>About {Math.round(song.progress * 100)} per cent read.</span>
            </p>
          ) : null}
          {watching ? <p className="muted">Checking on the server by itself until it has finished.</p> : null}
          {song ? (
            <p className="muted">
              {song.noteCount === null ? "" : `${song.noteCount} notes. `}
              The server&apos;s split {song.handsEdited ? "has your corrections" : "is its own first guess"}.
            </p>
          ) : null}
          <div className="actions">
            <button type="button" onClick={() => void refresh()} disabled={busy}>
              Check on the server
            </button>
            <button type="button" onClick={() => void sendCorrections()} disabled={busy || song?.importState !== "ready"}>
              Send my corrected hands
            </button>
            <button type="button" onClick={() => void reset()} disabled={busy || song?.importState !== "ready"}>
              Put the server&apos;s hands back to its guess
            </button>
          </div>
        </>
      ) : (
        <>
          {where === "elsewhere" ? (
            <p data-testid="server-piece-elsewhere">
              This piece was sent to a different server ({piece.serverBase}). It has not been sent to the one linked now.
            </p>
          ) : null}
          <p>Send the original file to your server. It is uploaded to the address you set in Settings and nowhere else.</p>
          <p className="note" data-testid="rights-notice">
            Only send music you have the right to use, such as your own playing or a piece that is free to copy. The file is kept on your server until you delete it there.
          </p>
          <label className="check-label">
            <input type="checkbox" checked={rights} onChange={(e) => setRights(e.target.checked)} data-testid="rights-confirm" />
            <span>I have the right to use this music</span>
          </label>
          <button type="button" onClick={() => void send()} disabled={busy || !rights} aria-describedby={rights ? undefined : hint}>
            Send this piece to my server
          </button>
          {rights ? null : (
            <p id={hint} className="muted">
              Tick &quot;I have the right to use this music&quot; to send.
            </p>
          )}
        </>
      )}
      <p role="status" data-testid="server-piece-message">
        {[message, trouble ? `The Studio will ask again by itself. The last check did not work. ${trouble}` : ""].filter(Boolean).join(" ")}
      </p>
    </section>
  );
}
