// instrument profiles on the hub: the check before a profile is sent, the commands and the reading of the hub's answers.
// the check is the hub's own reader copied in hub-reader.ts, so the Studio refuses exactly what the hub refuses and in
// the hub's words. a profile the hub would refuse is never sent. the commands are firmware/lib/profilecmd: one line
// each, prefixed "profile" on the serial port, one JSON line back.
import { PROFILE_JSON_BYTES, lineBytes, readProfile, type HubProfile } from "./hub-reader";

export { FRET_LEDS_MAX, KEY_LEDS_MAX, hubLedCount, type HubProfile } from "./hub-reader";
export const PROFILE_BYTES = PROFILE_JSON_BYTES;

// rounded is true when a number had more than six decimal places and the line carries it rounded to six
export type Checked = { ok: true; profile: HubProfile; line: string; rounded: boolean } | { ok: false; message: string };

// the hub reads at most 1024 bytes of JSON after "profile put". with the fields and limits it has today no profile it
// accepts comes near that, so this guards the line against a later change rather than any file now
export function overLimit(line: string): string | null {
  const bytes = lineBytes(line);
  return bytes > PROFILE_BYTES ? `the profile is ${bytes} bytes without its spaces and the hub takes at most ${PROFILE_BYTES}` : null;
}

// reads a profile file as the hub would and gives the one line that would be sent or the reason it would be refused
export function checkProfile(text: string): Checked {
  const read = readProfile(text);
  if (!read.ok) return read;
  const over = overLimit(read.line);
  return over ? { ok: false, message: over } : read;
}

// ---- the commands and the answers

const ID = /^[a-z0-9]+(-[a-z0-9]+)*$/;
export const validId = (id: string): boolean => id.length >= 1 && id.length <= 32 && ID.test(id);

export const command = {
  list: (): string => "profile list",
  switch: (id: string): string => `profile switch ${id}`,
  remove: (id: string): string => `profile remove ${id}`,
  put: (line: string): string => `profile put ${line}`,
};

export interface ProfileRow {
  id: string;
  name: string;
}

// gone is set when the port itself has gone away, so the panel can go back to its Connect button
export type HubReply<T> = { ok: true; value: T } | { ok: false; message: string; gone?: boolean };

export const UNREADABLE = "The hub sent an answer the Studio cannot read.";

const isObject = (v: unknown): v is Record<string, unknown> => typeof v === "object" && v !== null && !Array.isArray(v);

// the hub's answer to any command: {"ok":true,...} or {"ok":false,"message":"..."}. nothing in it is trusted
export function readReply(line: string): HubReply<Record<string, unknown>> {
  let v: unknown;
  try {
    v = JSON.parse(line);
  } catch {
    return { ok: false, message: UNREADABLE };
  }
  if (!isObject(v)) return { ok: false, message: UNREADABLE };
  if (v["ok"] === true) return { ok: true, value: v };
  if (v["ok"] === false) return { ok: false, message: typeof v["message"] === "string" && v["message"] ? `The hub said: ${v["message"].slice(0, 200)}.` : "The hub refused that and gave no reason." };
  return { ok: false, message: UNREADABLE };
}

// an empty active means the hub is not using the profile it has stored as active
export function readList(line: string): HubReply<{ active: string; profiles: ProfileRow[] }> {
  const r = readReply(line);
  if (!r.ok) return r;
  const list = r.value["profiles"];
  const active = r.value["active"];
  // each answer must carry what its command returns, so the late answer to another command is never taken for it
  if (!Array.isArray(list) || typeof active !== "string") return { ok: false, message: UNREADABLE };
  const profiles: ProfileRow[] = [];
  for (const item of list.slice(0, 16)) {
    if (!isObject(item)) continue;
    if (typeof item["id"] === "string" && validId(item["id"])) profiles.push({ id: item["id"], name: typeof item["name"] === "string" ? item["name"].slice(0, 64) : item["id"] });
  }
  return { ok: true, value: { active: active === "" || validId(active) ? active : "", profiles } };
}

// one line out and the hub's one JSON line back. the real one is Web Serial (serial-transport.ts) and a test gives a fake
export interface LineTransport {
  request(line: string): Promise<HubReply<string>>;
  close(): Promise<void>;
}

export class ProfileClient {
  constructor(private readonly transport: LineTransport) {}

  async list(): Promise<HubReply<{ active: string; profiles: ProfileRow[] }>> {
    const r = await this.transport.request(command.list());
    return r.ok ? readList(r.value) : r;
  }

  // the answer to switch names the profile now active and nothing else
  async switchTo(id: string): Promise<HubReply<string>> {
    if (!validId(id)) return { ok: false, message: "That is not a profile id the hub knows." };
    const r = await this.transport.request(command.switch(id));
    if (!r.ok) return r;
    const reply = readReply(r.value);
    if (!reply.ok) return reply;
    if (reply.value["active"] !== id || "profiles" in reply.value) return { ok: false, message: UNREADABLE };
    return { ok: true, value: id };
  }

  // the answer to remove is {"ok":true} alone
  async remove(id: string): Promise<HubReply<null>> {
    if (!validId(id)) return { ok: false, message: "That is not a profile id the hub knows." };
    const r = await this.transport.request(command.remove(id));
    if (!r.ok) return r;
    const reply = readReply(r.value);
    if (!reply.ok) return reply;
    if (Object.keys(reply.value).length !== 1) return { ok: false, message: UNREADABLE };
    return { ok: true, value: null };
  }

  // a profile is checked here first and is never sent when the hub would refuse it. the answer names the stored id
  async put(text: string): Promise<HubReply<string>> {
    const checked = checkProfile(text);
    if (!checked.ok) return { ok: false, message: `This profile cannot be used: ${checked.message}. Nothing was sent to the hub.` };
    const r = await this.transport.request(command.put(checked.line));
    if (!r.ok) return r;
    const reply = readReply(r.value);
    if (!reply.ok) return reply;
    if (reply.value["id"] !== checked.profile.id || "profiles" in reply.value) return { ok: false, message: UNREADABLE };
    return { ok: true, value: checked.profile.id };
  }

  close(): Promise<void> {
    return this.transport.close();
  }
}
