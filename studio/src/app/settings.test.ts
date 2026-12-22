import { createElement, type ReactNode } from "react";
import { renderToString } from "react-dom/server";
import { afterEach, describe, expect, it, vi } from "vitest";

import { DEFAULT_SETTINGS, applySettings, reducedMotion, sanitise, type Settings } from "./settings";

describe("settings", () => {
  it("takes the defaults for nothing or for junk", () => {
    expect(sanitise(null)).toEqual(DEFAULT_SETTINGS);
    expect(sanitise("text")).toEqual(DEFAULT_SETTINGS);
    expect(sanitise({ theme: "neon", volume: 7, calibrationMs: "soon", distance: 3 })).toEqual(DEFAULT_SETTINGS);
  });

  it("keeps valid values and drops the rest", () => {
    const s = sanitise({ theme: "dark", distance: "far", naming: "german", octave: "c3", volume: 0.25, metronome: true, calibrationMs: 35, labels: "bad" });
    expect(s).toMatchObject({ theme: "dark", distance: "far", naming: "german", octave: "c3", volume: 0.25, metronome: true, calibrationMs: 35, labels: "c" });
  });
});

describe("each setting is checked against what it may be", () => {
  const choices: [keyof Settings, unknown[]][] = [
    ["theme", ["system", "light", "dark"]],
    ["contrast", ["standard", "more"]],
    ["distance", ["near", "stand", "far"]],
    ["controls", ["right", "left"]],
    ["motion", ["system", "reduce"]],
    ["naming", ["english", "german", "solfege"]],
    ["octave", ["c4", "c3"]],
    ["accidental", ["sharp", "flat"]],
    ["labels", ["c", "white", "none"]],
    ["guidance", ["auto", "steps", "lane"]],
    ["pedal", ["repeat", "next"]],
  ];

  it("keeps every allowed choice and refuses anything else", () => {
    for (const [key, allowed] of choices) {
      for (const v of allowed) expect(sanitise({ [key]: v })[key], `${key}=${String(v)}`).toBe(v);
      for (const v of ["", "LIGHT", 1, null, true, {}]) expect(sanitise({ [key]: v })[key], `${key}=${String(v)}`).toBe(DEFAULT_SETTINGS[key]);
    }
  });

  it("takes only a real true or false for a switch", () => {
    for (const key of ["metronome", "wrongSound", "keySound", "spoken", "onlineVoice", "gameSound", "speechOffered", "lightSensitivity", "beatIndicator"] as const) {
      expect(sanitise({ [key]: !DEFAULT_SETTINGS[key] })[key]).toBe(!DEFAULT_SETTINGS[key]);
      for (const v of ["true", 1, 0, null]) expect(sanitise({ [key]: v })[key], `${key}=${String(v)}`).toBe(DEFAULT_SETTINGS[key]);
    }
  });

  it("keeps the volume between 0 and 1", () => {
    expect(sanitise({ volume: 0 }).volume).toBe(0);
    expect(sanitise({ volume: 1 }).volume).toBe(1);
    for (const v of [-0.1, 1.01, Number.NaN, "0.5"]) expect(sanitise({ volume: v }).volume).toBe(DEFAULT_SETTINGS.volume);
  });

  it("keeps a calibration from -500 to 500 ms or none", () => {
    for (const v of [-500, 0, 500, null]) expect(sanitise({ calibrationMs: v }).calibrationMs).toBe(v);
    expect(sanitise({ calibrationMs: 40 }).calibrationMs).toBe(40);
    for (const v of [-501, 501, Number.NaN, "20"]) expect(sanitise({ calibrationMs: v }).calibrationMs).toBeNull();
  });

  it("keeps a MIDI input name of up to 120 characters", () => {
    expect(sanitise({ midiInput: "k".repeat(120) }).midiInput).toHaveLength(120);
    expect(sanitise({ midiInput: "k".repeat(121) }).midiInput).toBe("");
    expect(sanitise({ midiInput: 5 }).midiInput).toBe("");
  });

  it("keeps a server address only as the origin of an allowed address", () => {
    expect(sanitise({ serverUrl: "https://own.example/some/path?x=1" }).serverUrl).toBe("https://own.example");
    expect(sanitise({ serverUrl: "http://localhost:8000/" }).serverUrl).toBe("http://localhost:8000");
    for (const v of ["http://own.example", "https://user:pw@own.example", "not an address", "javascript:alert(1)", "", 7]) expect(sanitise({ serverUrl: v }).serverUrl, String(v)).toBe("");
  });

  it("drops a field it does not know", () => {
    expect(sanitise({ evil: "x", theme: "dark" })).not.toHaveProperty("evil");
  });
});

describe("the settings reach the page", () => {
  afterEach(() => vi.unstubAllGlobals());

  it("set and clear the root attributes the styles read", () => {
    const root = { dataset: {} as Record<string, string> } as unknown as HTMLElement;
    applySettings({ ...DEFAULT_SETTINGS, theme: "dark", contrast: "more", distance: "far", controls: "left", motion: "reduce" }, root);
    expect({ ...root.dataset }).toEqual({ theme: "dark", contrast: "more", distance: "far", controls: "left", motion: "reduce" });
    applySettings(DEFAULT_SETTINGS, root);
    expect({ ...root.dataset }).toEqual({ distance: "near", controls: "right" });
  });

  it("reduce motion when the player asks or the device does", () => {
    let deviceAsks = false;
    vi.stubGlobal("window", { matchMedia: () => ({ matches: deviceAsks }) });
    expect(reducedMotion({ ...DEFAULT_SETTINGS, motion: "system" })).toBe(false);
    expect(reducedMotion({ ...DEFAULT_SETTINGS, motion: "reduce" })).toBe(true);
    deviceAsks = true;
    expect(reducedMotion({ ...DEFAULT_SETTINGS, motion: "system" })).toBe(true);
  });
});

// a fresh copy of the module on a page with storage, a window and a root element that record what they are given
async function freshPage(saved: string | null = null, storage: "works" | "blocked" = "works") {
  const stored = new Map<string, string>();
  if (saved !== null) stored.set("melophos.settings", saved);
  const writes: string[] = [];
  const events: string[] = [];
  const root = { dataset: {} as Record<string, string> };
  const blocked = (): never => {
    throw new DOMException("storage is blocked", "SecurityError");
  };
  vi.stubGlobal(
    "localStorage",
    storage === "blocked"
      ? { getItem: blocked, setItem: blocked }
      : {
          getItem: (k: string) => stored.get(k) ?? null,
          setItem: (k: string, v: string) => {
            writes.push(`${k}=${v}`);
            stored.set(k, v);
          },
        },
  );
  vi.stubGlobal("window", { dispatchEvent: (e: Event) => (events.push(e.type), true), matchMedia: () => ({ matches: false }) });
  vi.stubGlobal("document", { documentElement: root });
  vi.resetModules();
  const settings = await import("./settings");
  const saves = (): unknown[] => writes.map((w) => JSON.parse(w.slice("melophos.settings=".length)));
  return { settings, writes, saves, events, root };
}

describe("reading the saved settings", () => {
  afterEach(() => vi.unstubAllGlobals());

  it("keeps only what is valid from what was saved", async () => {
    const { settings } = await freshPage(JSON.stringify({ theme: "dark", volume: 0.3, evil: 1, serverUrl: "https://own.example/some/path" }));
    expect(settings.getSettings()).toEqual({ ...DEFAULT_SETTINGS, theme: "dark", volume: 0.3, serverUrl: "https://own.example" });
  });

  it("starts from the defaults when the saved text is broken or storage is blocked", async () => {
    expect((await freshPage("{not json")).settings.getSettings()).toEqual(DEFAULT_SETTINGS);
    expect((await freshPage(null, "blocked")).settings.getSettings()).toEqual(DEFAULT_SETTINGS);
  });
});

describe("changing a setting", () => {
  afterEach(() => vi.unstubAllGlobals());

  it("tells the page that the server changed only when the address really changes", async () => {
    const { settings, events } = await freshPage();
    expect(settings.SERVER_CHANGED).toBe("melophos-server-changed");
    settings.updateSettings({ theme: "dark" });
    expect(events).toEqual([]);
    settings.updateSettings({ serverUrl: "https://own.example" });
    expect(events).toEqual([settings.SERVER_CHANGED]);
    // the same server written another way is the same address, so its token and data stay
    settings.updateSettings({ serverUrl: "https://own.example/other/path" });
    settings.updateSettings({ volume: 0.2 });
    expect(events).toEqual([settings.SERVER_CHANGED]);
    settings.updateSettings({ serverUrl: "https://other.example" });
    settings.updateSettings({ serverUrl: "" });
    expect(events).toEqual([settings.SERVER_CHANGED, settings.SERVER_CHANGED, settings.SERVER_CHANGED]);
  });

  it("saves the whole of the checked settings, never the change as it came", async () => {
    const { settings, saves } = await freshPage();
    settings.updateSettings({ volume: 0.3, theme: "neon" as Settings["theme"] });
    expect(saves()).toEqual([{ ...DEFAULT_SETTINGS, volume: 0.3 }]);
    expect(saves()[0]).toEqual(settings.getSettings());
  });

  it("applies the change to the page and tells each view once", async () => {
    const { settings, root } = await freshPage();
    const heard = vi.fn();
    const stop = settings.subscribeSettings(heard);
    settings.updateSettings({ theme: "dark", contrast: "more" });
    expect(root.dataset).toMatchObject({ theme: "dark", contrast: "more" });
    expect(heard).toHaveBeenCalledTimes(1);
    stop();
    settings.updateSettings({ theme: "light" });
    expect(heard).toHaveBeenCalledTimes(1);
  });

  it("keeps the change for this visit when storage is blocked", async () => {
    const { settings } = await freshPage(null, "blocked");
    expect(() => settings.updateSettings({ theme: "dark" })).not.toThrow();
    expect(settings.getSettings().theme).toBe("dark");
  });

  it("goes back to the defaults on reset, saves them and drops the server", async () => {
    const { settings, saves, events } = await freshPage();
    settings.updateSettings({ theme: "dark", serverUrl: "https://own.example" });
    settings.resetSettings();
    expect(settings.getSettings()).toEqual(DEFAULT_SETTINGS);
    expect(saves().at(-1)).toEqual(DEFAULT_SETTINGS);
    expect(events).toEqual([settings.SERVER_CHANGED, settings.SERVER_CHANGED]);
  });

  it("forgets everything after Delete everything without writing anything back", async () => {
    const { settings, writes, root } = await freshPage();
    settings.updateSettings({ theme: "dark", volume: 0.1 });
    expect(writes).toHaveLength(1);
    const heard = vi.fn();
    settings.subscribeSettings(heard);
    settings.forgetSettings();
    expect(settings.getSettings()).toEqual(DEFAULT_SETTINGS);
    expect(writes).toHaveLength(1);
    expect(root.dataset["theme"]).toBeUndefined();
    expect(heard).toHaveBeenCalledTimes(1);
  });

  it("gives a view the settings as they stand", async () => {
    const { settings } = await freshPage();
    settings.updateSettings({ theme: "dark", volume: 0.4 });
    function Probe(): ReactNode {
      const s = settings.useSettings();
      return `${s.theme} ${s.volume}`;
    }
    expect(renderToString(createElement(Probe))).toBe("dark 0.4");
  });
});
