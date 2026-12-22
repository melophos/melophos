// the hub's USB serial port as a line transport for the profile commands. the browser asks the player to choose a port
// only when they press the button. the hub also prints its own log lines on the same port, so an answer is the first
// line that starts with {"ok": after a command and everything else is skipped. one command is in flight at a time.
// an answer that comes after its command timed out would look like the answer to the next one, so after a timeout the
// next {"ok": line is thrown away before another command is sent.
import type { HubReply, LineTransport } from "./hub-profiles";

// the parts of Web Serial this needs, so a test can give it a fake. the DOM types do not have them yet
export interface SerialPortLike {
  open(options: { baudRate: number }): Promise<void>;
  close(): Promise<void>;
  readable: ReadableStream<Uint8Array> | null;
  writable: WritableStream<Uint8Array> | null;
}
export interface SerialLike {
  requestPort(options?: object): Promise<SerialPortLike>;
}

export const BAUD = 115200;
export const ANSWER_MS = 3000;
// a line longer than this with no end yet is not an answer: the hub's longest answer is under 1200 bytes
export const LINE_MAX = 8192;

export const GONE = "The hub is no longer connected. Plug it in and connect again.";

export function serialHost(): SerialLike | null {
  const nav = navigator as Navigator & { serial?: SerialLike };
  return window.isSecureContext && nav.serial ? nav.serial : null;
}

export type Opened = { ok: true; transport: SerialTransport } | { ok: false; message: string };

// asks the browser for a port. only call this from a button press
export async function openHub(serial: SerialLike): Promise<Opened> {
  let port: SerialPortLike;
  try {
    port = await serial.requestPort();
  } catch (error) {
    const name = error instanceof DOMException ? error.name : "";
    if (name === "NotFoundError") return { ok: false, message: "No port was chosen. Plug the hub in by USB and press the button again." };
    if (name === "SecurityError" || name === "NotAllowedError") return { ok: false, message: "The browser did not allow the Studio to use a serial port." };
    return { ok: false, message: "The browser could not show its list of ports." };
  }
  try {
    await port.open({ baudRate: BAUD });
  } catch {
    return { ok: false, message: "That port could not be opened. Close any other program that is using it (a serial monitor, for example) and try again." };
  }
  if (!port.readable || !port.writable) return { ok: false, message: "That port cannot be read and written." };
  return { ok: true, transport: new SerialTransport(port) };
}

export class SerialTransport implements LineTransport {
  private readonly reader: ReadableStreamDefaultReader<Uint8Array>;
  private readonly writer: WritableStreamDefaultWriter<Uint8Array>;
  private buffer = "";
  // the rest of a line too long to be an answer is skipped up to its end
  private skipping = false;
  private waiting: ((line: string | null) => void) | null = null;
  // a command timed out and its answer may still come
  private owed = false;
  private drained: (() => void) | null = null;
  private chain: Promise<unknown> = Promise.resolve();
  private gone = false;
  private readonly goneListeners = new Set<() => void>();
  private readonly decoder = new TextDecoder();
  private readonly encoder = new TextEncoder();

  constructor(
    private readonly port: SerialPortLike,
    private readonly answerMs = ANSWER_MS,
  ) {
    this.reader = port.readable!.getReader();
    this.writer = port.writable!.getWriter();
    void this.pump();
  }

  // called once when the port goes away, such as when the hub is unplugged or resets its USB
  onGone(listener: () => void): () => void {
    if (this.gone) {
      listener();
      return () => undefined;
    }
    this.goneListeners.add(listener);
    return () => void this.goneListeners.delete(listener);
  }

  private take(line: string): void {
    if (!line.startsWith('{"ok":') || line.length > LINE_MAX) return;
    if (this.owed) {
      // the late answer to a command that already timed out
      this.owed = false;
      this.drained?.();
      this.drained = null;
      return;
    }
    const w = this.waiting;
    this.waiting = null;
    w?.(line);
  }

  private async pump(): Promise<void> {
    try {
      for (;;) {
        const { value, done } = await this.reader.read();
        if (done) break;
        this.buffer += this.decoder.decode(value, { stream: true });
        // whole lines first, so an answer followed by a long burst of log in the same chunk is still read
        let at: number;
        while ((at = this.buffer.indexOf("\n")) >= 0) {
          const line = this.buffer.slice(0, at).replace(/\r$/, "");
          this.buffer = this.buffer.slice(at + 1);
          if (this.skipping) this.skipping = false;
          else this.take(line);
        }
        // only the unfinished line is bounded. one this long is noise and is skipped to its end
        if (this.buffer.length > LINE_MAX) {
          this.buffer = "";
          this.skipping = true;
        }
      }
    } catch {
      // the port went away. a waiting command is told below
    }
    this.gone = true;
    this.waiting?.(null);
    this.waiting = null;
    this.drained?.();
    this.drained = null;
    for (const listener of this.goneListeners) listener();
    this.goneListeners.clear();
  }

  request(line: string): Promise<HubReply<string>> {
    const run = async (): Promise<HubReply<string>> => {
      if (this.owed && !this.gone) {
        // wait a while for the late answer so it is not taken as this command's
        await new Promise<void>((resolve) => {
          this.drained = resolve;
          setTimeout(() => {
            if (this.drained === resolve) {
              this.drained = null;
              resolve();
            }
          }, this.answerMs);
        });
        this.owed = false;
      }
      if (this.gone) return { ok: false, message: GONE, gone: true };
      const answer = new Promise<string | null | "late">((resolve) => {
        this.waiting = resolve;
        setTimeout(() => {
          if (this.waiting === resolve) {
            this.waiting = null;
            this.owed = true;
            resolve("late");
          }
        }, this.answerMs);
      });
      try {
        await this.writer.write(this.encoder.encode(`${line}\n`));
      } catch {
        this.waiting = null;
        return { ok: false, message: "The command could not be sent to the hub. Check the cable and connect again." };
      }
      const got = await answer;
      if (got === "late") return { ok: false, message: `The hub did not answer within ${this.answerMs / 1000} seconds. Check that it is running firmware with profiles and connect again.` };
      if (got === null) return { ok: false, message: GONE, gone: true };
      return { ok: true, value: got };
    };
    const next = this.chain.then(run, run);
    this.chain = next;
    return next;
  }

  async close(): Promise<void> {
    // closing on purpose is not the hub going away
    this.goneListeners.clear();
    this.gone = true;
    try {
      await this.reader.cancel();
      this.reader.releaseLock();
      this.writer.releaseLock();
      await this.port.close();
    } catch {
      // closing a port that has already gone is not an error the player needs to see
    }
  }
}
