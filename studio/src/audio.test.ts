// the synth against a stand-in for the Web Audio API that records what was scheduled and what is wired to what
import { afterEach, describe, expect, it, vi } from "vitest";

import { Synth } from "./audio";

interface Ramp {
  kind: string;
  value: number;
  at: number;
}

class FakeParam {
  value = 0;
  ramps: Ramp[] = [];
  setValueAtTime(value: number, at: number): void {
    this.ramps.push({ kind: "set", value, at });
  }
  linearRampToValueAtTime(value: number, at: number): void {
    this.ramps.push({ kind: "linear", value, at });
  }
  // a browser throws a RangeError for an exponential ramp to 0. this stand-in also refuses a level below 0, which is
  // stricter than a browser and never meant here
  exponentialRampToValueAtTime(value: number, at: number): void {
    if (value <= 0) throw new RangeError(`an exponential ramp cannot reach ${value}`);
    this.ramps.push({ kind: "exp", value, at });
  }
}

class FakeNode {
  gain = new FakeParam();
  frequency = new FakeParam();
  type = "";
  started: number | null = null;
  stopped: number | null = null;
  // every node this one sends its sound to, in the order it was connected
  targets: unknown[] = [];
  connect<T>(next: T): T {
    this.targets.push(next);
    return next;
  }
  start(at: number): void {
    this.started = at;
  }
  stop(at: number): void {
    this.stopped = at;
  }
}

class FakeContext {
  static last: FakeContext | null = null;
  state = "suspended";
  currentTime = 2;
  destination = new FakeNode();
  onstatechange: (() => void) | null = null;
  oscillators: FakeNode[] = [];
  gains: FakeNode[] = [];
  constructor() {
    FakeContext.last = this;
  }
  createGain(): FakeNode {
    const n = new FakeNode();
    this.gains.push(n);
    return n;
  }
  createOscillator(): FakeNode {
    const n = new FakeNode();
    this.oscillators.push(n);
    return n;
  }
  resume(): Promise<void> {
    this.state = "running";
    return Promise.resolve();
  }
  suspend(): Promise<void> {
    this.state = "suspended";
    this.onstatechange?.();
    return Promise.resolve();
  }
}

// a browser that keeps the sound blocked: resume answers but the context stays suspended
class StuckContext extends FakeContext {
  override resume(): Promise<void> {
    return Promise.resolve();
  }
}

// the times rounded to the millisecond, so a sum such as 2 + 0.01 compares as the number it means
const envelope = (node: FakeNode): Ramp[] => node.gain.ramps.map((r) => ({ ...r, at: Math.round(r.at * 1000) / 1000 }));

async function unlocked(): Promise<{ synth: Synth; ctx: FakeContext; master: FakeNode }> {
  vi.stubGlobal("AudioContext", FakeContext);
  const synth = new Synth();
  await synth.unlock();
  const ctx = FakeContext.last!;
  return { synth, ctx, master: ctx.gains[0]! };
}

afterEach(() => {
  vi.unstubAllGlobals();
  FakeContext.last = null;
});

describe("the synth", () => {
  it("says no sound where the browser has no audio and does nothing before it is unlocked", async () => {
    vi.stubGlobal("AudioContext", undefined);
    const s = new Synth();
    expect(s.available).toBe(false);
    expect(await s.unlock()).toBe(false);
    s.tone(60, 0, 1);
    s.click(0, true);
    s.wrong();
    expect(s.now()).toBe(0);
    expect(s.at(100, 0)).toBe(0);
    expect(s.running).toBe(false);
  });

  it("starts the context from a press, wires the master level to the speakers and keeps the volume between 0 and 1", async () => {
    vi.stubGlobal("AudioContext", FakeContext);
    const s = new Synth();
    s.volume = 3;
    expect(await s.unlock()).toBe(true);
    expect(s.running).toBe(true);
    const ctx = FakeContext.last!;
    const master = ctx.gains[0]!;
    expect(master.targets).toEqual([ctx.destination]);
    expect(master.gain.ramps.at(-1)).toEqual({ kind: "set", value: 1, at: 2 });
    s.setVolume(-1);
    expect(master.gain.ramps.at(-1)?.value).toBe(0);
    // a second unlock reuses the one context
    await s.unlock();
    expect(ctx.gains).toHaveLength(1);
  });

  it("says there is no sound when the browser keeps the context suspended", async () => {
    vi.stubGlobal("AudioContext", StuckContext);
    const s = new Synth();
    expect(await s.unlock()).toBe(false);
    expect(s.running).toBe(false);
  });

  it("plays a tone at the note's pitch through its own level and the master, never in the past and never shorter than 0.12 s", async () => {
    const { synth, ctx, master } = await unlocked();
    synth.tone(69, 1, 0.01);
    const [a4] = ctx.oscillators;
    const level = ctx.gains[1]!;
    expect(a4!.targets).toEqual([level]);
    expect(level.targets).toEqual([master]);
    expect(master.targets).toEqual([ctx.destination]);
    expect(a4!.type).toBe("triangle");
    expect(a4!.frequency.value).toBe(440);
    expect(a4!.started).toBe(2);
    expect(a4!.stopped).toBeCloseTo(2 + 0.12 + 0.02);
    // a 10 ms rise to 0.28, held, then a 60 ms fall to near silence at the end
    expect(envelope(level)).toEqual([
      { kind: "set", value: 0.0001, at: 2 },
      { kind: "linear", value: 0.28, at: 2.01 },
      { kind: "set", value: 0.28, at: 2.06 },
      { kind: "linear", value: 0.0001, at: 2.12 },
    ]);
    synth.tone(60, 5, 1);
    expect(ctx.oscillators[1]!.frequency.value).toBeCloseTo(261.63, 2);
    expect(ctx.oscillators[1]!.started).toBe(5);
  });

  it("clicks higher and louder on the first beat of a bar and fades the click out without reaching 0", async () => {
    const { synth, ctx, master } = await unlocked();
    synth.click(3, true);
    synth.click(3.5, false);
    expect(ctx.oscillators.map((o) => o.frequency.value)).toEqual([1600, 1000]);
    expect(ctx.oscillators.map((o) => o.started)).toEqual([3, 3.5]);
    expect(ctx.oscillators[0]!.stopped).toBeCloseTo(3.06);
    const [accent, plain] = [ctx.gains[1]!, ctx.gains[2]!];
    expect(ctx.oscillators.map((o) => o.targets)).toEqual([[accent], [plain]]);
    expect(accent.targets).toEqual([master]);
    expect(envelope(accent)).toEqual([
      { kind: "set", value: 0.0001, at: 3 },
      { kind: "linear", value: 0.5, at: 3.003 },
      { kind: "exp", value: 0.0001, at: 3.05 },
    ]);
    expect(envelope(plain)[1]).toEqual({ kind: "linear", value: 0.32, at: 3.503 });
  });

  it("plays the soft wrong-note tone now through the master", async () => {
    const { synth, ctx, master } = await unlocked();
    synth.wrong();
    const [o] = ctx.oscillators;
    const level = ctx.gains[1]!;
    expect(o!.targets).toEqual([level]);
    expect(level.targets).toEqual([master]);
    expect(o!.frequency.value).toBeCloseTo(130.8);
    expect(o!.started).toBe(2);
    expect(o!.stopped).toBeCloseTo(2.25, 6);
    expect(envelope(level)).toEqual([
      { kind: "set", value: 0.0001, at: 2 },
      { kind: "linear", value: 0.18, at: 2.01 },
      { kind: "linear", value: 0.0001, at: 2.22 },
    ]);
  });

  it("reports sound lost under a running piece but not a pause it was asked for", async () => {
    vi.stubGlobal("AudioContext", FakeContext);
    const s = new Synth();
    const lost = vi.fn();
    s.onLost = lost;
    await s.unlock();
    const ctx = FakeContext.last!;
    ctx.state = "interrupted";
    ctx.onstatechange?.();
    expect(lost).toHaveBeenCalledTimes(1);
    s.suspend();
    expect(ctx.state).toBe("suspended");
    expect(lost).toHaveBeenCalledTimes(1);
  });
});
