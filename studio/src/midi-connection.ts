// the Web MIDI connection as a small state machine, so every state the player can be in is one the interface can name:
// not supported here, needs a secure address, not asked yet, asking, allowed with no device, connected, refused and
// lost. the browser's permission prompt is only ever raised by connect(), which the interface calls from a button.
// the same access can send guide notes to one output the player chooses (see guide below).
// events carry the browser's own timestamp, which is the moment the message arrived, not the moment this code ran.
import { SUSTAIN_CONTROLLER, parseControlMessage, parseNoteMessage } from "./midi";

export type MidiState =
  | { kind: "unsupported" }
  | { kind: "insecure" }
  | { kind: "idle" }
  | { kind: "asking" }
  | { kind: "no-devices" }
  | { kind: "connected"; names: string[] }
  | { kind: "refused" }
  | { kind: "lost"; names: string[] }
  | { kind: "failed"; message: string };

export interface NoteInput {
  note: number;
  on: boolean;
  velocity: number;
  channel: number;
  // the event's own time, on the performance clock
  atMs: number;
}

export interface PedalInput {
  down: boolean;
  atMs: number;
}

// the parts of the browser this needs, so a test can give it a fake
export interface MidiHost {
  requestMIDIAccess?: (() => Promise<MIDIAccess>) | undefined;
  secure: boolean;
  firefox: boolean;
  // the clock MIDI events are stamped with, so a guide note coming back can be told from a played one
  now?: () => number;
  // calls back with false when the page is hidden for good or put in the back-forward cache and with true when it is
  // shown again from that cache
  onPage?: (callback: (shown: boolean) => void) => void;
}

export function browserHost(): MidiHost {
  const nav = navigator as Navigator & { requestMIDIAccess?: () => Promise<MIDIAccess> };
  return {
    requestMIDIAccess: nav.requestMIDIAccess?.bind(nav),
    secure: window.isSecureContext,
    firefox: /firefox/i.test(navigator.userAgent),
    now: () => performance.now(),
    onPage: (callback) => {
      window.addEventListener("pagehide", () => callback(false));
      window.addEventListener("pageshow", (e) => e.persisted && callback(true));
    },
  };
}

export function initialState(host: MidiHost): MidiState {
  if (!host.secure) return { kind: "insecure" };
  if (!host.requestMIDIAccess) return { kind: "unsupported" };
  return { kind: "idle" };
}

export interface Explanation {
  // one plain sentence that says what is true now
  headline: string;
  // what to do or what will be asked and why
  detail: string;
  // the label of the one button that moves on or null when there is nothing to press
  action: string | null;
  // true when the state is a problem and should stay until dismissed
  problem: boolean;
}

// the words for each state. the sentence before the prompt says what will be asked and why
export function explain(state: MidiState, host: Pick<MidiHost, "firefox">): Explanation {
  switch (state.kind) {
    case "unsupported":
      return {
        headline: "This browser cannot reach a MIDI keyboard.",
        detail: "Chrome, Edge and desktop Firefox can. Safari and every browser on an iPhone or iPad cannot. You can still practise with the on-screen keys or your computer keyboard.",
        action: null,
        problem: false,
      };
    case "insecure":
      return {
        headline: "MIDI needs a secure address.",
        detail: "Open the Studio from an address that starts with https or from localhost. Browsers only allow MIDI on those. You can still practise with the on-screen keys.",
        action: null,
        problem: true,
      };
    case "idle":
      return {
        headline: "No keyboard is connected yet.",
        detail: host.firefox
          ? "Pressing the button asks Firefox to install a small permission add-on, then asks whether this page may use your MIDI devices. The Studio only reads which keys you press."
          : "Pressing the button makes your browser ask whether this page may use your MIDI devices. The Studio only reads which keys you press. Nothing leaves your device.",
        action: "Connect a keyboard",
        problem: false,
      };
    case "asking":
      return { headline: "Waiting for your answer.", detail: "Your browser is asking whether this page may use your MIDI devices. Choose Allow to continue.", action: null, problem: false };
    case "no-devices":
      return { headline: "Allowed, but no keyboard was found.", detail: "Plug in or switch on your keyboard. The Studio will pick it up as soon as it appears.", action: "Look again", problem: false };
    case "connected":
      return { headline: `Connected: ${state.names.join(", ")}.`, detail: "Press any key to check it. The light on this page shows each note you play.", action: null, problem: false };
    case "refused":
      return {
        headline: "MIDI access was refused.",
        detail: "To change it, open your browser's site settings for this page, set MIDI devices to Allow and then press the button again. You can still practise with the on-screen keys.",
        action: "Try again",
        problem: true,
      };
    case "lost":
      return {
        headline: `${state.names.length === 1 ? "The keyboard" : "Your keyboards"} stopped responding.`,
        detail: "Check the cable or Bluetooth connection. The Studio carries on as soon as the keyboard comes back.",
        action: "Look again",
        problem: true,
      };
    case "failed":
      return { headline: "MIDI could not start.", detail: `The browser said: ${state.message} You can try again or use the on-screen keys.`, action: "Try again", problem: true };
  }
}

// ---- guide notes out. the next notes to play can be sent to one MIDI output the player chooses, such as a hub paired
// over Bluetooth MIDI in the operating system, which lights them. only note on, note off and all notes off ever go out:
// never system exclusive, which the Studio never asks the browser for

export interface GuideNote {
  note: number;
  hand: "left" | "right";
}

// an output as the player sees it. the id tells apart two devices with the same name, such as two hubs
export interface OutputPort {
  id: string;
  name: string;
}

// the right hand on channel 1 and the left hand on channel 2, as numbered on a keyboard's display. the hub ignores the
// channel: it keeps one light per note (GuideSet in firmware/lib/notebus), so every guide note shows the same there
export const GUIDE_CHANNEL = { right: 0, left: 1 } as const;
// a keyboard with touch response off sends every press at one fixed velocity, by default 64 on Yamaha's digital pianos
// and 100 on Casio's keyboards. 127 is the top of the range. the echo check below goes by velocity, so the guide's is
// none of these. a synth chosen as the output sounds 101 no differently from 100. the hub only asks whether it is above 0
export const GUIDE_VELOCITY = 101;
const ALL_NOTES_OFF = 123;
// a loopback port, a DAW passing MIDI through or a piano with MIDI echo sends each guide note straight back in, where it
// would count as played and the piece would play itself. a note on with the guide's note and velocity that arrives
// within this many milliseconds of the guide note on going out is taken for that copy and dropped, as is the next note
// off for that note, the copy of the guide's own note off. 30 ms is far below the time a person takes to react to a
// light, so a press made in answer to the guide always counts. the velocity must match as well: in a quick run the next
// key can go down this soon after its light by playing ahead
export const ECHO_MS = 30;

// the messages that take an output from the notes it has on to the notes wanted, with the notes it has on after them. the
// hub keeps one light per note whatever the channel, so a note off for one hand would put out a light the other hand
// still needs: a note's offs go out only once no hand wants it, one for each channel that had it on, which a synth
// needs to stop each voice. offs come first
export function guideStep(on: readonly GuideNote[], want: readonly GuideNote[]): { messages: number[][]; on: GuideNote[] } {
  const wanted = want.filter((g) => Number.isInteger(g.note) && g.note >= 0 && g.note <= 127);
  const keep = on.filter((g) => wanted.some((w) => w.note === g.note));
  const messages = on.filter((g) => !keep.includes(g)).map((g) => [0x80 | GUIDE_CHANNEL[g.hand], g.note, 0]);
  for (const g of wanted) {
    if (keep.some((k) => k.note === g.note && k.hand === g.hand)) continue;
    keep.push({ note: g.note, hand: g.hand });
    messages.push([0x90 | GUIDE_CHANNEL[g.hand], g.note, GUIDE_VELOCITY]);
  }
  return { messages, on: keep };
}

// all notes off on both guide channels, so a lost note off can never leave a light on
export const clearMessages = (): number[][] => Object.values(GUIDE_CHANNEL).map((ch) => [0xb0 | ch, ALL_NOTES_OFF, 0]);

const portName = (p: MIDIPort): string => p.name ?? "MIDI output";
// every browser gives a port an id. a port with none is known by its name
const portId = (p: MIDIPort): string => p.id || portName(p);

// the only shapes a message to an output may have. anything else is refused here, before the browser sees it
export function isGuideMessage(bytes: readonly number[]): boolean {
  if (bytes.length !== 3 || bytes.some((b, i) => !Number.isInteger(b) || b < 0 || b > (i === 0 ? 0xff : 0x7f))) return false;
  const kind = bytes[0]! & 0xf0;
  return kind === 0x80 || kind === 0x90 || (kind === 0xb0 && bytes[1] === ALL_NOTES_OFF);
}

export class MidiConnection {
  private current: MidiState;
  private access: MIDIAccess | null = null;
  private lastNames: string[] = [];
  private readonly listeners = new Set<(state: MidiState) => void>();
  onNote: ((input: NoteInput) => void) | null = null;
  onPedal: ((input: PedalInput) => void) | null = null;
  // lit for as long as a note is held, so the player can see the keyboard is talking
  onActivity: ((active: boolean) => void) | null = null;
  private held = 0;
  private pedalDown = false;
  // when set, only this input is listened to. null listens to every input
  only: string | null = null;
  private outputList: OutputPort[] = [];
  private readonly outputListeners = new Set<(outputs: OutputPort[]) => void>();
  private guideOut: string | null = null;
  // the guide notes wanted now
  private wanted: GuideNote[] = [];
  // the notes whose note on the chosen output has had with no note off since. null when that is not known: before the
  // first send to an output (a page that died without pagehide may have left lights on), after a send failed or while
  // the output is away. the next send then starts with all notes off
  private lit: GuideNote[] | null = null;
  // when the last guide note on for each note went out, on the event clock
  private readonly sentAt = new Map<number, number>();
  // for each note, how many echoed note ons were dropped whose note off has not come back yet
  private readonly echoes = new Map<number, number>();

  constructor(private readonly host: MidiHost = browserHost()) {
    this.current = initialState(host);
    // closing the tab mid-piece has to put the hub's lights out itself: the operating system keeps the Bluetooth link
    // open, so the hub never sees a disconnect and never clears them. a page put in the back-forward cache gets the
    // wanted notes back when it is shown again
    host.onPage?.((shown) => (shown ? this.sync() : this.lightsOut()));
  }

  get state(): MidiState {
    return this.current;
  }

  subscribe(listener: (state: MidiState) => void): () => void {
    this.listeners.add(listener);
    return () => this.listeners.delete(listener);
  }

  private set(state: MidiState): void {
    this.current = state;
    for (const l of this.listeners) l(state);
  }

  // the outputs the browser can see, such as a hub paired over Bluetooth MIDI. empty until connect() has been allowed
  get outputs(): OutputPort[] {
    return this.outputList;
  }

  subscribeOutputs(listener: (outputs: OutputPort[]) => void): () => void {
    this.outputListeners.add(listener);
    return () => this.outputListeners.delete(listener);
  }

  // the output that receives guide notes, by its id. null for none. changing it puts the lights out on the old one and
  // shows the wanted notes on the new one, after all notes off
  get guideTo(): string | null {
    return this.guideOut;
  }

  set guideTo(id: string | null) {
    if (id === this.guideOut) return;
    this.lightsOut();
    this.guideOut = id;
    this.lit = null;
    this.sync();
  }

  // the chosen output by its id only: two outputs can share a name
  private output(): MIDIOutput | null {
    if (!this.access?.outputs || this.guideOut === null) return null;
    for (const out of this.access.outputs.values()) if (out.state !== "disconnected" && portId(out) === this.guideOut) return out;
    return null;
  }

  // sends to the chosen output and notes what it has on after. with the output away or a send that throws, what it shows
  // is not known: the next send starts with all notes off and refresh sends the wanted notes once it is back
  private send(messages: number[][], after: GuideNote[]): void {
    const out = this.output();
    this.lit = null;
    if (!out) return;
    // all notes off brings no note off back from an echoing output, so a dropped echo whose note off has not come gets
    // none unless this batch sends that note's own note off. left waiting, it would swallow the player's next release
    if (messages.some((m) => m[0]! >> 4 === 0xb)) {
      for (const note of [...this.echoes.keys()]) if (!messages.some((m) => m[0]! >> 4 === 8 && m[1] === note)) this.echoes.delete(note);
    }
    try {
      for (const m of messages) {
        if (!isGuideMessage(m)) continue;
        // stamped before it goes, so a copy coming straight back is always known
        if (m[0]! >> 4 === 9) this.sentAt.set(m[1]!, this.now());
        out.send(m);
      }
      this.lit = after;
    } catch {
      // the output went away mid send. lit stays unknown
    }
  }

  private now(): number {
    return this.host.now?.() ?? performance.now();
  }

  // takes the chosen output from what it has on to the wanted notes. nothing is sent when they already match
  private sync(): void {
    if (this.guideOut === null) return;
    const step = guideStep(this.lit ?? [], this.wanted);
    const messages = this.lit ? step.messages : [...clearMessages(), ...step.messages];
    if (messages.length > 0) this.send(messages, step.on);
  }

  // every light out on the chosen output. the wanted notes are kept for a page shown again from the back-forward cache
  private lightsOut(): void {
    if (this.guideOut !== null && (this.lit === null || this.lit.length > 0)) this.send([...guideStep(this.lit ?? [], []).messages, ...clearMessages()], []);
  }

  // shows these notes as guides on the chosen output and nothing else
  guide(notes: readonly GuideNote[]): void {
    this.wanted = notes.map((n) => ({ note: n.note, hand: n.hand }));
    this.sync();
  }

  // every guide light out and nothing wanted
  clearGuide(): void {
    this.wanted = [];
    this.lightsOut();
  }

  // asks for access. only call this from a deliberate action such as a button press
  async connect(): Promise<void> {
    const request = this.host.requestMIDIAccess;
    if (!this.host.secure || !request) {
      this.set(initialState(this.host));
      return;
    }
    this.set({ kind: "asking" });
    try {
      this.access = await request();
    } catch (error) {
      const name = error instanceof DOMException ? error.name : "";
      if (name === "SecurityError" || name === "NotAllowedError") this.set({ kind: "refused" });
      else this.set({ kind: "failed", message: error instanceof Error ? error.message : "The browser gave no reason." });
      return;
    }
    this.access.onstatechange = () => this.refresh();
    this.refresh();
  }

  // reads the inputs again. called on every state change so a keyboard plugged in later is found and an unplugged one is noticed
  refresh(): void {
    if (!this.access) return;
    const names: string[] = [];
    for (const input of this.access.inputs.values()) {
      if (input.state === "disconnected") continue;
      names.push(input.name ?? "MIDI input");
      const label = input.name ?? "MIDI input";
      input.onmidimessage = (event) => this.message(event, label);
    }
    const outs: OutputPort[] = [];
    for (const out of this.access.outputs?.values() ?? []) if (out.state !== "disconnected") outs.push({ id: portId(out), name: portName(out) });
    if (JSON.stringify(outs) !== JSON.stringify(this.outputList)) {
      this.outputList = outs;
      for (const l of this.outputListeners) l(outs);
    }
    // an output that is away has lost its lights or will, since the hub clears them on a new connection. once it is back
    // it is sent the wanted notes after all notes off
    if (this.output()) this.sync();
    else this.lit = null;
    if (names.length > 0) {
      this.lastNames = names;
      this.set({ kind: "connected", names });
    } else if (this.lastNames.length > 0) {
      this.releaseAll();
      this.set({ kind: "lost", names: this.lastNames });
    } else {
      this.set({ kind: "no-devices" });
    }
  }

  private releaseAll(): void {
    this.held = 0;
    this.pedalDown = false;
    this.onActivity?.(false);
  }

  private message(event: MIDIMessageEvent, from: string): void {
    if (!event.data) return;
    if (this.only !== null && this.only !== from) return;
    const note = parseNoteMessage(event.data);
    if (note) {
      const on = note.velocity > 0;
      // the output sending a guide note straight back (see ECHO_MS), then the copy of its note off
      const sent = this.sentAt.get(note.note);
      if (on && note.velocity === GUIDE_VELOCITY && sent !== undefined && event.timeStamp >= sent && event.timeStamp - sent <= ECHO_MS) {
        this.echoes.set(note.note, (this.echoes.get(note.note) ?? 0) + 1);
        return;
      }
      const waiting = this.echoes.get(note.note) ?? 0;
      if (!on && waiting > 0) {
        if (waiting === 1) this.echoes.delete(note.note);
        else this.echoes.set(note.note, waiting - 1);
        return;
      }
      this.held = Math.max(0, this.held + (on ? 1 : -1));
      this.onActivity?.(this.held > 0);
      this.onNote?.({ ...note, on, atMs: event.timeStamp });
      return;
    }
    const control = parseControlMessage(event.data);
    if (control && control.controller === SUSTAIN_CONTROLLER) {
      // a pedal sends a stream of values as it moves, so only the moment it crosses from up to down or back is passed on
      const down = control.value >= 64;
      if (down !== this.pedalDown) {
        this.pedalDown = down;
        this.onPedal?.({ down, atMs: event.timeStamp });
      }
    }
  }
}
