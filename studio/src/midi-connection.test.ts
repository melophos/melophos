import { describe, expect, it } from "vitest";

import { ECHO_MS, GUIDE_VELOCITY, MidiConnection, clearMessages, explain, guideStep, initialState, isGuideMessage, type GuideNote, type MidiHost, type MidiState, type OutputPort } from "./midi-connection";

// a fake of the parts of Web MIDI the connection uses
class FakeInput {
  onmidimessage: ((e: MIDIMessageEvent) => void) | null = null;
  constructor(
    readonly name: string,
    public state: "connected" | "disconnected" = "connected",
  ) {}
  send(bytes: number[], timeStamp: number): void {
    this.onmidimessage?.({ data: new Uint8Array(bytes), timeStamp } as unknown as MIDIMessageEvent);
  }
}

class FakeAccess {
  inputs = new Map<string, FakeInput>();
  onstatechange: (() => void) | null = null;
  add(input: FakeInput): void {
    this.inputs.set(input.name, input);
    this.onstatechange?.();
  }
  remove(name: string): void {
    const input = this.inputs.get(name);
    if (input) input.state = "disconnected";
    this.onstatechange?.();
  }
}

function host(access: FakeAccess | Error, over: Partial<MidiHost> = {}): MidiHost {
  return {
    requestMIDIAccess: () => (access instanceof Error ? Promise.reject(access) : Promise.resolve(access as unknown as MIDIAccess)),
    secure: true,
    firefox: false,
    ...over,
  };
}

const kinds = (c: MidiConnection): MidiState["kind"][] => {
  const seen: MidiState["kind"][] = [];
  c.subscribe((s) => seen.push(s.kind));
  return seen;
};

describe("midi connection states", () => {
  it("is unsupported where the browser has no Web MIDI", () => {
    expect(initialState({ secure: true, firefox: false }).kind).toBe("unsupported");
  });

  it("needs a secure address", () => {
    const c = new MidiConnection(host(new FakeAccess(), { secure: false }));
    expect(c.state.kind).toBe("insecure");
  });

  it("does not ask the browser until connect is called", () => {
    let asked = 0;
    const c = new MidiConnection({ secure: true, firefox: false, requestMIDIAccess: () => ((asked += 1), Promise.resolve(new FakeAccess() as unknown as MIDIAccess)) });
    expect(c.state.kind).toBe("idle");
    expect(asked).toBe(0);
  });

  it("goes from idle through asking to connected", async () => {
    const access = new FakeAccess();
    access.inputs.set("Keys", new FakeInput("Keys"));
    const c = new MidiConnection(host(access));
    const seen = kinds(c);
    await c.connect();
    expect(seen).toEqual(["asking", "connected"]);
    expect(c.state).toEqual({ kind: "connected", names: ["Keys"] });
  });

  it("says allowed with no device when nothing is plugged in, then finds a keyboard plugged in later", async () => {
    const access = new FakeAccess();
    const c = new MidiConnection(host(access));
    await c.connect();
    expect(c.state.kind).toBe("no-devices");
    access.add(new FakeInput("Late keys"));
    expect(c.state).toEqual({ kind: "connected", names: ["Late keys"] });
  });

  it("notices an unplugged keyboard and its return", async () => {
    const access = new FakeAccess();
    access.inputs.set("Keys", new FakeInput("Keys"));
    const c = new MidiConnection(host(access));
    await c.connect();
    access.remove("Keys");
    expect(c.state).toEqual({ kind: "lost", names: ["Keys"] });
    access.add(new FakeInput("Keys"));
    expect(c.state.kind).toBe("connected");
  });

  it("is refused when the player says no", async () => {
    const c = new MidiConnection(host(new DOMException("blocked", "SecurityError") as unknown as Error));
    await c.connect();
    expect(c.state.kind).toBe("refused");
  });

  it("reports any other failure with the browser's reason", async () => {
    const c = new MidiConnection(host(new Error("driver missing")));
    await c.connect();
    expect(c.state).toEqual({ kind: "failed", message: "driver missing" });
  });

  it("hands on notes with the event's own timestamp", async () => {
    const access = new FakeAccess();
    const keys = new FakeInput("Keys");
    access.inputs.set("Keys", keys);
    const c = new MidiConnection(host(access));
    const got: unknown[] = [];
    const activity: boolean[] = [];
    c.onNote = (n) => got.push(n);
    c.onActivity = (a) => activity.push(a);
    await c.connect();
    keys.send([0x90, 60, 100], 1234.5);
    keys.send([0x80, 60, 0], 1300.25);
    expect(got).toEqual([
      { note: 60, velocity: 100, channel: 0, on: true, atMs: 1234.5 },
      { note: 60, velocity: 0, channel: 0, on: false, atMs: 1300.25 },
    ]);
    expect(activity).toEqual([true, false]);
  });

  it("listens only to the chosen input when there are two", async () => {
    const access = new FakeAccess();
    const a = new FakeInput("Stage piano");
    const b = new FakeInput("Pad controller");
    access.inputs.set(a.name, a);
    access.inputs.set(b.name, b);
    const c = new MidiConnection(host(access));
    const got: number[] = [];
    c.onNote = (n) => got.push(n.note);
    await c.connect();
    a.send([0x90, 60, 90], 1);
    b.send([0x90, 61, 90], 2);
    c.only = "Stage piano";
    a.send([0x90, 62, 90], 3);
    b.send([0x90, 63, 90], 4);
    expect(got).toEqual([60, 61, 62]);
  });

  it("reads the sustain pedal", async () => {
    const access = new FakeAccess();
    const keys = new FakeInput("Keys");
    access.inputs.set("Keys", keys);
    const c = new MidiConnection(host(access));
    const pedal: boolean[] = [];
    c.onPedal = (p) => pedal.push(p.down);
    await c.connect();
    keys.send([0xb0, 64, 127], 1);
    keys.send([0xb0, 64, 0], 2);
    keys.send([0xb0, 1, 90], 3);
    expect(pedal).toEqual([true, false]);
  });

  it("acts on the pedal only when it crosses from up to down, not on every value of a held pedal", async () => {
    const access = new FakeAccess();
    const keys = new FakeInput("Keys");
    access.inputs.set("Keys", keys);
    const c = new MidiConnection(host(access));
    const events: boolean[] = [];
    c.onPedal = (p) => events.push(p.down);
    await c.connect();
    for (const v of [64, 70, 90, 127, 127, 100, 64, 10, 0, 0, 64]) keys.send([0xb0, 64, v], 1);
    expect(events).toEqual([true, false, true]);
  });
});

describe("the words for each state", () => {
  const states: MidiState[] = [
    { kind: "unsupported" },
    { kind: "insecure" },
    { kind: "idle" },
    { kind: "asking" },
    { kind: "no-devices" },
    { kind: "connected", names: ["Keys"] },
    { kind: "refused" },
    { kind: "lost", names: ["Keys"] },
    { kind: "failed", message: "driver missing" },
  ];

  it("gives every state a plain headline and says what to do", () => {
    for (const s of states) {
      const e = explain(s, { firefox: false });
      expect(e.headline.length, s.kind).toBeGreaterThan(10);
      expect(e.detail.length, s.kind).toBeGreaterThan(20);
      expect(`${e.headline}${e.detail}`, s.kind).not.toMatch(/[\u2014\u2013]|usb_midi|ble_midi/);
    }
  });

  it("explains the prompt before it is shown and has a Firefox wording", () => {
    expect(explain({ kind: "idle" }, { firefox: false }).detail).toMatch(/asks? whether this page may use your MIDI/);
    expect(explain({ kind: "idle" }, { firefox: true }).detail).toMatch(/add-on/);
  });

  it("offers a working path when the browser has no MIDI", () => {
    expect(explain({ kind: "unsupported" }, { firefox: false }).detail).toMatch(/on-screen keys/);
    expect(explain({ kind: "refused" }, { firefox: false }).detail).toMatch(/site settings/);
  });
});

// ---- guide notes out

class FakeOutput {
  sent: number[][] = [];
  // set to make the next sends throw, as an output that went away mid send does
  fail = false;
  // the hub puts its lights out on a disconnect and on a new connection (firmware/lib/blemidi), so only what was sent
  // since the last one shows
  private since = 0;
  constructor(
    readonly name: string,
    readonly id: string = name,
    public state: "connected" | "disconnected" = "connected",
  ) {}
  send(bytes: number[]): void {
    if (this.fail) throw new DOMException("the port is gone", "InvalidStateError");
    this.sent.push([...bytes]);
  }
  drop(): void {
    this.state = "disconnected";
    this.since = this.sent.length;
  }
  back(): void {
    this.state = "connected";
    this.since = this.sent.length;
  }
  // the lights a hub on this output shows now
  get lights(): number[] {
    return hubLights(this.sent.slice(this.since));
  }
}

class FakeAccessWithOutputs extends FakeAccess {
  outputs = new Map<string, FakeOutput>();
  addOutput(out: FakeOutput): void {
    this.outputs.set(out.id, out);
  }
}

// a host with a clock and a page the test moves by hand
function guideHost(access: FakeAccessWithOutputs): { h: MidiHost; at: (ms: number) => void; page: (shown: boolean) => void } {
  let now = 0;
  let page: ((shown: boolean) => void) | null = null;
  return {
    h: { ...host(access), now: () => now, onPage: (callback) => void (page = callback) },
    at: (ms) => void (now = ms),
    page: (shown) => page?.(shown),
  };
}

// the hub's guide lights as firmware/lib/notebus keeps them: one bit per note whatever the channel. a note on with a
// velocity lights it, a note off or a note on with no velocity puts it out and all notes off puts every light out
function hubLights(sent: readonly number[][]): number[] {
  const lit = new Set<number>();
  for (const [status = 0, note = 0, velocity = 0] of sent) {
    const kind = status & 0xf0;
    if (kind === 0x90 && velocity > 0) lit.add(note);
    else if (kind === 0x80 || kind === 0x90) lit.delete(note);
    else if (kind === 0xb0 && note === 123) lit.clear();
  }
  return [...lit].sort((a, b) => a - b);
}

// what a synth on the output is sounding: one voice per channel and note
function synthVoices(sent: readonly number[][]): string[] {
  const on = new Set<string>();
  for (const [status = 0, note = 0, velocity = 0] of sent) {
    const kind = status & 0xf0;
    const channel = status & 0x0f;
    if (kind === 0x90 && velocity > 0) on.add(`${channel}:${note}`);
    else if (kind === 0x80 || kind === 0x90) on.delete(`${channel}:${note}`);
    else if (kind === 0xb0 && note === 123) for (const v of [...on]) if (v.startsWith(`${channel}:`)) on.delete(v);
  }
  return [...on].sort();
}

function seeded(seed: number): () => number {
  let s = seed;
  return () => ((s = (s * 1664525 + 1013904223) % 4294967296) / 4294967296);
}

describe("guide notes to a chosen output", () => {
  const setup = async (): Promise<{ c: MidiConnection; hub: FakeOutput; synth: FakeOutput; access: FakeAccessWithOutputs; g: ReturnType<typeof guideHost> }> => {
    const access = new FakeAccessWithOutputs();
    const hub = new FakeOutput("MELOPHOS hub", "port-hub");
    const synth = new FakeOutput("Synth", "port-synth");
    access.addOutput(hub);
    access.addOutput(synth);
    const g = guideHost(access);
    const c = new MidiConnection(g.h);
    await c.connect();
    return { c, hub, synth, access, g };
  };

  it("asks the browser for MIDI with no options at all, so never for system exclusive", async () => {
    const asked: unknown[][] = [];
    const c = new MidiConnection({ secure: true, firefox: false, requestMIDIAccess: (...options: unknown[]) => (asked.push(options), Promise.resolve(new FakeAccessWithOutputs() as unknown as MIDIAccess)) });
    await c.connect();
    expect(asked).toEqual([[]]);
  });

  it("lists the outputs by id and name and sends nothing until one is chosen", async () => {
    const { c, hub, synth } = await setup();
    expect(c.outputs).toEqual([
      { id: "port-hub", name: "MELOPHOS hub" },
      { id: "port-synth", name: "Synth" },
    ]);
    c.guide([{ note: 60, hand: "right" }]);
    expect(hub.sent).toEqual([]);
    expect(synth.sent).toEqual([]);
  });

  it("sends note on and off for what changes, on the hand's channel, to the chosen output only", async () => {
    const { c, hub, synth } = await setup();
    c.guideTo = "port-hub";
    c.guide([{ note: 60, hand: "right" }, { note: 48, hand: "left" }]);
    c.guide([{ note: 62, hand: "right" }, { note: 48, hand: "left" }]);
    expect(hub.sent).toEqual([
      ...clearMessages(),
      [0x90, 60, GUIDE_VELOCITY],
      [0x91, 48, GUIDE_VELOCITY],
      [0x80, 60, 0],
      [0x90, 62, GUIDE_VELOCITY],
    ]);
    expect(synth.sent).toEqual([]);
  });

  it("puts every light out when cleared and moves the wanted notes when the output changes", async () => {
    const { c, hub, synth } = await setup();
    c.guideTo = "port-hub";
    c.guide([{ note: 64, hand: "right" }]);
    c.guideTo = "port-synth";
    expect(hub.sent.slice(3)).toEqual([[0x80, 64, 0], ...clearMessages()]);
    c.guide([{ note: 65, hand: "left" }]);
    c.clearGuide();
    expect(synth.sent).toEqual([...clearMessages(), [0x90, 64, GUIDE_VELOCITY], [0x80, 64, 0], [0x91, 65, GUIDE_VELOCITY], [0x81, 65, 0], ...clearMessages()]);
    // nothing is lit, so clearing again sends nothing
    c.clearGuide();
    expect(synth.sent).toHaveLength(8);
  });

  it("never sends system exclusive or any message other than note on, note off and all notes off", async () => {
    expect(isGuideMessage([0xf0, 0x7e, 0x7f])).toBe(false);
    expect(isGuideMessage([0xb0, 7, 100])).toBe(false);
    expect(isGuideMessage([0xc0, 1, 0])).toBe(false);
    expect(isGuideMessage([0x90, 200, 1])).toBe(false);
    expect(isGuideMessage([0x90, 60, 100])).toBe(true);
    expect(isGuideMessage([0xb1, 123, 0])).toBe(true);
    const { c, hub } = await setup();
    c.guideTo = "port-hub";
    c.guide([{ note: 300, hand: "right" }, { note: -1, hand: "left" }, { note: 61.5, hand: "left" }]);
    expect(hub.sent).toEqual(clearMessages());
    expect(guideStep([], [{ note: 60, hand: "right" }]).messages.every(isGuideMessage)).toBe(true);
  });

  it("notices an output that appears or goes", async () => {
    const { c, access, hub } = await setup();
    const seen: OutputPort[][] = [];
    c.subscribeOutputs((n) => seen.push(n));
    hub.state = "disconnected";
    access.onstatechange?.();
    expect(c.outputs).toEqual([{ id: "port-synth", name: "Synth" }]);
    c.guideTo = "port-hub";
    c.guide([{ note: 60, hand: "right" }]);
    expect(hub.sent).toEqual([]);
    expect(seen).toEqual([[{ id: "port-synth", name: "Synth" }]]);
  });

  it("keeps a note's light on while the other hand still needs it, since the hub has one light per note", async () => {
    const { c, hub } = await setup();
    c.guideTo = "port-hub";
    c.guide([{ note: 60, hand: "right" }, { note: 60, hand: "left" }]);
    // the right hand moves on but the left still wants middle C: no note off, which would put the hub's light out
    c.guide([{ note: 60, hand: "left" }]);
    expect(hubLights(hub.sent)).toEqual([60]);
    // a key that moves from one hand to the other stays lit
    c.guide([{ note: 62, hand: "right" }]);
    c.guide([{ note: 62, hand: "left" }]);
    expect(hubLights(hub.sent)).toEqual([62]);
    // once no hand wants a note, each channel that had it on gets its note off
    c.guide([]);
    expect(hub.sent).toEqual([
      ...clearMessages(),
      [0x90, 60, GUIDE_VELOCITY],
      [0x91, 60, GUIDE_VELOCITY],
      [0x80, 60, 0],
      [0x81, 60, 0],
      [0x90, 62, GUIDE_VELOCITY],
      [0x91, 62, GUIDE_VELOCITY],
      [0x80, 62, 0],
      [0x81, 62, 0],
    ]);
  });

  it("lights exactly the wanted notes on the hub after every change and leaves no voice sounding", async () => {
    const random = seeded(7);
    for (let run = 0; run < 50; run++) {
      const { c, hub } = await setup();
      c.guideTo = "port-hub";
      for (let step = 0; step < 40; step++) {
        // a few notes from a narrow range, so the hands often share a note
        const wanted: GuideNote[] = [];
        for (let i = Math.floor(random() * 4); i > 0; i--) wanted.push({ note: 58 + Math.floor(random() * 5), hand: random() < 0.5 ? "left" : "right" });
        c.guide(wanted);
        expect(hubLights(hub.sent)).toEqual([...new Set(wanted.map((g) => g.note))].sort((a, b) => a - b));
        // every hand that wants a note has it sounding on its own channel
        for (const g of wanted) expect(synthVoices(hub.sent)).toContain(`${g.hand === "right" ? 0 : 1}:${g.note}`);
      }
      c.clearGuide();
      expect(hubLights(hub.sent)).toEqual([]);
      expect(synthVoices(hub.sent)).toEqual([]);
    }
  });

  it("drops a guide note the output sends straight back, judged on the event clock", async () => {
    const access = new FakeAccessWithOutputs();
    const loop = new FakeOutput("IAC Driver Bus 1", "iac-out");
    const back = new FakeInput("IAC Driver Bus 1");
    access.addOutput(loop);
    access.inputs.set("iac-in", back);
    const g = guideHost(access);
    const c = new MidiConnection(g.h);
    const played: string[] = [];
    const activity: boolean[] = [];
    c.onNote = (n) => played.push(`${n.on ? "on" : "off"} ${n.note} at ${n.atMs}`);
    c.onActivity = (a) => activity.push(a);
    await c.connect();
    c.guideTo = "iac-out";
    g.at(1000);
    c.guide([{ note: 62, hand: "right" }]);
    // the loopback's copy of the guide note: the same note and velocity, inside the window
    back.send([0x90, 62, GUIDE_VELOCITY], 1001);
    back.send([0x90, 62, GUIDE_VELOCITY], 1000 + ECHO_MS);
    expect(played).toEqual([]);
    expect(activity).toEqual([]);
    // a real press of the same key with its own velocity inside the window, a press of another key and one from before
    // the guide went out all count
    back.send([0x90, 62, 87], 1005);
    back.send([0x90, 64, GUIDE_VELOCITY], 1002);
    back.send([0x90, 62, GUIDE_VELOCITY], 999);
    // the same note and velocity once the window has passed is a person playing
    back.send([0x90, 62, GUIDE_VELOCITY], 1000 + ECHO_MS + 1);
    expect(played).toEqual(["on 62 at 1005", "on 64 at 1002", "on 62 at 999", `on 62 at ${1000 + ECHO_MS + 1}`]);
    // a guide note on sent later starts a new window
    g.at(5000);
    c.guide([{ note: 65, hand: "left" }]);
    back.send([0x91, 65, GUIDE_VELOCITY], 5003);
    expect(played).toHaveLength(4);
  });

  it("puts the lights out when the page is hidden and back when it is shown again from the cache", async () => {
    const { c, hub, g } = await setup();
    c.guideTo = "port-hub";
    c.guide([{ note: 60, hand: "right" }]);
    g.page(false);
    expect(hub.sent).toEqual([...clearMessages(), [0x90, 60, GUIDE_VELOCITY], [0x80, 60, 0], ...clearMessages()]);
    g.page(true);
    expect(hub.sent.at(-1)).toEqual([0x90, 60, GUIDE_VELOCITY]);
    // after practice ends nothing is wanted, so hiding the page again sends nothing and showing it lights nothing
    c.clearGuide();
    expect(hub.sent).toHaveLength(10);
    g.page(false);
    g.page(true);
    expect(hubLights(hub.sent)).toEqual([]);
    expect(hub.sent).toHaveLength(10);
  });

  it("forgets what an output shows once it goes away, then sends it the wanted notes when it is back", async () => {
    const { c, hub, access } = await setup();
    c.guideTo = "port-hub";
    c.guide([{ note: 60, hand: "right" }]);
    hub.state = "disconnected";
    access.onstatechange?.();
    // the next notes are kept while it is away and nothing is sent to it
    c.guide([{ note: 62, hand: "right" }]);
    expect(hub.sent).toEqual([...clearMessages(), [0x90, 60, GUIDE_VELOCITY]]);
    hub.state = "connected";
    access.onstatechange?.();
    expect(hub.sent.slice(3)).toEqual([...clearMessages(), [0x90, 62, GUIDE_VELOCITY]]);
    // a state change that leaves it as it was sends nothing more
    access.onstatechange?.();
    expect(hub.sent).toHaveLength(6);
  });

  it("starts the next send with all notes off when a send fails, since the output's lights are not known", async () => {
    const { c, hub } = await setup();
    c.guideTo = "port-hub";
    c.guide([{ note: 60, hand: "right" }]);
    hub.fail = true;
    c.guide([{ note: 62, hand: "right" }]);
    hub.fail = false;
    c.guide([{ note: 64, hand: "right" }]);
    expect(hub.sent).toEqual([...clearMessages(), [0x90, 60, GUIDE_VELOCITY], ...clearMessages(), [0x90, 64, GUIDE_VELOCITY]]);
    expect(hubLights(hub.sent)).toEqual([64]);
  });

  it("tells apart two outputs with the same name by id and never picks one by its name", async () => {
    const access = new FakeAccessWithOutputs();
    const first = new FakeOutput("MELOPHOS hub", "port-a");
    const second = new FakeOutput("MELOPHOS hub", "port-b");
    access.addOutput(first);
    access.addOutput(second);
    const c = new MidiConnection(host(access));
    await c.connect();
    expect(c.outputs).toEqual([
      { id: "port-a", name: "MELOPHOS hub" },
      { id: "port-b", name: "MELOPHOS hub" },
    ]);
    c.guideTo = "port-b";
    c.guide([{ note: 60, hand: "right" }]);
    expect(first.sent).toEqual([]);
    expect(second.sent).toEqual([...clearMessages(), [0x90, 60, GUIDE_VELOCITY]]);
    // a name matches no output: a choice that went by name could move between the two, leaving one lit for good
    c.guideTo = "MELOPHOS hub";
    c.guide([{ note: 62, hand: "right" }]);
    expect(first.sent).toEqual([]);
    expect(second.sent.slice(3)).toEqual([[0x80, 60, 0], ...clearMessages()]);
  });

  it("lights the wanted notes again on a hub that drops out and comes back while the piece waits on one step", async () => {
    const { c, hub, access } = await setup();
    c.guideTo = "port-hub";
    c.guide([{ note: 60, hand: "right" }]);
    expect(hub.lights).toEqual([60]);
    // the player is still on the same step, so nothing new is asked for while the hub is away
    hub.drop();
    access.onstatechange?.();
    hub.back();
    access.onstatechange?.();
    expect(hub.lights).toEqual([60]);
  });

  it("puts every light out on clearGuide after a send failed, since what the output shows is not known", async () => {
    const { c, hub } = await setup();
    c.guideTo = "port-hub";
    c.guide([{ note: 60, hand: "right" }]);
    // the note off for 60 never arrives, so the hub may still show it
    hub.fail = true;
    c.guide([]);
    hub.fail = false;
    expect(hub.lights).toEqual([60]);
    c.clearGuide();
    expect(hub.lights).toEqual([]);
  });

  it("starts a newly chosen output with all notes off, since a page that died without pagehide may have left lights on", async () => {
    const { hub, access } = await setup();
    // an earlier page lit 62 and 70, then was killed by a crash, a force quit or a discarded tab: no pagehide ran and
    // the operating system kept the Bluetooth link up, so the hub never cleared them
    const dead = new MidiConnection(guideHost(access).h);
    await dead.connect();
    dead.guideTo = "port-hub";
    dead.guide([
      { note: 62, hand: "right" },
      { note: 70, hand: "left" },
    ]);
    expect(hub.lights).toEqual([62, 70]);
    const c = new MidiConnection(guideHost(access).h);
    await c.connect();
    c.guideTo = "port-hub";
    c.guide([{ note: 62, hand: "right" }]);
    expect(hub.lights).toEqual([62]);
  });

  // a loopback output with its input, a host with a clock and what the player is heard to play
  const loopback = async (): Promise<{ c: MidiConnection; loop: FakeOutput; back: FakeInput; access: FakeAccessWithOutputs; g: ReturnType<typeof guideHost>; played: string[]; activity: boolean[] }> => {
    const access = new FakeAccessWithOutputs();
    const loop = new FakeOutput("IAC Driver Bus 1", "iac-out");
    const back = new FakeInput("IAC Driver Bus 1");
    access.addOutput(loop);
    access.inputs.set("iac-in", back);
    const g = guideHost(access);
    const c = new MidiConnection(g.h);
    const played: string[] = [];
    const activity: boolean[] = [];
    c.onNote = (n) => played.push(`${n.on ? "on" : "off"} ${n.note}`);
    c.onActivity = (a) => activity.push(a);
    await c.connect();
    c.guideTo = "iac-out";
    return { c, loop, back, access, g, played, activity };
  };

  it("drops the note off that pairs with a dropped echo, so a key the player holds stays held while its guide goes on and off", async () => {
    const { c, back, g, played, activity } = await loopback();
    // the player holds 64 before its light comes on
    back.send([0x90, 64, 71], 2000);
    g.at(2001);
    c.guide([{ note: 64, hand: "right" }]);
    // the loopback sends the guide's note on back, then its note off
    back.send([0x90, 64, GUIDE_VELOCITY], 2002);
    g.at(2100);
    c.guide([]);
    back.send([0x80, 64, 0], 2101);
    expect(played).toEqual(["on 64"]);
    expect(activity.at(-1)).toBe(true);
    // the player lets go
    back.send([0x80, 64, 0], 2500);
    expect(played).toEqual(["on 64", "off 64"]);
    expect(activity.at(-1)).toBe(false);
  });

  it("counts the player's own release once the output was sent all notes off in place of the echo's note off", async () => {
    const { c, loop, back, access, g, played } = await loopback();
    g.at(1000);
    c.guide([{ note: 64, hand: "right" }]);
    back.send([0x90, 64, GUIDE_VELOCITY], 1001);
    // the output goes away and comes back: it is sent all notes off and the wanted note again, so the note off that
    // would have paired with the first echo never comes
    loop.drop();
    access.onstatechange?.();
    g.at(3000);
    loop.back();
    access.onstatechange?.();
    back.send([0x90, 64, GUIDE_VELOCITY], 3001);
    g.at(3500);
    c.guide([]);
    back.send([0x80, 64, 0], 3501);
    expect(played).toEqual([]);
    // the player presses 64 and lets go: both count
    back.send([0x90, 64, 80], 4000);
    back.send([0x80, 64, 0], 4200);
    expect(played).toEqual(["on 64", "off 64"]);
  });

  it("sends guide notes at a velocity no common keyboard uses as its fixed one, so a fixed-velocity press is never taken for an echo", async () => {
    // 64 is Yamaha's fixed velocity with touch response off, 100 is Casio's and 127 is the most a key can send
    for (const fixed of [64, 100, 127]) expect(GUIDE_VELOCITY).not.toBe(fixed);
    const { c, back, g, played } = await loopback();
    g.at(1000);
    c.guide([{ note: 62, hand: "right" }]);
    for (const fixed of [64, 100, 127]) back.send([0x90, 62, fixed], 1000 + fixed / 10);
    expect(played).toEqual(["on 62", "on 62", "on 62"]);
  });
});
