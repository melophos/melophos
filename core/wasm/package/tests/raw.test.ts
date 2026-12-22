// the exports of the raw package, below the wrapper: a caller that skips the wrapper still gets a refusal for a code
// the engine does not know, not a guess.

import assert from "node:assert/strict";
import { test } from "node:test";
import { Follower, follow_performance } from "../pkg/melophos_core_wasm.js";
import { loadModule } from "./load.ts";

loadModule();

const t = Uint32Array.of(0, 500);
const n = Uint8Array.of(60, 62);
const none = new Uint32Array(0);
const run = (hands: Uint8Array, known: Uint32Array, jumps: Uint32Array) => () =>
  follow_performance(t, n, hands, t, n, none, known, jumps);

test("the raw exports follow good input", () => {
  const r = run(Uint8Array.of(1, 2), Uint32Array.of(0, 0, 0), Uint32Array.of(1, 0))();
  assert.equal(r.events.length, 2 * 7);
  assert.equal(r.summary.length, 16);
  // an empty list of hand labels is no labels
  assert.equal(run(new Uint8Array(0), none, none)().summary[12], 0);
});

test("the raw exports refuse a hand code they do not know", () => {
  assert.throws(run(Uint8Array.of(1, 3), none, none), /hand label must be 0, 1 or 2/);
  assert.throws(() => new Follower(t, n, Uint8Array.of(0, 9), none, none), /hand label must be 0, 1 or 2/);
});

test("the raw exports refuse a practise code they do not know", () => {
  assert.throws(run(Uint8Array.of(1, 2), Uint32Array.of(0, 0, 3), none), /practise must be 0, 1 or 2/);
  assert.throws(() => new Follower(t, n, Uint8Array.of(1, 2), none, Uint32Array.of(1, 0, 7)), /practise must be 0, 1 or 2/);
});

test("the raw exports refuse a list of jumps with half a jump in it", () => {
  assert.throws(run(new Uint8Array(0), none, Uint32Array.of(0)), /jumps must hold a press index and a time/);
  assert.throws(run(new Uint8Array(0), none, Uint32Array.of(0, 0, 1)), /jumps must hold a press index and a time/);
  // a jump at the end comes before no press
  assert.throws(run(new Uint8Array(0), none, Uint32Array.of(2, 0)), /jump 0 must name a press/);
});
