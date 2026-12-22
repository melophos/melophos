// a room by link: the teacher makes it, shares the link and both press Join. the keys one presses light on the other's
// screen. the two browsers meet through the room route of the player's own server and then connect directly. nothing is
// sent until Join is pressed. the link carries the join token after the #, which no request ever sends. tested against a
// fake socket that speaks the server's messages and close codes. it has not been tried between two networks or with two
// hubs.
import { useEffect, useRef, useState, type ReactNode } from "react";
import { KeyboardView, type Cue } from "../../instrument/keyboard-view";
import { noteLabel } from "../../notes";
import { DEFAULT_PROFILE } from "../../profile";
import { validJoinToken, validRoomId, type Role } from "../../room-protocol";
import { RoomClient, browserRoomDeps, latencyWords, type RoomDeps, type RoomState } from "../../rooms";
import { hrefFor, navigate, roomLink } from "../router";
import { midi } from "../runtime";
import { createRoom, openRoomSocket } from "../server";
import { signedIn, useLink } from "../serverLink";
import { useSettings } from "../settings";
import { Icon, Link } from "../ui";

// the rooms this browser made in this visit, so the person who made one joins it as its teacher with their own sign-in.
// a reload forgets them along with the sign-in, which lives in memory too
const made = new Set<string>();
// the join token of each room joined in this visit. it leaves the address once Join is pressed, so a reload asks for the
// link again
const joinTokens = new Map<string, string>();
// the line naming what the other person played is spoken at most this often, so fast playing does not flood a reader
const SAY_EVERY_MS = 1000;

const WORDS: Record<RoomState["kind"], { headline: string; problem: boolean }> = {
  idle: { headline: "Not in the room yet.", problem: false },
  connecting: { headline: "Asking your server for the room.", problem: false },
  waiting: { headline: "In the room. Waiting for the other person to join.", problem: false },
  joining: { headline: "The other person is here. Connecting to their browser.", problem: false },
  connected: { headline: "Connected. Keys pressed on either side light on the other.", problem: false },
  full: { headline: "This room already has two people in it.", problem: true },
  ended: { headline: "The room has ended.", problem: true },
  closed: { headline: "You have left the room.", problem: false },
  failed: { headline: "The room could not connect.", problem: true },
};

// notes from middle C up light as the right hand and notes below it as the left
const handFor = (note: number): "left" | "right" => (note >= 60 ? "right" : "left");

export function Room({ id, joinToken: inAddress }: { id: string; joinToken: string }): ReactNode {
  if (!id) return <NewRoom />;
  const joinToken = inAddress || (joinTokens.get(id) ?? "");
  if (!validRoomId(id) || !validJoinToken(joinToken))
    return (
      <>
        <h1>Room</h1>
        <p className="note" role="alert">
          <Icon name="warning" /> That room link is not complete. Ask for the link again or <Link to={["room"]}>make a new room</Link>.
        </p>
      </>
    );
  return <InRoom id={id} joinToken={joinToken} />;
}

function Explainer(): ReactNode {
  return (
    <p>
      A room lets a teacher and a student see each other&apos;s keys light up as they play, for a lesson at a distance. The two browsers find each other through your own server and then connect directly, so each one learns the other&apos;s network address. Only the keys pressed and short timing checks travel between them. The only other servers used to help them connect are any STUN or TURN servers your server&apos;s owner has set. Without them two people on different networks may not be able to join. That has not been tried yet. The room ends when the teacher leaves. Your server also closes a room that stays empty or quiet for too long before the two connect.
    </p>
  );
}

function NewRoom(): ReactNode {
  const link = useLink();
  const [busy, setBusy] = useState(false);
  const [problem, setProblem] = useState<string | null>(null);
  const make = async (): Promise<void> => {
    if (!link) return;
    setBusy(true);
    setProblem(null);
    const r = await createRoom(link);
    setBusy(false);
    if (r.ok) {
      made.add(r.value.room);
      navigate(["room", r.value.room, r.value.joinToken]);
    } else setProblem(r.reason);
  };
  return (
    <>
      <h1>Room</h1>
      <section className="panel" aria-labelledby="room-new">
        <h2 id="room-new">Make a room</h2>
        <Explainer />
        {!link ? (
          <p>
            Rooms go through your own server. <Link to={["settings", "server"]}>Add your server&apos;s address</Link> first.
          </p>
        ) : !signedIn(link) ? (
          <p>
            Making a room needs you to be signed in to your server at {link.base}. <Link to={["settings", "server"]}>Sign in</Link>. The other person only needs the link and the same server address.
          </p>
        ) : (
          <>
            <p className="muted">Your server at {link.base} makes the room and a key to it that nobody can guess. The link carries that key, so send it only to your student. You join as the room&apos;s teacher.</p>
            <button type="button" className="button-primary" onClick={() => void make()} disabled={busy} data-testid="room-make">
              {busy ? "Asking your server for a room" : "Make a room"}
            </button>
          </>
        )}
        {problem ? (
          <p className="state-line" data-kind="problem" role="alert" data-testid="room-make-failed">
            <Icon name="warning" />
            <span>{problem}</span>
          </p>
        ) : null}
      </section>
    </>
  );
}

function InRoom({ id, joinToken }: { id: string; joinToken: string }): ReactNode {
  const link = useLink();
  const settings = useSettings();
  const [state, setState] = useState<RoomState>({ kind: "idle" });
  const [latency, setLatency] = useState("No round trip measured yet.");
  const [last, setLast] = useState<string | null>(null);
  const [copied, setCopied] = useState(false);
  const room = useRef<RoomClient | null>(null);
  const keyboardHost = useRef<HTMLDivElement>(null);
  const keyboard = useRef<KeyboardView | null>(null);
  const sayTimer = useRef<number | null>(null);
  const toSay = useRef<string | null>(null);
  const share = roomLink(id, joinToken);
  // the person who made the room joins with their sign-in as its teacher. everyone else is the student, with the link's key
  const role: Role = made.has(id) && link?.token ? "teacher" : "student";
  const names = { naming: settings.naming, octave: settings.octave, accidental: settings.accidental };

  useEffect(() => {
    const host = keyboardHost.current;
    if (!host) return;
    const kb = new KeyboardView(host, {
      lowest: DEFAULT_PROFILE.lowest,
      highest: DEFAULT_PROFILE.highest,
      names,
      labels: settings.labels,
      onKey: (note, on) => {
        kb.setHeld(note, on);
        room.current?.sendNote(note, on, handFor(note));
      },
    });
    keyboard.current = kb;
    midi.onNote = (n) => {
      kb.setHeld(n.note, n.on);
      room.current?.sendNote(n.note, n.on, handFor(n.note));
    };
    return () => {
      midi.onNote = null;
      kb.destroy();
      keyboard.current = null;
      room.current?.stop();
      room.current = null;
      if (sayTimer.current !== null) window.clearTimeout(sayTimer.current);
    };
    // the keyboard is built once for the room
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, []);

  // the newest line is shown at once and then held back until a second has passed, keeping only the latest
  const say = (text: string): void => {
    toSay.current = text;
    if (sayTimer.current !== null) return;
    setLast(text);
    sayTimer.current = window.setTimeout(() => {
      sayTimer.current = null;
      const later = toSay.current;
      if (later !== null && later !== text) say(later);
    }, SAY_EVERY_MS);
  };

  const join = (): void => {
    if (!link) return;
    // a client left over from a failure or a second press holds a seat. it goes first, so this join is never refused as full
    room.current?.stop();
    room.current = null;
    keyboard.current?.setCues([]);
    setLatency("No round trip measured yet.");
    // the join token leaves the address now. the room keeps it in memory for this visit only
    joinTokens.set(id, joinToken);
    history.replaceState(history.state, "", hrefFor(["room", id]));
    const lit = new Map<number, Cue>();
    // the browser's socket has the four handlers the room uses, with an event argument the room does not need
    const token = role === "teacher" && link.token ? link.token : joinToken;
    const client = new RoomClient(browserRoomDeps(role, token, () => openRoomSocket(link, id) as unknown as ReturnType<RoomDeps["open"]>));
    client.onState = setState;
    client.onRoundTrip = (stats) => setLatency(latencyWords(stats));
    client.onNote = (m) => {
      if (m === null) lit.clear();
      else if (m.t === "on") {
        lit.set(m.n, { note: m.n, hand: m.h, role: "remote" });
        say(`The other person played ${noteLabel(m.n, names)}.`);
      } else lit.delete(m.n);
      keyboard.current?.setCues([...lit.values()]);
    };
    room.current = client;
    client.start();
  };

  const leave = (): void => {
    room.current?.stop();
    room.current = null;
    keyboard.current?.setCues([]);
    setLast(null);
  };

  const words = WORDS[state.kind];
  const inside = state.kind === "connecting" || state.kind === "waiting" || state.kind === "joining" || state.kind === "connected";

  return (
    <>
      <h1>Room</h1>
      <section className="panel" aria-labelledby="room-share" data-testid="room">
        <h2 id="room-share">Share this room</h2>
        <Explainer />
        <label className="stack-label">
          <span className="field-label">Link to this room</span>
          <input type="text" readOnly value={share} onFocus={(e) => e.currentTarget.select()} data-testid="room-link" />
        </label>
        <div className="actions">
          <button
            type="button"
            onClick={() => {
              void navigator.clipboard?.writeText(share).then(() => setCopied(true));
            }}
          >
            Copy the link
          </button>
          {!link ? null : inside ? (
            <button type="button" onClick={leave} data-testid="room-leave">
              Leave the room
            </button>
          ) : (
            <button type="button" className="button-primary" onClick={join} data-testid="room-join">
              Join the room
            </button>
          )}
        </div>
        {copied ? <p className="muted">The link is copied. Send it to the other person.</p> : null}
        {!link ? (
          <p>
            Rooms go through your own server, so both people need the same server address saved. <Link to={["settings", "server"]}>Add your server&apos;s address</Link> first.
          </p>
        ) : (
          <p className="muted">
            The room goes through your server at {link.base}. You are {role === "teacher" ? "the teacher: your browser starts the connection and the room ends when you leave" : "the student"}.
          </p>
        )}
        <p className="state-line" data-kind={words.problem ? "problem" : "ok"} data-state={state.kind} role="status" data-testid="room-state">
          <Icon name={words.problem ? "warning" : state.kind === "connected" ? "tick" : "info"} />
          <strong>{words.headline}</strong>
          {state.kind === "failed" || state.kind === "full" || state.kind === "ended" ? <span> {state.message}</span> : null}
        </p>
        {state.kind === "connected" ? <p data-testid="room-latency">{latency}</p> : null}
      </section>
      <section className="panel" aria-labelledby="room-keys">
        <h2 id="room-keys">Keys</h2>
        <p>The other person&apos;s keys light on the rail above these keys with the usual shapes: a disc for the right hand and a square for the left. Notes from middle C up are sent as the right hand and notes below it as the left.</p>
        <div ref={keyboardHost} />
        <p className="muted" aria-live="polite" aria-atomic="true" data-testid="room-last">
          {last ?? "Nothing played by the other person yet."}
        </p>
      </section>
    </>
  );
}
