import { afterEach, describe, expect, it, vi } from "vitest";
import { ProfileClient } from "./hub-profiles";
import { GONE, LINE_MAX, SerialTransport, openHub, type SerialPortLike } from "./serial-transport";
import { HUB_WORDS } from "../tests/hub-words";

const NOT_FOUND = `${JSON.stringify({ ok: false, message: HUB_WORDS.notFound })}\r\n`;

// a port whose far end is a function from one written line to the lines the hub prints back
function fakePort(answer: (line: string) => string[]): SerialPortLike & { written: string[]; unplug: () => void } {
  let push: ReadableStreamDefaultController<Uint8Array> | null = null;
  const enc = new TextEncoder();
  const dec = new TextDecoder();
  const written: string[] = [];
  const port = {
    written,
    readable: new ReadableStream<Uint8Array>({ start: (c) => void (push = c) }),
    writable: new WritableStream<Uint8Array>({
      write(chunk) {
        const line = dec.decode(chunk).replace(/\n$/, "");
        written.push(line);
        // the hub's answer arrives in two pieces with a log line first, as a real port can deliver it
        const text = answer(line).map((l) => `${l}\r\n`).join("");
        if (!text) return;
        const half = Math.floor(text.length / 2);
        queueMicrotask(() => {
          push?.enqueue(enc.encode(text.slice(0, half)));
          push?.enqueue(enc.encode(text.slice(half)));
        });
      },
    }),
    open: async () => undefined,
    close: async () => undefined,
    unplug: () => push?.close(),
  };
  return port;
}

// a port whose far end answers each written line after a delay, all in one chunk. like the hub it works on one line at
// a time, so a slow answer holds back the answers after it. a null answer never comes
function slowPort(answer: (line: string) => { afterMs: number; text: string } | null): SerialPortLike & { written: string[] } {
  let push: ReadableStreamDefaultController<Uint8Array> | null = null;
  const enc = new TextEncoder();
  const dec = new TextDecoder();
  const written: string[] = [];
  let freeAt = 0;
  return {
    written,
    readable: new ReadableStream<Uint8Array>({ start: (c) => void (push = c) }),
    writable: new WritableStream<Uint8Array>({
      write(chunk) {
        const line = dec.decode(chunk).replace(/\n$/, "");
        written.push(line);
        const a = answer(line);
        if (!a) return;
        freeAt = Math.max(Date.now(), freeAt) + a.afterMs;
        setTimeout(() => push?.enqueue(enc.encode(a.text)), freeAt - Date.now());
      },
    }),
    open: async () => undefined,
    close: async () => undefined,
  };
}

describe("the serial transport", () => {
  afterEach(() => void vi.useRealTimers());

  // these two run on a simulated clock: on a busy machine a real one can stall between two timers set in the same turn
  // and change which fires first
  it("throws away an answer that comes after its command timed out, so the next command gets its own", async () => {
    vi.useFakeTimers();
    // remove answers after 80 ms but the transport waits only 50. switch b is then refused by the hub
    const port = slowPort((line) => (line.startsWith("profile remove") ? { afterMs: 80, text: '{"ok":true}\r\n' } : { afterMs: 5, text: NOT_FOUND }));
    const client = new ProfileClient(new SerialTransport(port, 50));
    const removed = client.remove("x");
    await vi.advanceTimersByTimeAsync(50);
    expect(await removed).toEqual({ ok: false, message: expect.stringContaining("did not answer within 0.05 seconds") });
    const switched = client.switchTo("b");
    await vi.advanceTimersByTimeAsync(50);
    expect(await switched).toEqual({ ok: false, message: "The hub said: no profile with that id." });
    expect(port.written).toEqual(["profile remove x", "profile switch b"]);
  });

  it("goes on after a while when the late answer never comes", async () => {
    vi.useFakeTimers();
    const port = slowPort((line) => (line.startsWith("profile remove") ? null : { afterMs: 5, text: '{"ok":true,"active":"b"}\r\n' }));
    const client = new ProfileClient(new SerialTransport(port, 50));
    const removed = client.remove("x");
    await vi.advanceTimersByTimeAsync(50);
    expect((await removed).ok).toBe(false);
    // 50 ms for the late answer that never comes then 5 for the hub to answer switch
    const switched = client.switchTo("b");
    await vi.advanceTimersByTimeAsync(60);
    expect(await switched).toEqual({ ok: true, value: "b" });
  });

  it("reads an answer that arrives with a long burst of log in the same chunk", async () => {
    const answer = '{"ok":true,"active":"piano-88","profiles":[]}';
    const port = slowPort(() => ({ afterMs: 1, text: `${answer}\r\n${"log ".repeat(LINE_MAX / 2)}\r\n` }));
    expect(await new SerialTransport(port, 1000).request("profile list")).toEqual({ ok: true, value: answer });
  });

  it("skips a line too long to be an answer and reads the answer after it", async () => {
    const answer = '{"ok":true,"id":"a"}';
    const port = slowPort(() => ({ afterMs: 1, text: `{"ok":${"x".repeat(LINE_MAX + 10)}\r\n${answer}\r\n` }));
    expect(await new SerialTransport(port, 1000).request("profile put {}")).toEqual({ ok: true, value: answer });
  });

  it("tells the panel when the port goes away but not when it is closed on purpose", async () => {
    const unplugged = fakePort(() => []);
    const t = new SerialTransport(unplugged, 1000);
    let gone = 0;
    t.onGone(() => (gone += 1));
    unplugged.unplug();
    await expect.poll(() => gone).toBe(1);
    expect(await t.request("profile list")).toEqual({ ok: false, message: GONE, gone: true });
    const closed = new SerialTransport(fakePort(() => []), 1000);
    let told = 0;
    closed.onGone(() => (told += 1));
    await closed.close();
    await new Promise((r) => setTimeout(r, 20));
    expect(told).toBe(0);
  });

  it("writes one line and takes the hub's JSON line, skipping its log lines", async () => {
    const port = fakePort(() => [HUB_WORDS.log, '{"ok":true,"active":"piano-88","profiles":[]}']);
    const t = new SerialTransport(port);
    expect(await t.request("profile list")).toEqual({ ok: true, value: '{"ok":true,"active":"piano-88","profiles":[]}' });
    expect(port.written).toEqual(["profile list"]);
  });

  it("keeps commands in order, one at a time", async () => {
    const list = '{"ok":true,"active":"x","profiles":[{"id":"x","name":"X"}]}';
    const port = fakePort((l) => [l === "profile list" ? list : '{"ok":true}']);
    const t = new SerialTransport(port);
    const [a, b] = await Promise.all([t.request("profile list"), t.request("profile remove x")]);
    expect(a).toEqual({ ok: true, value: list });
    expect(b).toEqual({ ok: true, value: '{"ok":true}' });
  });

  it("says so in words when the hub is silent or unplugged", async () => {
    const silent = new SerialTransport(fakePort(() => [HUB_WORDS.log]), 50);
    expect(await silent.request("profile list")).toEqual({ ok: false, message: expect.stringContaining("did not answer within 0.05 seconds") });
    const port = fakePort(() => []);
    const t = new SerialTransport(port, 1000);
    const pending = t.request("profile list");
    port.unplug();
    expect(await pending).toEqual({ ok: false, message: "The hub is no longer connected. Plug it in and connect again.", gone: true });
  });

  it("explains a port that was not chosen or could not be opened", async () => {
    const notChosen = await openHub({ requestPort: () => Promise.reject(new DOMException("none", "NotFoundError")) });
    expect(notChosen).toEqual({ ok: false, message: "No port was chosen. Plug the hub in by USB and press the button again." });
    const busy = await openHub({ requestPort: async () => ({ ...fakePort(() => []), open: () => Promise.reject(new Error("busy")) }) });
    expect(busy).toEqual({ ok: false, message: expect.stringContaining("Close any other program") });
  });
});
