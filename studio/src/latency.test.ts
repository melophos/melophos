import { describe, expect, it } from "vitest";

import { LatencyProbe, frameStats } from "./latency";

describe("press to frame", () => {
  it("is empty before any press", () => {
    expect(new LatencyProbe().stats()).toEqual({ count: 0, medianMs: 0, p95Ms: 0, maxMs: 0 });
  });

  it("gives the median, the 95th percentile and the slowest of what was recorded", () => {
    const p = new LatencyProbe();
    for (let i = 1; i <= 20; i++) p.record(1000, 1000 + i);
    expect(p.stats()).toEqual({ count: 20, medianMs: 11, p95Ms: 20, maxMs: 20 });
  });

  it("takes the middle one of an odd count as the median", () => {
    const p = new LatencyProbe();
    for (const d of [9, 3, 7, 1, 5]) p.record(1000, 1000 + d);
    // rank 0.5 x 5 = 2.5 rounds down to the third value, 5
    expect(p.stats()).toEqual({ count: 5, medianMs: 5, p95Ms: 9, maxMs: 9 });
  });

  it("drops a negative or broken figure rather than counting it as zero", () => {
    const p = new LatencyProbe();
    p.record(100, 90);
    p.record(Number.NaN, 10);
    p.record(0, Number.POSITIVE_INFINITY);
    p.record(10, 14);
    expect(p.stats()).toEqual({ count: 1, medianMs: 4, p95Ms: 4, maxMs: 4 });
  });

  it("keeps only the latest samples up to its limit and forgets them all on reset", () => {
    const p = new LatencyProbe(3);
    for (const d of [50, 1, 2, 3]) p.record(0, d);
    expect(p.stats()).toMatchObject({ count: 3, maxMs: 3 });
    p.reset();
    expect(p.stats().count).toBe(0);
  });
});

describe("frame intervals", () => {
  it("are the gaps between frames, not the frame times", () => {
    // one late frame: the gap before it is 36 ms and every other gap is 16 ms
    const times = Array.from({ length: 101 }, (_, i) => i * 16 + (i >= 50 ? 20 : 0));
    const s = frameStats(times);
    expect(s.frames).toBe(101);
    expect(s.maxMs).toBe(36);
    // 100 gaps sorted: 99 of 16 ms then the one of 36 ms. the 95th percentile is gap 95 (16 ms) and the 99th is gap 99,
    // the late one, so the 99th percentile sees the dropped frame and the 95th does not
    expect(s.p95Ms).toBe(16);
    expect(s.p99Ms).toBe(36);
  });

  it("are zero with fewer than two frames", () => {
    expect(frameStats([])).toEqual({ frames: 0, p95Ms: 0, p99Ms: 0, maxMs: 0 });
    expect(frameStats([5])).toEqual({ frames: 1, p95Ms: 0, p99Ms: 0, maxMs: 0 });
  });
});
