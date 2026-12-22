// the messages of a room, as the server's room route speaks them (server/app/routers/rooms.py and the remote lessons part
// of docs/integrations.md). written once so the client and its tests use one list.
//
// making a room: the teacher's POST /api/v1/rooms with their sign-in token answers
//   {"room_id":"<22 characters>","join_token":"mpr_<43 characters>","join_expires_in":1800,"idle_expires_in":600,
//    "socket_path":"/api/v1/rooms/<room_id>/ws","ice_servers":[...]}
// the student gets the room id and the join token from the link the teacher shares, which carries both after the # as
// #/room/<room_id>/<join token>, so the browser never sends the token to any server in a request line or a Referer.
//
// signalling, as JSON text frames on the socket at /api/v1/rooms/{room_id}/ws of the player's own server:
//   first, within 5 seconds of the socket opening
//     {"type":"hello","token":"..."}           the teacher's sign-in token or the student's join token, never in a URL
//   from the server
//     {"type":"joined","role":"teacher"|"student","peer":true|false,"ice_servers":[...]}
//     {"type":"peer","present":true|false}     the other person arrived or left
//   from one person, passed to the other with "from":"teacher"|"student" added
//     {"type":"offer","sdp":"..."}             the teacher makes the offer
//     {"type":"answer","sdp":"..."}
//     {"type":"candidate","candidate":{"candidate":"...","sdpMid":"0","sdpMLineIndex":0}|null}
//     {"type":"bye"}                           sent on leaving
//   each message at most 16 KiB of UTF-8 and at most 40 from one seat in any 10 seconds, counted across reconnects. a seat
//   may join 6 times a minute. anything else closes the socket with 1008 and a reason that says which limit it was.
//   a room full or ended is told by the close code, not by a message: see CLOSE below.
// the server keeps nothing. a room ends when the teacher leaves, after 10 minutes with no message while a seat is empty,
// 30 minutes after it was made if the teacher has not joined and in any case 4 hours after it was made. those three
// close with 4000 and a reason that says which.
//
// notes and timing, as JSON text on the data channel "notes" that goes straight from one browser to the other:
//   {"t":"on","n":60,"h":"right"}      a key went down. h is the hand to light it as
//   {"t":"off","n":60}                 that key came up
//   {"t":"clear"}                      every light from the sender goes out
//   {"t":"ping","id":7}                answered at once with {"t":"pong","id":7}. the sender times the round trip

export const ROOMS_PATH = "/api/v1/rooms";
export const socketPathFor = (room: string): string => `${ROOMS_PATH}/${room}/ws`;
export const DATA_CHANNEL = "notes";
// the server closes the socket on a larger message
export const MAX_SIGNAL_BYTES = 16 * 1024;
// what arrives can be larger than what was sent: the server writes it again with every non-ASCII character escaped and
// adds "from", so a signal within the 16 KiB above can arrive at about three times that size (16080 bytes sent arrived
// as 48107). the server's 32 KiB frame limit covers only the frames coming in to it, not the ones it relays, so nothing
// on the server bounds what arrives here. the client refuses anything over 32 KiB less a margin itself and leaves the
// room with words that say why
export const MAX_RECEIVED_BYTES = 32 * 1024 - 512;
export const MAX_HELLO_BYTES = 1024;
// the server allows 40 in any 10 seconds, counted when each arrives. the client keeps a margin under both: 35 in any 11
// seconds, so a burst that reaches the server late still falls in an older window
export const SIGNAL_WINDOW_MS = 11_000;
export const SIGNALS_PER_WINDOW = 35;
// the server allows a seat 6 joins in any minute. the client allows 5 in any 61 seconds
export const JOIN_WINDOW_MS = 61_000;
export const JOINS_PER_WINDOW = 5;
export const MAX_NOTE_BYTES = 256;

// the close codes the server uses, so a person is told why they were let go
export const CLOSE = {
  goingAway: 1001,
  policy: 1008,
  tooBig: 1009,
  idle: 4000,
  noRoom: 4004,
  taken: 4009,
} as const;

export type Role = "teacher" | "student";

export interface IceServer {
  urls: string[];
  username?: string;
  credential?: string;
}

export type FromServer = { type: "joined"; role: Role; peer: boolean; iceServers: IceServer[] } | { type: "peer"; present: boolean };

export interface Candidate {
  candidate: string;
  sdpMid: string | null;
  sdpMLineIndex: number | null;
}

export type Relayed = { type: "offer"; sdp: string } | { type: "answer"; sdp: string } | { type: "candidate"; candidate: Candidate | null } | { type: "bye" };

export type Hello = { type: "hello"; token: string };

export type Signal = FromServer | Relayed;

export type NoteMessage = { t: "on"; n: number; h: "left" | "right" } | { t: "off"; n: number } | { t: "clear" } | { t: "ping"; id: number } | { t: "pong"; id: number };

// a room id is 22 characters chosen by the server (16 random bytes). it names the room but does not open it
const ROOM_ID = /^[A-Za-z0-9_-]{22}$/;
export const validRoomId = (id: string): boolean => ROOM_ID.test(id);
// the join token the server makes for the student (32 random bytes after mpr_). it is what opens the room
const JOIN_TOKEN = /^mpr_[A-Za-z0-9_-]{43}$/;
export const validJoinToken = (token: string): boolean => JOIN_TOKEN.test(token);

export const utf8Bytes = (text: string): number => new TextEncoder().encode(text).length;

const isObject = (v: unknown): v is Record<string, unknown> => typeof v === "object" && v !== null && !Array.isArray(v);

function parse(text: unknown, limit: number): Record<string, unknown> | null {
  if (typeof text !== "string" || text.length > limit || utf8Bytes(text) > limit) return null;
  try {
    const v: unknown = JSON.parse(text);
    return isObject(v) ? v : null;
  } catch {
    return null;
  }
}

// the STUN and TURN servers the room's server hands out, kept only when each is one the browser can use. at most four,
// each address a stun:, turn: or turns: one
export function readIceServers(v: unknown): IceServer[] {
  if (!Array.isArray(v)) return [];
  const out: IceServer[] = [];
  for (const s of v.slice(0, 4)) {
    if (!isObject(s)) continue;
    const raw = typeof s["urls"] === "string" ? [s["urls"]] : Array.isArray(s["urls"]) ? s["urls"] : [];
    const urls = raw.filter((u): u is string => typeof u === "string" && u.length <= 256 && /^(stun|turns?):[^\s]+$/.test(u)).slice(0, 8);
    if (urls.length === 0) continue;
    const server: IceServer = { urls };
    if (typeof s["username"] === "string" && typeof s["credential"] === "string") {
      server.username = s["username"];
      server.credential = s["credential"];
    }
    out.push(server);
  }
  return out;
}

function readCandidate(c: unknown): Candidate | null | undefined {
  if (c === null) return null;
  if (!isObject(c) || typeof c["candidate"] !== "string") return undefined;
  return { candidate: c["candidate"], sdpMid: typeof c["sdpMid"] === "string" ? c["sdpMid"] : null, sdpMLineIndex: typeof c["sdpMLineIndex"] === "number" ? c["sdpMLineIndex"] : null };
}

// one signalling frame or null when it is not one the server sends. nothing in it is trusted and the "from" the server
// adds to a relayed message is not needed: only the other person's messages are ever passed on
export function readSignal(text: unknown): Signal | null {
  const v = parse(text, MAX_RECEIVED_BYTES);
  if (!v) return null;
  switch (v["type"]) {
    case "joined":
      return (v["role"] === "teacher" || v["role"] === "student") && typeof v["peer"] === "boolean" ? { type: "joined", role: v["role"], peer: v["peer"], iceServers: readIceServers(v["ice_servers"]) } : null;
    case "peer":
      return typeof v["present"] === "boolean" ? { type: "peer", present: v["present"] } : null;
    case "offer":
    case "answer":
      return typeof v["sdp"] === "string" && v["sdp"].length > 0 ? { type: v["type"], sdp: v["sdp"] } : null;
    case "candidate": {
      const c = readCandidate(v["candidate"]);
      return c === undefined ? null : { type: "candidate", candidate: c };
    }
    case "bye":
      return { type: "bye" };
    default:
      return null;
  }
}

const note = (n: unknown): n is number => typeof n === "number" && Number.isInteger(n) && n >= 0 && n <= 127;
const id = (n: unknown): n is number => typeof n === "number" && Number.isInteger(n) && n >= 0 && n < 2 ** 31;

// one message from the other browser or null when it is not one the Studio knows
export function readNote(text: unknown): NoteMessage | null {
  const v = parse(text, MAX_NOTE_BYTES);
  if (!v) return null;
  switch (v["t"]) {
    case "on":
      return note(v["n"]) && (v["h"] === "left" || v["h"] === "right") ? { t: "on", n: v["n"], h: v["h"] } : null;
    case "off":
      return note(v["n"]) ? { t: "off", n: v["n"] } : null;
    case "clear":
      return { t: "clear" };
    case "ping":
    case "pong":
      return id(v["id"]) ? { t: v["t"], id: v["id"] } : null;
    default:
      return null;
  }
}

export const write = (m: Relayed | Hello | NoteMessage): string => JSON.stringify(m);
