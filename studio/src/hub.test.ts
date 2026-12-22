import { describe, expect, it } from "vitest";

import { hubNotices } from "./hub";

describe("hub notices", () => {
  it("says nothing when no hub has reported", () => {
    expect(hubNotices(null)).toEqual([]);
    expect(hubNotices({})).toEqual([]);
    expect(hubNotices({ encrypted: true })).toEqual([]);
  });

  it("names the development mode in words, with the light it makes", () => {
    const [n] = hubNotices({ encrypted: false });
    expect(n?.headline).toBe("This hub is in development mode: its connection is not encrypted.");
    expect(n?.detail).toBe(
      "Anyone on your network could read what it sends. The hub shows this as a dim white glow on ten keys spread evenly along the bar, never the whole bar, for 2 seconds in every 30 seconds. Use it only while building and switch it off before you rely on it.",
    );
    expect(n?.problem).toBe(true);
  });
});

describe("hub notices without a field", () => {
  it("say nothing when the hub has not said whether it is encrypted", () => {
    expect(hubNotices({ encrypted: undefined })).toEqual([]);
  });
});
