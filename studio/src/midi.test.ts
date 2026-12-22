import { describe, expect, it } from "vitest";

import { SUSTAIN_CONTROLLER, parseControlMessage, parseNoteMessage } from "./midi";

describe("control messages", () => {
  it("reads the controller, the value and the channel", () => {
    expect(parseControlMessage(new Uint8Array([0xb0, SUSTAIN_CONTROLLER, 127]))).toEqual({ controller: 64, value: 127, channel: 0 });
    expect(parseControlMessage(new Uint8Array([0xbf, 1, 0]))).toEqual({ controller: 1, value: 0, channel: 15 });
  });

  it("refuses a short message and every other kind", () => {
    expect(parseControlMessage(new Uint8Array([0xb0, 64]))).toBeNull();
    expect(parseControlMessage(new Uint8Array([]))).toBeNull();
    for (const status of [0x80, 0x90, 0xa0, 0xc0, 0xd0, 0xe0, 0xf8]) expect(parseControlMessage(new Uint8Array([status, 64, 127])), status.toString(16)).toBeNull();
  });
});

describe("note messages", () => {
  it("takes a note on with no velocity as it comes and reads the channel", () => {
    expect(parseNoteMessage(new Uint8Array([0x9f, 60, 0]))).toEqual({ note: 60, velocity: 0, channel: 15 });
  });

  it("refuses a pedal and a clock tick", () => {
    expect(parseNoteMessage(new Uint8Array([0xb0, 64, 127]))).toBeNull();
    expect(parseNoteMessage(new Uint8Array([0xf8, 0, 0]))).toBeNull();
  });

  it("refuses aftertouch, a controller, a program change, channel pressure and pitch bend", () => {
    for (const status of [0xa0, 0xb0, 0xc0, 0xd0, 0xe0]) expect(parseNoteMessage(new Uint8Array([status | 3, 60, 100])), status.toString(16)).toBeNull();
  });
});
