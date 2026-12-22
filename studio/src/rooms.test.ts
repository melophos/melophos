import { describe, expect, it } from "vitest";
import { CLOSE, MAX_RECEIVED_BYTES, SIGNALS_PER_WINDOW, readIceServers, readNote, readSignal, socketPathFor, validJoinToken, validRoomId, write, type IceServer } from "./room-protocol";
import { RoomClient, closeWords, latencyWords, seatFor, type RoomDeps, type RoomState, type SeatRecord, type SignalSocket } from "./rooms";
import { createRoom, openRoomSocket, roomSocketUrl } from "./app/server";

const ROOM = "AbCdEfGhIjKlMnOpQrSt_-";
const JOIN = `mpr_${"a1B2-_".repeat(7)}x`;
const OWNER = "mpa_teacher-sign-in";

describe("the room messages", () => {
  it("reads only whole room ids and join tokens", () => {
    expect(validRoomId(ROOM)).toBe(true);
    for (const bad of ["", "short", `${ROOM}x`, "a".repeat(21) + "/", "../../../etc/passwd...."]) expect(validRoomId(bad), bad).toBe(false);
    expect(JOIN).toHaveLength(47);
    expect(validJoinToken(JOIN)).toBe(true);
    for (const bad of ["", OWNER, `${JOIN}x`, JOIN.slice(0, -1), `mpa_${JOIN.slice(4)}`, `${JOIN.slice(0, -1)}/`]) expect(validJoinToken(bad), bad).toBe(false);
  });

  it("asks the server for a room with the account's token and takes the room from its answer", async () => {
    const calls: { url: string; method: string; auth: string | null }[] = [];
    const reply = (body: unknown, status = 200) =>
      (async (url: URL, init: RequestInit) => {
        calls.push({ url: String(url), method: String(init.method), auth: new Headers(init.headers).get("authorization") });
        return new Response(JSON.stringify(body), { status });
      }) as unknown as typeof fetch;
    const link = { base: "https://own.example", token: OWNER };
    const made = { room_id: ROOM, join_token: JOIN, join_expires_in: 1800, idle_expires_in: 600, socket_path: `/api/v1/rooms/${ROOM}/ws`, ice_servers: [{ urls: ["stun:stun.own.example:3478"] }] };
    expect(await createRoom(link, reply(made, 201))).toEqual({
      ok: true,
      value: { room: ROOM, joinToken: JOIN, socketPath: `/api/v1/rooms/${ROOM}/ws`, joinExpiresIn: 1800, idleExpiresIn: 600, iceServers: [{ urls: ["stun:stun.own.example:3478"] }] },
    });
    expect(calls[0]).toEqual({ url: "https://own.example/api/v1/rooms", method: "POST", auth: `Bearer ${OWNER}` });
    expect(await createRoom(link, reply({ ...made, room_id: "../x" }))).toMatchObject({ ok: false, reason: "Your server answered with something that is not a room." });
    expect(await createRoom(link, reply({ ...made, join_token: "mpr_short" }))).toMatchObject({ ok: false, reason: "Your server answered with something that is not a room." });
    expect(await createRoom(link, reply({ ...made, socket_path: "https://elsewhere.example/ws" }))).toMatchObject({ ok: false, reason: expect.stringContaining("socket") });
    expect(await createRoom(link, reply({ detail: "no" }, 401))).toMatchObject({ ok: false, reason: expect.stringContaining("sign in again") });
    expect(await createRoom(link, reply({ detail: "full" }, 409))).toMatchObject({ ok: false, reason: expect.stringContaining("as many rooms open") });
    expect(await createRoom(link, reply({ detail: "slow down" }, 429))).toMatchObject({ ok: false, reason: expect.stringContaining("too many rooms") });
    expect(await createRoom(link, reply({ detail: "busy" }, 503))).toMatchObject({ ok: false, reason: expect.stringContaining("Try again later") });
    expect(await createRoom(link, reply({ detail: "Not Found" }, 404))).toMatchObject({ ok: false, reason: expect.stringContaining("newer version") });
    calls.length = 0;
    expect(await createRoom({ ...link, token: null }, reply(made))).toMatchObject({ ok: false, reason: expect.stringContaining("Sign in") });
    expect(calls).toEqual([]);
  });

  it("reads every message the server sends and nothing else", () => {
    expect(readSignal('{"type":"joined","role":"student","peer":false,"ice_servers":[]}')).toEqual({ type: "joined", role: "student", peer: false, iceServers: [] });
    expect(readSignal('{"type":"joined","role":"admin","peer":false,"ice_servers":[]}')).toBeNull();
    expect(readSignal('{"type":"peer","present":true}')).toEqual({ type: "peer", present: true });
    expect(readSignal('{"type":"peer"}')).toBeNull();
    // the server adds who sent a relayed message, which the client does not need
    expect(readSignal('{"type":"offer","sdp":"v=0","from":"teacher"}')).toEqual({ type: "offer", sdp: "v=0" });
    expect(readSignal('{"type":"bye","from":"student"}')).toEqual({ type: "bye" });
    expect(readSignal('{"type":"offer","sdp":""}')).toBeNull();
    expect(readSignal('{"type":"candidate","candidate":null}')).toEqual({ type: "candidate", candidate: null });
    expect(readSignal('{"type":"candidate","candidate":{"candidate":"c","sdpMid":"0","sdpMLineIndex":0}}')).toEqual({ type: "candidate", candidate: { candidate: "c", sdpMid: "0", sdpMLineIndex: 0 } });
    // the server writes a relayed message again with non-ASCII escaped and "from" added, so a 16 KiB offer arrives larger
    const relayed = JSON.stringify({ type: "offer", sdp: "x".repeat(16 * 1024 - 25), from: "teacher" });
    expect(relayed.length).toBeGreaterThan(16 * 1024);
    expect(readSignal(relayed)).toMatchObject({ type: "offer" });
    // 4000 non-ASCII characters, 8000 bytes when sent, arrive escaped as 24000 bytes
    expect(readSignal(`{"type":"offer","sdp":"${"\\u00e9".repeat(4000)}","from":"teacher"}`)).toEqual({ type: "offer", sdp: "é".repeat(4000) });
    expect(readSignal(`{"type":"offer","sdp":"${"x".repeat(MAX_RECEIVED_BYTES)}"}`)).toBeNull();
    // the limit is UTF-8 bytes: fewer characters than the limit can still be too many bytes
    expect(readSignal(`{"type":"offer","sdp":"${"é".repeat(MAX_RECEIVED_BYTES / 2)}"}`)).toBeNull();
    for (const bad of ["nope", "[]", '{"type":"shell"}', '{"type":"hello","token":"x"}', 42, null]) expect(readSignal(bad)).toBeNull();
  });

  it("keeps only STUN and TURN servers a browser can use", () => {
    expect(readIceServers([{ urls: "stun:a.example" }, { urls: ["turn:b.example?transport=tcp", "https://c.example"], username: "u", credential: "c" }, { urls: ["javascript:alert(1)"] }, { urls: ["turns:d.example"], username: "only" }])).toEqual([
      { urls: ["stun:a.example"] },
      { urls: ["turn:b.example?transport=tcp"], username: "u", credential: "c" },
      { urls: ["turns:d.example"] },
    ]);
    expect(readIceServers(Array.from({ length: 9 }, () => ({ urls: "stun:a.example" })))).toHaveLength(4);
    for (const bad of [null, "stun:a.example", {}, [null, 3]]) expect(readIceServers(bad)).toEqual([]);
  });

  it("reads note messages within MIDI's range and nothing else", () => {
    expect(readNote(write({ t: "on", n: 60, h: "left" }))).toEqual({ t: "on", n: 60, h: "left" });
    expect(readNote('{"t":"off","n":127}')).toEqual({ t: "off", n: 127 });
    expect(readNote('{"t":"ping","id":3}')).toEqual({ t: "ping", id: 3 });
    for (const bad of ['{"t":"on","n":128,"h":"left"}', '{"t":"on","n":60}', '{"t":"off","n":-1}', '{"t":"off","n":6.5}', '{"t":"pong","id":-1}', '{"t":"sysex"}', `{"t":"clear","pad":"${"x".repeat(300)}"}`]) expect(readNote(bad), bad).toBeNull();
  });

  it("builds the socket address from the saved server and the room route only", () => {
    expect(socketPathFor(ROOM)).toBe(`/api/v1/rooms/${ROOM}/ws`);
    expect(roomSocketUrl({ base: "https://own.example", token: null }, ROOM)).toEqual({ ok: true, value: `wss://own.example/api/v1/rooms/${ROOM}/ws` });
    expect(roomSocketUrl({ base: "http://localhost:8000", token: null }, ROOM)).toEqual({ ok: true, value: `ws://localhost:8000/api/v1/rooms/${ROOM}/ws` });
    expect(roomSocketUrl({ base: "http://192.168.1.4", token: null }, ROOM)).toMatchObject({ ok: false });
    expect(roomSocketUrl({ base: "https://own.example", token: null }, "../../x")).toMatchObject({ ok: false });
    const opened: string[] = [];
    openRoomSocket({ base: "https://own.example", token: OWNER }, ROOM, (u) => (opened.push(u), {} as never));
    // no token ever goes in the address: the hello carries it
    expect(opened).toEqual([`wss://own.example/api/v1/rooms/${ROOM}/ws`]);
  });

  it("puts every close code the server sends in words for each role", () => {
    expect(closeWords(1001, "student")).toEqual({ kind: "ended", message: "The teacher left, so the room has ended." });
    expect(closeWords(4000, "teacher")).toMatchObject({ kind: "ended", message: expect.stringContaining("Make a new room") });
    expect(closeWords(4000, "student")).toMatchObject({ kind: "ended", message: expect.stringContaining("Ask the teacher for a new link") });
    // the server's reason says which of its three limits ended the room
    expect(closeWords(4000, "student", "the room was idle too long")).toMatchObject({ kind: "ended", message: expect.stringContaining("Nothing was sent for 10 minutes while one person was missing") });
    expect(closeWords(4000, "student", "the teacher did not join in time")).toMatchObject({ kind: "ended", message: expect.stringContaining("teacher did not join within 30 minutes") });
    expect(closeWords(4000, "teacher", "the room reached its time limit")).toMatchObject({ kind: "ended", message: expect.stringContaining("4 hour limit") });
    expect(closeWords(4000, "teacher", "something new")).toMatchObject({ kind: "ended", message: expect.stringContaining("quiet for too long") });
    // the rate limit, the join limit and the sign-in limit each get their own words. every other 1008 keeps the general one
    expect(closeWords(1008, "student", "too many messages")).toMatchObject({ kind: "failed", message: expect.stringContaining("faster than your server allows") });
    expect(closeWords(1008, "student", "the student has joined too often, try again in a minute")).toMatchObject({ kind: "failed", message: expect.stringContaining("joined too often") });
    expect(closeWords(1008, "teacher", "too many sign-in attempts, try again in a minute")).toMatchObject({ kind: "failed", message: expect.stringContaining("too many tries to join with a sign-in") });
    for (const r of ["that token does not open this room", "say hello first", "the hello needs a token", "only offer, answer, candidate and bye are relayed"])
      expect(closeWords(1008, "student", r), r).toMatchObject({ kind: "failed", message: expect.stringContaining("The link may be wrong") });
    expect(closeWords(4004, "student")).toMatchObject({ kind: "ended", message: expect.stringContaining("no room for this link") });
    expect(closeWords(4009, "student")).toMatchObject({ kind: "full", message: expect.stringContaining("already joined") });
    expect(closeWords(4009, "teacher")).toMatchObject({ kind: "full", message: expect.stringContaining("another window") });
    expect(closeWords(1008, "student")).toMatchObject({ kind: "failed", message: expect.stringContaining("did not let you into this room") });
    expect(closeWords(1008, "teacher")).toMatchObject({ kind: "failed", message: expect.stringContaining("Sign in again") });
    expect(closeWords(1009, "teacher")).toMatchObject({ kind: "failed", message: expect.stringContaining("too large") });
    for (const code of [1000, 1006, 1011, 4001]) expect(closeWords(code, "student"), String(code)).toBeNull();
  });

  it("puts the round trip in words with the percentile figures", () => {
    expect(latencyWords({ count: 0, medianMs: 0, p95Ms: 0, maxMs: 0 })).toBe("No round trip measured yet.");
    expect(latencyWords({ count: 40, medianMs: 12.4, p95Ms: 20.6, maxMs: 31 })).toBe("Round trip over 40 pings: median 12 ms, 95th percentile 21 ms, longest 31 ms. A note takes about half the round trip to arrive.");
  });
});

// ---- clients joined through a fake of the server's room route and fake peer connections that pass data between them

const wire: string[] = [];
class FakeChannel {
  readyState: "connecting" | "open" | "closed" = "connecting";
  other: FakeChannel | null = null;
  onopen: (() => void) | null = null;
  onclose: (() => void) | null = null;
  onmessage: ((e: { data: string }) => void) | null = null;
  constructor(readonly label: string) {}
  send(text: string): void {
    wire.push(text);
    const o = this.other;
    queueMicrotask(() => o?.onmessage?.({ data: text }));
  }
  open(): void {
    this.readyState = "open";
    this.onopen?.();
  }
  close(): void {
    if (this.readyState === "closed") return;
    this.readyState = "closed";
    this.onclose?.();
    this.other?.close();
  }
}

// how a fake peer behaves: how many candidates it finds, how long its descriptions are and whether its channel ever opens
interface PeerShape {
  candidates?: number;
  sdp?: string;
  stuck?: boolean;
}

const peers: FakePeer[] = [];
class FakePeer {
  remoteDescription: { type: string; sdp: string } | null = null;
  onicecandidate: ((e: { candidate: null | { candidate: string; sdpMid: string; sdpMLineIndex: number } }) => void) | null = null;
  ondatachannel: ((e: { channel: FakeChannel }) => void) | null = null;
  onconnectionstatechange: (() => void) | null = null;
  connectionState = "new";
  channel: FakeChannel | null = null;
  added: unknown[] = [];
  constructor(private readonly shape: PeerShape) {
    peers.push(this);
  }
  createDataChannel(label: string): FakeChannel {
    this.channel = new FakeChannel(label);
    return this.channel;
  }
  async createOffer() {
    return { type: "offer", sdp: this.shape.sdp ?? `offer-${peers.indexOf(this)}` };
  }
  async createAnswer() {
    return { type: "answer", sdp: this.shape.sdp ?? `answer-${peers.indexOf(this)}` };
  }
  async setLocalDescription(): Promise<void> {
    for (let i = 0; i < (this.shape.candidates ?? 1); i++) this.onicecandidate?.({ candidate: { candidate: `cand-${peers.indexOf(this)}-${i}`, sdpMid: "0", sdpMLineIndex: 0 } });
  }
  async setRemoteDescription(d: { type: string; sdp: string }): Promise<void> {
    this.remoteDescription = d;
    // the answering side gets a channel joined to the offerer's and both open
    if (d.sdp === "not an sdp") throw new Error("the description cannot be read");
    if (d.type === "offer" && !this.shape.stuck) {
      const offerer = [...peers].reverse().find((p) => p.channel && p !== this)!;
      const mine = new FakeChannel(offerer.channel!.label);
      mine.other = offerer.channel;
      offerer.channel!.other = mine;
      this.ondatachannel?.({ channel: mine });
      queueMicrotask(() => {
        mine.open();
        offerer.channel!.open();
      });
    }
  }
  async addIceCandidate(c: unknown): Promise<void> {
    this.added.push(c);
  }
  close(): void {
    this.channel?.close();
  }
}

// the room route as server/app/routers/rooms.py runs it: a hello within 5 seconds with the owner's account token or the
// join token, joined and peer messages, offer, answer, candidate and bye passed on with from, 16 KiB and 40 in any 10
// seconds per person, the room ending with the teacher and the same close codes with a reason
function roomServer(options: { iceServers?: unknown; exists?: boolean } = {}) {
  const clock = { now: 0 };
  const frames: { role: string; data: unknown }[] = [];
  const closes: { role: string; code: number; reason: string }[] = [];
  // the server keeps each seat's messages and joins on the room, so leaving and joining again does not reset them
  const room: { exists: boolean; peers: Map<string, FakeSocket>; sent: Map<string, number[]>; joins: Map<string, number[]> } = { exists: options.exists ?? true, peers: new Map(), sent: new Map(), joins: new Map() };
  const relayed = new Set(["offer", "answer", "candidate", "bye"]);
  const other = (role: string) => room.peers.get(role === "teacher" ? "student" : "teacher");

  class FakeSocket implements SignalSocket {
    onopen: (() => void) | null = null;
    onmessage: ((e: { data: unknown }) => void) | null = null;
    onclose: ((e: { code: number; reason: string }) => void) | null = null;
    onerror: (() => void) | null = null;
    role: string | null = null;
    done = false;
    constructor() {
      queueMicrotask(() => (room.exists ? this.onopen?.() : this.shut(CLOSE.noRoom, "no such room")));
    }
    deliver(m: object): void {
      queueMicrotask(() => !this.done && this.onmessage?.({ data: JSON.stringify(m) }));
    }
    send(text: string): void {
      if (this.done) return;
      frames.push({ role: this.role ?? "?", data: JSON.parse(text) });
      if (this.role === null) return this.hello(text);
      if (new TextEncoder().encode(text).length > 16 * 1024) return this.shut(CLOSE.tooBig, "a message is larger than 16 KiB");
      const sent = (room.sent.get(this.role) ?? []).filter((t) => clock.now - t <= 10_000);
      room.sent.set(this.role, sent);
      if (sent.length >= 40) return this.shut(CLOSE.policy, "too many messages");
      sent.push(clock.now);
      const body = JSON.parse(text) as { type?: string };
      if (!relayed.has(String(body.type))) return this.shut(CLOSE.policy, "only offer, answer, candidate and bye are relayed");
      other(this.role)?.deliver({ ...body, from: this.role });
    }
    hello(text: string): void {
      if (new TextEncoder().encode(text).length > 1024) return this.shut(CLOSE.tooBig, "the hello is too large");
      const hello = JSON.parse(text) as { type?: string; token?: unknown };
      const token = hello.type === "hello" && typeof hello.token === "string" && hello.token.length <= 100 ? hello.token : null;
      const role = token === JOIN ? "student" : token === OWNER ? "teacher" : null;
      if (!role) return this.shut(CLOSE.policy, "that token does not open this room");
      if (!room.exists) return this.shut(CLOSE.noRoom, "the room has ended");
      const joins = (room.joins.get(role) ?? []).filter((t) => clock.now - t <= 60_000);
      room.joins.set(role, joins);
      if (joins.length >= 6) return this.shut(CLOSE.policy, `the ${role} has joined too often, try again in a minute`);
      joins.push(clock.now);
      if (room.peers.has(role)) return this.shut(CLOSE.taken, `the ${role} is already in this room`);
      this.role = role;
      room.peers.set(role, this);
      const them = other(role);
      this.deliver({ type: "joined", role, peer: them !== undefined, ice_servers: options.iceServers ?? [] });
      them?.deliver({ type: "peer", present: true });
    }
    // the browser closing its own socket
    close(code = 1000, reason = ""): void {
      this.shut(code, reason);
    }
    shut(code: number, reason: string): void {
      if (this.done) return;
      this.done = true;
      closes.push({ role: this.role ?? "?", code, reason });
      queueMicrotask(() => this.onclose?.({ code, reason }));
      if (this.role === null || room.peers.get(this.role) !== this) return;
      room.peers.delete(this.role);
      const them = other(this.role);
      if (this.role === "teacher") room.exists = false;
      if (!them) return;
      them.deliver({ type: "peer", present: false });
      if (this.role === "teacher") queueMicrotask(() => them.shut(CLOSE.goingAway, "the teacher left"));
    }
  }
  return {
    FakeSocket,
    clock,
    frames,
    closes,
    // the server's idle limit closing these people's sockets, everyone's when none are named
    // a message the server passes on, as another browser could send it
    relay: (to: string, m: object) => room.peers.get(to)?.deliver(m),
    idle: (reason: string, ...roles: string[]) => [...room.peers.entries()].filter(([role]) => roles.length === 0 || roles.includes(role)).forEach(([, s]) => s.shut(CLOSE.idle, reason)),
  };
}

function client(server: ReturnType<typeof roomServer>, role: "teacher" | "student", shape: PeerShape = {}, token = role === "teacher" ? OWNER : JOIN, seat: SeatRecord = { sent: [], joins: [] }) {
  const intervals: (() => void)[] = [];
  const timers: { at: number; run: () => void }[] = [];
  const iceSeen: IceServer[][] = [];
  const deps: RoomDeps = {
    role,
    token,
    open: () => ({ ok: true, value: new server.FakeSocket() }),
    peer: (ice) => (iceSeen.push(ice), new FakePeer(shape) as never),
    now: () => server.clock.now,
    every: (cb) => (intervals.push(cb), intervals.length),
    stopEvery: () => void intervals.splice(0),
    after: (run, ms) => (timers.push({ at: server.clock.now + ms, run }), timers.length),
    cancel: () => void timers.splice(0),
    seat,
  };
  const room = new RoomClient(deps);
  const states: RoomState[] = [];
  const notes: string[] = [];
  room.onState = (s) => states.push(s);
  room.onNote = (m) => notes.push(m ? `${m.t} ${m.n}` : "clear");
  const kinds = () => states.map((s) => s.kind);
  // moves the clock on and runs the timers that are due
  const wait = (ms: number) => {
    server.clock.now += ms;
    const due = timers.filter((t) => t.at <= server.clock.now);
    timers.splice(0, timers.length, ...timers.filter((t) => t.at > server.clock.now));
    due.forEach((t) => t.run());
  };
  return { room, deps, states, kinds, notes, iceSeen, wait, tick: () => intervals.forEach((f) => f()) };
}

const settle = async (): Promise<void> => {
  for (let i = 0; i < 30; i++) await new Promise((r) => setTimeout(r, 0));
};

const sentBy = (server: ReturnType<typeof roomServer>, role: string) => server.frames.filter((f) => f.role === role).map((f) => (f.data as { type: string }).type);

describe("a room for a teacher and a student", () => {
  it("says hello first and joins the two with the teacher offering", async () => {
    peers.length = 0;
    const server = roomServer({ iceServers: [{ urls: ["stun:stun.own.example"] }, { urls: ["https://not-ice.example"] }] });
    const teacher = client(server, "teacher");
    const student = client(server, "student");
    teacher.room.start();
    await settle();
    expect(teacher.kinds()).toEqual(["connecting", "waiting"]);
    student.room.start();
    await settle();
    expect(student.kinds()).toEqual(["connecting", "joining", "connected"]);
    expect(teacher.kinds().at(-1)).toBe("connected");
    // each socket's first message is a hello with that person's own token
    expect(server.frames.filter((f) => f.role === "?")).toEqual([
      { role: "?", data: { type: "hello", token: OWNER } },
      { role: "?", data: { type: "hello", token: JOIN } },
    ]);
    // the teacher made the offer and the student answered. each used the other's candidate
    expect(sentBy(server, "teacher").filter((t) => t !== "candidate")).toEqual(["offer"]);
    expect(sentBy(server, "student").filter((t) => t !== "candidate")).toEqual(["answer"]);
    expect(peers.map((p) => p.added.length)).toEqual([1, 1]);
    // both browsers use the STUN server the room's server handed out and nothing else
    expect([...teacher.iceSeen, ...student.iceSeen]).toEqual([[{ urls: ["stun:stun.own.example"] }], [{ urls: ["stun:stun.own.example"] }]]);
    expect(server.closes).toEqual([]);

    teacher.room.sendNote(60, true, "right");
    teacher.room.sendNote(60, false);
    student.room.sendNote(48, true, "left");
    await settle();
    expect(student.notes).toEqual(["on 60", "off 60"]);
    expect(teacher.notes).toEqual(["on 48"]);

    teacher.tick();
    server.clock.now += 18;
    await settle();
    expect(teacher.room.roundTrip()).toEqual({ count: 1, medianMs: 18, p95Ms: 18, maxMs: 18 });
  });

  it("lets the student in first and still has the teacher offer", async () => {
    peers.length = 0;
    const server = roomServer();
    const teacher = client(server, "teacher");
    const student = client(server, "student");
    student.room.start();
    await settle();
    expect(student.kinds()).toEqual(["connecting", "waiting"]);
    teacher.room.start();
    await settle();
    expect(teacher.kinds()).toEqual(["connecting", "joining", "connected"]);
    expect(student.kinds().at(-1)).toBe("connected");
    expect(sentBy(server, "teacher").filter((t) => t !== "candidate")).toEqual(["offer"]);
    expect(sentBy(server, "student").filter((t) => t !== "candidate")).toEqual(["answer"]);
  });

  it("refuses a second student with the server's close code and says so", async () => {
    peers.length = 0;
    const server = roomServer();
    const teacher = client(server, "teacher");
    const student = client(server, "student");
    const third = client(server, "student");
    teacher.room.start();
    student.room.start();
    await settle();
    third.room.start();
    await settle();
    expect(server.closes).toEqual([{ role: "?", code: 4009, reason: "the student is already in this room" }]);
    expect(third.states.at(-1)).toEqual({ kind: "full", message: "Someone has already joined this room with its link." });
    expect(student.kinds().at(-1)).toBe("connected");
  });

  it("ends the room for the student when the teacher leaves", async () => {
    peers.length = 0;
    const server = roomServer();
    // the student's browser never opens its channel, so the server's messages are what end the room
    const teacher = client(server, "teacher");
    const student = client(server, "student", { stuck: true });
    teacher.room.start();
    student.room.start();
    await settle();
    expect(student.kinds().at(-1)).toBe("joining");
    teacher.room.stop();
    await settle();
    expect(sentBy(server, "teacher").at(-1)).toBe("bye");
    expect(server.closes).toEqual([
      { role: "teacher", code: 1000, reason: "left the room" },
      { role: "student", code: 1001, reason: "the teacher left" },
    ]);
    expect(teacher.states.at(-1)).toEqual({ kind: "closed" });
    expect(student.states.at(-1)).toEqual({ kind: "ended", message: "The teacher left, so the room has ended." });
    // the room is gone, so joining again is refused with no room
    const again = client(server, "student");
    again.room.start();
    await settle();
    expect(again.states.at(-1)).toMatchObject({ kind: "ended", message: expect.stringContaining("no room for this link") });
  });

  it("puts the lights out and waits again when the student leaves", async () => {
    peers.length = 0;
    const server = roomServer();
    const teacher = client(server, "teacher");
    const student = client(server, "student");
    teacher.room.start();
    student.room.start();
    await settle();
    student.room.sendNote(64, true);
    await settle();
    student.room.stop();
    await settle();
    expect(teacher.notes.at(-1)).toBe("clear");
    expect(student.states.at(-1)).toEqual({ kind: "closed" });
    expect(teacher.kinds().at(-1)).toBe("waiting");
    // a new student can come back on the same link and the teacher offers again
    const back = client(server, "student");
    back.room.start();
    await settle();
    expect(back.kinds().at(-1)).toBe("connected");
    expect(sentBy(server, "teacher").filter((t) => t === "offer")).toHaveLength(2);
  });

  it("puts the idle limit in words before anyone joins and keeps playing through it after", async () => {
    peers.length = 0;
    const alone = roomServer();
    const waiting = client(alone, "teacher");
    waiting.room.start();
    await settle();
    alone.idle("the room was idle too long");
    await settle();
    expect(waiting.states.at(-1)).toMatchObject({ kind: "ended", message: expect.stringContaining("Nothing was sent for 10 minutes while one person was missing") });

    peers.length = 0;
    const server = roomServer();
    const teacher = client(server, "teacher");
    const student = client(server, "student");
    teacher.room.start();
    student.room.start();
    await settle();
    // the teacher's socket times out first, so the server closes the student's with 1001 as the teacher leaving
    server.idle("the room reached its time limit", "teacher");
    await settle();
    // the browsers talk directly once connected, so the server ending the quiet room changes nothing for them
    expect(server.closes.map((c) => c.code)).toEqual([4000, 1001]);
    expect(teacher.kinds().at(-1)).toBe("connected");
    expect(student.kinds().at(-1)).toBe("connected");
    teacher.room.sendNote(62, true);
    await settle();
    expect(student.notes).toEqual(["on 62"]);
    // and the channel closing then ends it, with nothing to wait for
    teacher.room.stop();
    await settle();
    expect(student.states.at(-1)).toMatchObject({ kind: "ended", message: expect.stringContaining("connection to the teacher closed") });
  });

  it("puts a refused hello in words for each role", async () => {
    const server = roomServer();
    const student = client(server, "student", {}, `mpr_${"z".repeat(43)}`);
    student.room.start();
    await settle();
    expect(server.closes).toEqual([{ role: "?", code: 1008, reason: "that token does not open this room" }]);
    expect(student.states.at(-1)).toMatchObject({ kind: "failed", message: expect.stringContaining("Ask the teacher for a new link") });
    const teacher = client(server, "teacher", {}, "mpa_someone-else");
    teacher.room.start();
    await settle();
    expect(teacher.states.at(-1)).toMatchObject({ kind: "failed", message: expect.stringContaining("Sign in again") });
  });

  it("never sends a hello that is too large and says the link is not whole", () => {
    let opened = 0;
    const room = new RoomClient({ ...client(roomServer(), "student").deps, token: "x".repeat(1100), open: () => (opened++, { ok: false, reason: "" }) });
    room.start();
    expect(opened).toBe(0);
    expect(room.state).toMatchObject({ kind: "failed", message: expect.stringContaining("not complete") });
  });

  it("stays under the server's rate limit and sends the rest when the window moves on", async () => {
    peers.length = 0;
    const server = roomServer();
    const teacher = client(server, "teacher", { candidates: 60 });
    const student = client(server, "student");
    teacher.room.start();
    student.room.start();
    await settle();
    // 61 signals from the teacher after its hello: 60 candidates and an offer. the server would close at 41 in 10 seconds
    expect(sentBy(server, "teacher")).toHaveLength(SIGNALS_PER_WINDOW);
    teacher.wait(10_000);
    await settle();
    // the server still counts the first ones at exactly 10 seconds, so nothing more goes yet
    expect(sentBy(server, "teacher")).toHaveLength(SIGNALS_PER_WINDOW);
    teacher.wait(1_001);
    await settle();
    expect(sentBy(server, "teacher")).toHaveLength(61);
    expect(server.closes).toEqual([]);
    expect(teacher.kinds().at(-1)).toBe("connected");
  });

  it("never sends a signal over 16 KiB of UTF-8 and says why", async () => {
    peers.length = 0;
    const server = roomServer();
    // 9000 characters but 18000 bytes
    const teacher = client(server, "teacher", { sdp: "é".repeat(9000) });
    const student = client(server, "student");
    teacher.room.start();
    student.room.start();
    await settle();
    expect(sentBy(server, "teacher")).not.toContain("offer");
    // nothing too large reached the server. the teacher's page let go of its seat when it failed
    expect(server.closes.filter((c) => c.code === 1009)).toEqual([]);
    expect(server.closes[0]).toEqual({ role: "teacher", code: 1000, reason: "left after a failure" });
    expect(teacher.states.find((s) => s.kind === "failed")).toMatchObject({ message: expect.stringContaining("larger than your server passes on") });
  });

  it("lets go of the seat when a bad offer fails the join, so joining again is not refused as full", async () => {
    peers.length = 0;
    const server = roomServer();
    const seat: SeatRecord = { sent: [], joins: [] };
    const student = client(server, "student", {}, JOIN, seat);
    student.room.start();
    await settle();
    server.relay("student", { type: "offer", sdp: "not an sdp", from: "teacher" });
    await settle();
    expect(student.states.at(-1)).toMatchObject({ kind: "failed", message: expect.stringContaining("could not agree how to connect") });
    expect(server.closes).toEqual([{ role: "student", code: 1000, reason: "left after a failure" }]);
    const again = client(server, "student", {}, JOIN, seat);
    again.room.start();
    await settle();
    expect(again.kinds().at(-1)).toBe("waiting");
    expect(server.closes.filter((c) => c.code === 4009)).toEqual([]);
  });

  it("says so when the other browser sends more than the page reads and lets go of the seat", async () => {
    peers.length = 0;
    const server = roomServer();
    const student = client(server, "student");
    student.room.start();
    await settle();
    server.relay("student", { type: "offer", sdp: "x".repeat(MAX_RECEIVED_BYTES), from: "teacher" });
    await settle();
    expect(student.states.at(-1)).toMatchObject({ kind: "failed", message: expect.stringContaining("larger than this page reads") });
    expect(server.closes).toEqual([{ role: "student", code: 1000, reason: "left after a failure" }]);
  });

  it("lets only the student answer an offer, so a teacher sent one makes no peer and sends no answer", async () => {
    peers.length = 0;
    const server = roomServer();
    const teacher = client(server, "teacher");
    teacher.room.start();
    await settle();
    expect(teacher.kinds()).toEqual(["connecting", "waiting"]);
    // the server passes on whatever the other seat sends, so a student's page could send an offer of its own
    server.relay("teacher", { type: "offer", sdp: "offer-from-student", from: "student" });
    await settle();
    expect(peers).toEqual([]);
    expect(sentBy(server, "teacher")).toEqual([]);
    expect(teacher.kinds()).toEqual(["connecting", "waiting"]);
    expect(server.closes).toEqual([]);
  });

  it("closes a data channel with any name but notes and never counts the room as connected through it", async () => {
    peers.length = 0;
    const server = roomServer();
    const student = client(server, "student");
    student.room.start();
    await settle();
    // another browser's offer that opens a channel under a name the room does not use
    const rogue = new FakePeer({});
    rogue.createDataChannel("not-notes");
    server.relay("student", { type: "offer", sdp: "offer-rogue", from: "teacher" });
    await settle();
    expect(student.kinds()).not.toContain("connected");
    // a note sent down that channel reaches nothing
    rogue.channel!.send(write({ t: "on", n: 60, h: "right" }));
    await settle();
    expect(student.notes).toEqual([]);
  });

  it("tells the waiting student which limit ended the room, in the live state", async () => {
    peers.length = 0;
    const server = roomServer();
    const student = client(server, "student");
    student.room.start();
    await settle();
    server.idle("the teacher did not join in time");
    await settle();
    expect(student.states.at(-1)).toMatchObject({ kind: "ended", message: expect.stringContaining("teacher did not join within 30 minutes") });
  });

  it("keeps the seat's count across a new client so leaving and joining again cannot pass the server's rate limit", async () => {
    peers.length = 0;
    const server = roomServer();
    const seat: SeatRecord = { sent: [], joins: [] };
    const teacher = client(server, "teacher");
    teacher.room.start();
    await settle();
    // the student's browser finds many candidates, leaves once the first window is used and joins again at once
    const first = client(server, "student", { candidates: 60 }, JOIN, seat);
    first.room.start();
    await settle();
    expect(sentBy(server, "student")).toHaveLength(SIGNALS_PER_WINDOW);
    first.room.stop();
    await settle();
    const again = client(server, "student", { candidates: 60 }, JOIN, seat);
    again.room.start();
    await settle();
    // nothing more goes until the window moves on and the server never closes the seat for too many messages
    expect(sentBy(server, "student")).toHaveLength(SIGNALS_PER_WINDOW);
    expect(server.closes.filter((c) => c.code === 1008)).toEqual([]);
    again.wait(11_001);
    await settle();
    expect(sentBy(server, "student").length).toBeGreaterThan(SIGNALS_PER_WINDOW);
    expect(server.closes.filter((c) => c.code === 1008)).toEqual([]);
  });

  it("stops joining again before the server's join limit and says to wait", async () => {
    peers.length = 0;
    const server = roomServer();
    const seat: SeatRecord = { sent: [], joins: [] };
    const tries: ReturnType<typeof client>[] = [];
    for (let i = 0; i < 7; i++) {
      const c = client(server, "student", {}, JOIN, seat);
      c.room.start();
      await settle();
      c.room.stop();
      await settle();
      tries.push(c);
    }
    // five joins reach the server. the rest are stopped here with words and the server never closes the seat
    expect(server.frames.filter((f) => f.role === "?")).toHaveLength(5);
    expect(server.closes.filter((c) => c.code === 1008)).toEqual([]);
    expect(tries.at(-1)!.states.find((s) => s.kind === "failed")).toMatchObject({ message: expect.stringContaining("joined this room too often") });
    // a minute on, joining works again
    server.clock.now += 61_001;
    const later = client(server, "student", {}, JOIN, seat);
    later.room.start();
    await settle();
    expect(later.kinds().at(-1)).toBe("waiting");
  });

  it("gives the browser one seat record for each role and token", () => {
    expect(seatFor("student", JOIN)).toBe(seatFor("student", JOIN));
    expect(seatFor("teacher", OWNER)).not.toBe(seatFor("student", JOIN));
  });

  it("says why it cannot open a room", () => {
    const base = client(roomServer(), "student").deps;
    const room = new RoomClient({ ...base, open: () => ({ ok: false, reason: "Use an address that starts with https." }) });
    room.start();
    expect(room.state).toEqual({ kind: "failed", message: "Use an address that starts with https." });
  });

  it("never sends a note out of range", async () => {
    peers.length = 0;
    const server = roomServer();
    const a = client(server, "teacher");
    const b = client(server, "student");
    a.room.start();
    b.room.start();
    await settle();
    wire.length = 0;
    a.room.sendNote(200, true);
    a.room.sendNote(-1, false);
    await settle();
    expect(wire).toEqual([]);
    expect(b.notes).toEqual([]);
  });
});
