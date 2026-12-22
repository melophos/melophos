// a room for two, a teacher and a student: the keys one person presses light on the other person's screen, peer to peer.
// the two browsers find each other through the room route of the player's own server (room-protocol.ts has every
// message) and then talk directly over one data channel. the only STUN or TURN servers used are the ones that server
// hands out, so with none set the Studio asks no other address for help and only two browsers with a direct route
// connect. the round trip is timed with pings on the same channel and summarised with the same percentile maths as the
// press to frame probe.
import { LatencyProbe, type LatencyStats } from "./latency";
import {
  CLOSE,
  DATA_CHANNEL,
  MAX_HELLO_BYTES,
  MAX_NOTE_BYTES,
  MAX_RECEIVED_BYTES,
  MAX_SIGNAL_BYTES,
  JOINS_PER_WINDOW,
  JOIN_WINDOW_MS,
  SIGNALS_PER_WINDOW,
  SIGNAL_WINDOW_MS,
  readNote,
  readSignal,
  utf8Bytes,
  write,
  type IceServer,
  type NoteMessage,
  type Relayed,
  type Role,
  type Signal,
} from "./room-protocol";

// the parts of a socket the room needs, so a test can give it a fake that speaks the server's messages and close codes
export interface SignalSocket {
  send(data: string): void;
  close(code?: number, reason?: string): void;
  onopen: (() => void) | null;
  onmessage: ((event: { data: unknown }) => void) | null;
  onclose: ((event: { code: number; reason: string }) => void) | null;
  onerror: (() => void) | null;
}

export type RoomState =
  | { kind: "idle" }
  | { kind: "connecting" }
  | { kind: "waiting" }
  | { kind: "joining" }
  | { kind: "connected" }
  | { kind: "full"; message: string }
  | { kind: "ended"; message: string }
  | { kind: "closed" }
  | { kind: "failed"; message: string };

export interface RoomDeps {
  // who this person is in the room and the token their hello carries: the teacher's sign-in token or the join token
  role: Role;
  token: string;
  // opens the signalling socket or says why it cannot
  open: () => { ok: true; value: SignalSocket } | { ok: false; reason: string };
  peer: (iceServers: IceServer[]) => RTCPeerConnection;
  now: () => number;
  every: (callback: () => void, ms: number) => unknown;
  stopEvery: (handle: unknown) => void;
  after: (callback: () => void, ms: number) => unknown;
  cancel: (handle: unknown) => void;
  // what this seat has sent and when it joined. the server counts both for the seat across reconnects, so a new client
  // for the same seat carries on from the same record
  seat: SeatRecord;
}

export interface SeatRecord {
  sent: number[];
  joins: number[];
}

// one record for each seat this page has held: the role and the token that opened it
const seats = new Map<string, SeatRecord>();
export function seatFor(role: Role, token: string): SeatRecord {
  const key = `${role} ${token}`;
  let seat = seats.get(key);
  if (!seat) seats.set(key, (seat = { sent: [], joins: [] }));
  return seat;
}

export const PING_EVERY_MS = 1000;
// the round trips kept for the figures, so they describe the last few minutes and not the whole lesson
export const PINGS_KEPT = 300;
// signals waiting for the rate limit. a connection needs a handful, so this many means something has gone wrong
const MAX_QUEUED = 100;

export function browserRoomDeps(role: Role, token: string, open: RoomDeps["open"]): RoomDeps {
  return {
    role,
    token,
    open,
    peer: (iceServers) => new RTCPeerConnection({ iceServers }),
    now: () => performance.now(),
    every: (callback, ms) => window.setInterval(callback, ms),
    stopEvery: (handle) => window.clearInterval(handle as number),
    after: (callback, ms) => window.setTimeout(callback, ms),
    cancel: (handle) => window.clearTimeout(handle as number),
    seat: seatFor(role, token),
  };
}

// why the server let this person go, in words, from the close code and the reason it sent. the reason picks which limit
// it was when one code covers several. null when the code says nothing useful
export function closeWords(code: number, role: Role, reason = ""): Extract<RoomState, { message: string }> | null {
  const again = role === "teacher" ? "Make a new room." : "Ask the teacher for a new link.";
  const said = reason.toLowerCase();
  switch (code) {
    case CLOSE.goingAway:
      return { kind: "ended", message: role === "student" ? "The teacher left, so the room has ended." : "Your server closed the room." };
    case CLOSE.idle:
      if (said.includes("time limit")) return { kind: "ended", message: `The room reached the 4 hour limit your server sets, so it has ended. ${again}` };
      if (said.includes("did not join")) return { kind: "ended", message: `The teacher did not join within 30 minutes of making the room, so your server ended it. ${again}` };
      if (said.includes("idle")) return { kind: "ended", message: `Nothing was sent for 10 minutes while one person was missing, so your server ended the room. ${again}` };
      return { kind: "ended", message: `Your server ended the room because it was quiet for too long. ${again}` };
    case CLOSE.noRoom:
      return { kind: "ended", message: `Your server has no room for this link. It may have ended. ${again}` };
    case CLOSE.taken:
      return { kind: "full", message: role === "student" ? "Someone has already joined this room with its link." : "You are already in this room in another window or tab." };
    case CLOSE.policy:
      if (said.includes("too many messages")) return { kind: "failed", message: "This browser sent connection details faster than your server allows. Wait a few seconds, then leave the room and join again." };
      if (said.includes("joined too often")) return { kind: "failed", message: "This room was joined too often in the last minute. Wait a minute, then join again." };
      if (said.includes("sign-in attempts")) return { kind: "failed", message: "Your server has seen too many tries to join with a sign-in in the last minute. Wait a minute, then join again." };
      return {
        kind: "failed",
        message: role === "student" ? "Your server did not let you into this room. The link may be wrong or out of date. Ask the teacher for a new link." : "Your server did not take your sign-in for this room. Sign in again and make a new room.",
      };
    case CLOSE.tooBig:
      return { kind: "failed", message: "A message was too large for your server to pass on. Leave the room and join again." };
    default:
      return null;
  }
}

export class RoomClient {
  private socket: SignalSocket | null = null;
  private pc: RTCPeerConnection | null = null;
  private channel: RTCDataChannel | null = null;
  private pending: RTCIceCandidateInit[] = [];
  private iceServers: IceServer[] = [];
  private pinger: unknown = null;
  private nextPing = 0;
  private readonly sent = new Map<number, number>();
  // signals held back so the seat stays under the server's rate limit
  private queue: string[] = [];
  private flush: unknown = null;
  private leaving = false;
  private current: RoomState = { kind: "idle" };
  readonly latency = new LatencyProbe(PINGS_KEPT);
  onState: ((state: RoomState) => void) | null = null;
  // a note from the other person or null to put every light from them out
  onNote: ((message: Extract<NoteMessage, { t: "on" | "off" }> | null) => void) | null = null;
  // called after each answered ping with the figures so far
  onRoundTrip: ((stats: LatencyStats) => void) | null = null;

  constructor(private readonly deps: RoomDeps) {}

  get state(): RoomState {
    return this.current;
  }

  private set(state: RoomState): void {
    this.current = state;
    this.onState?.(state);
  }

  // a failure lets go of the socket and the peer at once, so joining again is never refused because this person's old
  // seat is still taken
  private fail(message: string): void {
    this.dropPeer();
    this.stopFlush();
    const socket = this.socket;
    this.socket = null;
    socket?.close(1000, "left after a failure");
    this.set({ kind: "failed", message });
  }

  // joins the room. only call this from a button press
  start(): void {
    if (this.socket) return;
    const hello = write({ type: "hello", token: this.deps.token });
    if (utf8Bytes(hello) > MAX_HELLO_BYTES) return this.fail("That room link is not complete. Ask for the link again.");
    // the server lets a seat join 6 times a minute, counted across reconnects, so the page stops short of that itself
    const now = this.deps.now();
    const joins = this.deps.seat.joins.filter((t) => now - t <= JOIN_WINDOW_MS);
    this.deps.seat.joins.splice(0, Infinity, ...joins);
    if (joins.length >= JOINS_PER_WINDOW) return this.fail("You have joined this room too often in the last minute. Wait a minute, then join again.");
    const opened = this.deps.open();
    if (!opened.ok) return this.fail(opened.reason);
    const socket = opened.value;
    this.deps.seat.joins.push(now);
    this.socket = socket;
    this.leaving = false;
    this.set({ kind: "connecting" });
    // the server waits 5 seconds for this and lets nobody in without it
    socket.onopen = () => socket.send(hello);
    socket.onmessage = (e) => {
      if (typeof e.data === "string" && utf8Bytes(e.data) > MAX_RECEIVED_BYTES) return this.fail("The other browser sent connection details larger than this page reads. Leave the room and join again.");
      void this.signal(readSignal(e.data));
    };
    socket.onerror = () => undefined;
    socket.onclose = (e) => this.closed(socket, e.code, e.reason);
  }

  private closed(socket: SignalSocket, code: number, reason: string): void {
    if (this.socket !== socket) return;
    this.socket = null;
    this.stopFlush();
    if (this.leaving) return;
    const words = closeWords(code, this.deps.role, reason);
    // the data channel carries on without the server once it is open. the server can still close the sockets while the
    // two browsers play, at its 4 hour limit or on a restart, so while connected no close code ends anything here. the
    // channel closing does that
    if (this.current.kind === "connected") return;
    if (words) {
      this.dropPeer();
      return this.set(words);
    }
    if (this.current.kind === "connecting") return this.fail("Your server did not accept the room. Check that it has the room route and that you are online.");
    this.dropPeer();
    this.set({ kind: "closed" });
  }

  private send(m: Relayed): void {
    const text = write(m);
    if (utf8Bytes(text) > MAX_SIGNAL_BYTES) return this.fail("This browser's connection details are larger than your server passes on. Leave the room and join again.");
    if (this.queue.length >= MAX_QUEUED) return this.fail("The two browsers sent more connection details than your server takes. Leave the room and join again.");
    this.queue.push(text);
    this.pump();
  }

  // sends what the rate limit allows now and comes back for the rest when the oldest send leaves the window
  private pump(): void {
    const socket = this.socket;
    if (!socket) return;
    const now = this.deps.now();
    const sent = this.deps.seat.sent;
    sent.splice(0, Infinity, ...sent.filter((t) => now - t <= SIGNAL_WINDOW_MS));
    while (this.queue.length > 0 && sent.length < SIGNALS_PER_WINDOW) {
      socket.send(this.queue.shift()!);
      sent.push(now);
    }
    if (this.queue.length > 0 && this.flush === null)
      this.flush = this.deps.after(
        () => {
          this.flush = null;
          this.pump();
        },
        Math.max(0, sent[0]! + SIGNAL_WINDOW_MS + 1 - now),
      );
  }

  private stopFlush(): void {
    if (this.flush !== null) this.deps.cancel(this.flush);
    this.flush = null;
    this.queue = [];
  }

  private async signal(m: Signal | null): Promise<void> {
    if (!m) return;
    try {
      switch (m.type) {
        case "joined":
          this.iceServers = m.iceServers;
          if (!m.peer) return this.set({ kind: "waiting" });
          this.set({ kind: "joining" });
          // the teacher makes the offer and the student answers it
          if (this.deps.role === "teacher") await this.offer();
          return;
        case "peer":
          if (m.present) {
            this.set({ kind: "joining" });
            if (this.deps.role === "teacher") await this.offer();
            return;
          }
          // the server says this when the other person's socket closes, which its idle limit does while the two still
          // play. the data channel closing is what says they have gone
          if (this.current.kind === "connected") return;
          this.dropPeer();
          this.set({ kind: "waiting" });
          return;
        case "bye":
          this.dropPeer();
          this.set({ kind: "waiting" });
          return;
        case "offer": {
          if (this.deps.role !== "student") return;
          const pc = this.makePeer();
          await pc.setRemoteDescription({ type: "offer", sdp: m.sdp });
          await this.flushCandidates();
          const answer = await pc.createAnswer();
          await pc.setLocalDescription(answer);
          this.send({ type: "answer", sdp: answer.sdp ?? "" });
          return;
        }
        case "answer":
          if (!this.pc || this.deps.role !== "teacher") return;
          await this.pc.setRemoteDescription({ type: "answer", sdp: m.sdp });
          await this.flushCandidates();
          return;
        case "candidate":
          if (!m.candidate) return;
          if (this.pc?.remoteDescription) await this.pc.addIceCandidate(m.candidate);
          else this.pending.push(m.candidate);
          return;
      }
    } catch {
      this.fail("The two browsers could not agree how to connect. Leave the room and join again.");
    }
  }

  private async flushCandidates(): Promise<void> {
    const list = this.pending;
    this.pending = [];
    for (const c of list) await this.pc?.addIceCandidate(c);
  }

  private makePeer(): RTCPeerConnection {
    // candidates can arrive before the offer they belong to, so the ones waiting are kept
    this.dropPeer(false);
    const pc = this.deps.peer(this.iceServers);
    this.pc = pc;
    pc.onicecandidate = (e) => this.send({ type: "candidate", candidate: e.candidate ? { candidate: e.candidate.candidate, sdpMid: e.candidate.sdpMid, sdpMLineIndex: e.candidate.sdpMLineIndex } : null });
    pc.ondatachannel = (e) => this.useChannel(e.channel);
    pc.onconnectionstatechange = () => {
      if (pc.connectionState === "failed") this.fail("The two browsers could not reach each other. They may need to be on the same network or a TURN server set on your server.");
    };
    return pc;
  }

  private async offer(): Promise<void> {
    const pc = this.makePeer();
    this.useChannel(pc.createDataChannel(DATA_CHANNEL, { ordered: true }));
    const offer = await pc.createOffer();
    await pc.setLocalDescription(offer);
    this.send({ type: "offer", sdp: offer.sdp ?? "" });
  }

  private useChannel(channel: RTCDataChannel): void {
    if (channel.label !== DATA_CHANNEL) return channel.close();
    this.channel = channel;
    channel.onopen = () => {
      this.set({ kind: "connected" });
      this.latency.reset();
      this.sent.clear();
      if (this.pinger !== null) this.deps.stopEvery(this.pinger);
      this.pinger = this.deps.every(() => this.ping(), PING_EVERY_MS);
    };
    channel.onclose = () => {
      if (this.channel !== channel) return;
      this.onNote?.(null);
      this.stopPings();
      if (this.current.kind === "connected")
        this.set(this.socket ? { kind: "waiting" } : { kind: "ended", message: this.deps.role === "student" ? "The connection to the teacher closed, so the room has ended. Ask the teacher for a new link." : "The connection to the student closed. Make a new room to carry on." });
    };
    channel.onmessage = (e) => this.message(readNote(e.data));
  }

  private message(m: NoteMessage | null): void {
    if (!m) return;
    if (m.t === "ping") return this.post({ t: "pong", id: m.id });
    if (m.t === "pong") {
      const at = this.sent.get(m.id);
      if (at === undefined) return;
      this.sent.delete(m.id);
      this.latency.record(at, this.deps.now());
      this.onRoundTrip?.(this.latency.stats());
      return;
    }
    if (m.t === "clear") return this.onNote?.(null);
    this.onNote?.(m);
  }

  private post(m: NoteMessage): void {
    const text = write(m);
    if (this.channel?.readyState === "open" && text.length <= MAX_NOTE_BYTES) this.channel.send(text);
  }

  private ping(): void {
    const id = this.nextPing++;
    this.sent.set(id, this.deps.now());
    // a ping with no answer after a while is dropped, so the map stays small
    if (this.sent.size > 30) this.sent.delete(this.sent.keys().next().value!);
    this.post({ t: "ping", id });
  }

  private stopPings(): void {
    if (this.pinger !== null) this.deps.stopEvery(this.pinger);
    this.pinger = null;
  }

  // a key this person pressed or let go, sent to the other person
  sendNote(note: number, on: boolean, hand: "left" | "right" = "right"): void {
    if (!Number.isInteger(note) || note < 0 || note > 127) return;
    this.post(on ? { t: "on", n: note, h: hand } : { t: "off", n: note });
  }

  roundTrip(): LatencyStats {
    return this.latency.stats();
  }

  private dropPeer(forgetCandidates = true): void {
    this.stopPings();
    if (this.channel) this.onNote?.(null);
    this.channel?.close();
    this.channel = null;
    this.pc?.close();
    this.pc = null;
    if (forgetCandidates) this.pending = [];
  }

  // leaves the room: the lights go out on both sides, the other person is told with a bye and the socket closes. when the
  // teacher leaves the server ends the room
  stop(): void {
    this.post({ t: "clear" });
    this.dropPeer();
    if (this.socket && this.current.kind !== "connecting") this.send({ type: "bye" });
    this.leaving = true;
    this.stopFlush();
    this.socket?.close(1000, "left the room");
    this.socket = null;
    this.set({ kind: "closed" });
  }
}

// the round trip in words, with the same figures the diagnostics page gives for the press to frame time
export function latencyWords(s: LatencyStats): string {
  if (s.count === 0) return "No round trip measured yet.";
  const ms = (v: number): string => `${Math.round(v)} ms`;
  return `Round trip over ${s.count} ${s.count === 1 ? "ping" : "pings"}: median ${ms(s.medianMs)}, 95th percentile ${ms(s.p95Ms)}, longest ${ms(s.maxMs)}. A note takes about half the round trip to arrive.`;
}
