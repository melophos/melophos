// the hub panels on Devices, driven in a real browser against fakes put in place before the page loads: a serial port
// that answers like firmware/lib/profilecmd and a Web MIDI output that records what it is sent. no real port or device
// is ever opened.
import AxeBuilder from "@axe-core/playwright";
import { expect, test, type Page } from "@playwright/test";
import { readFileSync } from "node:fs";
import { HUB_PROFILES_MAX, HUB_WORDS } from "../hub-words";

const AXE_TAGS = ["wcag2a", "wcag2aa", "wcag21a", "wcag21aa", "wcag22aa", "best-practice"];
const profile = (name: string): Buffer => readFileSync(new URL(`../../../profiles/${name}`, import.meta.url));

async function axe(page: Page): Promise<string> {
  const r = await new AxeBuilder({ page }).withTags(AXE_TAGS).options({ rules: { "color-contrast-enhanced": { enabled: true }, "target-size": { enabled: true } } }).analyze();
  return r.violations.map((v) => `${v.id}: ${v.help} (${v.nodes.length}, first: ${v.nodes[0]?.target.join(" ")})`).join("\n");
}

// a fake hub behind a fake serial port that answers and refuses in the hub's own words (tests/hub-words.ts). every line
// written is kept on window.__serialWritten. active is the profile the hub reports as active ("" when it uses its
// built-in keyboard). with holdPort the port is only given when the page calls window.__givePort(), as a browser does
// while its port chooser is open
async function fakeSerial(page: Page, options: { active?: string; holdPort?: boolean } = {}): Promise<void> {
  await page.addInitScript(({ active: first, holdPort, words, most }) => {
    const written: string[] = [];
    const w = window as unknown as { __serialWritten: string[]; __portClosed: boolean; __unplug: () => void; __givePort: () => void };
    w.__serialWritten = written;
    w.__portClosed = false;
    const stored = new Map<string, string>([["piano-88", "88-key keyboard (A0 to C8)"]]);
    let active = first;
    let push: ReadableStreamDefaultController<Uint8Array> | null = null;
    const enc = new TextEncoder();
    const dec = new TextDecoder();
    let pending = "";
    const answer = (line: string): string => {
      const [, verb = "", ...rest] = line.split(" ");
      const arg = rest.join(" ");
      if (verb === "list") return JSON.stringify({ ok: true, active, profiles: [...stored].map(([id, name]) => ({ id, name })) });
      if (verb === "switch") {
        if (!stored.has(arg)) return JSON.stringify({ ok: false, message: words.notFound });
        active = arg;
        return JSON.stringify({ ok: true, active });
      }
      if (verb === "put") {
        const p = JSON.parse(arg) as { id: string; name: string };
        if (!stored.has(p.id) && stored.size >= most) return JSON.stringify({ ok: false, message: words.full });
        stored.set(p.id, p.name);
        return JSON.stringify({ ok: true, id: p.id });
      }
      if (verb === "remove") {
        if (!stored.delete(arg)) return JSON.stringify({ ok: false, message: words.notFound });
        // the hub clears the active profile it removes and goes back to its built-in keyboard
        if (active === arg) active = "";
        return '{"ok":true}';
      }
      return JSON.stringify({ ok: false, message: words.unknown });
    };
    const port = {
      readable: new ReadableStream<Uint8Array>({ start: (c) => void (push = c) }),
      writable: new WritableStream<Uint8Array>({
        write(chunk) {
          pending += dec.decode(chunk);
          let at: number;
          while ((at = pending.indexOf("\n")) >= 0) {
            const line = pending.slice(0, at);
            pending = pending.slice(at + 1);
            written.push(line);
            // the hub prints log lines on the same port, so one comes before the answer
            setTimeout(() => push?.enqueue(enc.encode(`${words.log}\r\n${answer(line)}\r\n`)), 20);
          }
        },
      }),
      open: async () => undefined,
      close: async () => {
        w.__portClosed = true;
      },
    };
    w.__unplug = () => push?.close();
    let give: (() => void) | null = null;
    w.__givePort = () => give?.();
    const requestPort = (): Promise<typeof port> => (holdPort ? new Promise((resolve) => (give = () => resolve(port))) : Promise.resolve(port));
    Object.defineProperty(navigator, "serial", { value: { requestPort }, configurable: true });
  }, { active: options.active ?? "piano-88", holdPort: options.holdPort ?? false, words: HUB_WORDS, most: HUB_PROFILES_MAX });
}

const serialState = (page: Page): Promise<{ written: string[]; closed: boolean }> =>
  page.evaluate(() => {
    const w = window as unknown as { __serialWritten: string[]; __portClosed: boolean };
    return { written: w.__serialWritten, closed: w.__portClosed };
  });

test("profiles on a hub: list, refuse a bad file in the hub's words, add, switch and remove", async ({ page }) => {
  await fakeSerial(page);
  await page.goto("/#/devices");
  const panel = page.getByTestId("hub-profiles");
  await expect(panel).toBeVisible();
  // nothing is asked of the browser before the button
  expect(await page.evaluate(() => (window as unknown as { __serialWritten: string[] }).__serialWritten)).toEqual([]);
  await panel.getByRole("button", { name: "Connect a hub by USB" }).click();
  await expect(page.getByTestId("hub-profiles-message")).toContainText("Connected to the hub.");
  const list = page.getByTestId("hub-profile-list");
  const heading = page.getByTestId("hub-profile-heading");
  await expect(list.locator("li")).toHaveCount(1);
  await expect(list).toContainText("Active now");
  await expect(page.getByTestId("hub-profile-active")).toHaveText("Active profile: 88-key keyboard (A0 to C8).");

  // a file the hub would refuse is explained and never sent
  await page.getByTestId("hub-profile-file").setInputFiles({ name: "offset-negative.json", mimeType: "application/json", buffer: profile("invalid/offset-negative.json") });
  await expect(page.getByTestId("hub-profile-refused")).toHaveText("offset-negative.json cannot be used: leds.offset must be a whole number from 0 to 32. Nothing was sent to the hub.");
  await expect(page.getByTestId("hub-profile-send")).toHaveCount(0);

  // a good one is sent as one put line. its button goes away, so focus moves to the list's heading
  await page.getByTestId("hub-profile-file").setInputFiles({ name: "piano-61.json", mimeType: "application/json", buffer: profile("piano-61.json") });
  await page.getByTestId("hub-profile-send").focus();
  await page.keyboard.press("Enter");
  await expect(page.getByTestId("hub-profiles-message")).toContainText("The hub stored 61-key keyboard (C2 to C7)");
  await expect(list.locator("li")).toHaveCount(2);
  await expect(heading).toBeFocused();
  expect(await axe(page)).toBe("");

  await page.getByRole("button", { name: "Use 61-key keyboard (C2 to C7)" }).focus();
  await page.keyboard.press("Enter");
  await expect(page.getByTestId("hub-profiles-message")).toContainText("The hub now uses 61-key keyboard (C2 to C7).");
  await expect(list.locator('li[data-active="true"]')).toContainText("piano-61");
  await expect(heading).toBeFocused();

  await page.getByRole("button", { name: "Remove 88-key keyboard (A0 to C8)" }).focus();
  await page.keyboard.press("Enter");
  await page.getByRole("button", { name: "Yes, remove this profile" }).focus();
  await page.keyboard.press("Enter");
  await expect(page.getByTestId("hub-profiles-message")).toContainText("Removed 88-key keyboard (A0 to C8) from the hub.");
  await expect(list.locator("li")).toHaveCount(1);
  await expect(heading).toBeFocused();

  const sent = (await serialState(page)).written;
  expect(sent.map((l) => l.split(" ").slice(0, 2).join(" "))).toEqual(["profile list", "profile put", "profile list", "profile switch", "profile remove", "profile list"]);
  expect(sent.find((l) => l.startsWith("profile put"))).not.toContain("$schema");
});

test("a hub with no active profile says in words that it uses its built-in keyboard", async ({ page }) => {
  const none = "Active profile: none chosen. The hub uses its built-in 88-key keyboard.";
  await fakeSerial(page, { active: "" });
  await page.goto("/#/devices");
  await page.getByRole("button", { name: "Connect a hub by USB" }).click();
  const active = page.getByTestId("hub-profile-active");
  await expect(active).toHaveText(none);
  await expect(page.getByTestId("hub-profile-list")).not.toContainText("Active now");
  // choosing one names it. removing the active one takes the hub back to its built-in keyboard and the panel says so
  await page.getByRole("button", { name: "Use 88-key keyboard (A0 to C8)" }).click();
  await expect(active).toHaveText("Active profile: 88-key keyboard (A0 to C8).");
  await page.getByRole("button", { name: "Remove 88-key keyboard (A0 to C8)" }).click();
  await page.getByRole("button", { name: "Yes, remove this profile" }).click();
  await expect(page.getByTestId("hub-profiles-message")).toContainText("Removed 88-key keyboard (A0 to C8) from the hub.");
  await expect(active).toHaveText(none);
  await expect(page.getByTestId("hub-profile-empty")).toHaveText("The hub has no stored profiles.");
});

test("a hub that goes away takes the panel back to its Connect button", async ({ page }) => {
  await fakeSerial(page);
  await page.goto("/#/devices");
  await page.getByRole("button", { name: "Connect a hub by USB" }).click();
  await expect(page.getByTestId("hub-profiles-message")).toContainText("Connected to the hub.");
  await page.evaluate(() => (window as unknown as { __unplug: () => void }).__unplug());
  await expect(page.getByRole("button", { name: "Connect a hub by USB" })).toBeVisible();
  await expect(page.getByTestId("hub-profiles-message")).toHaveText("The hub is no longer connected. Plug it in and connect again.");
});

test("leaving Devices while the browser is still choosing a port closes the port when it comes", async ({ page }) => {
  await fakeSerial(page, { holdPort: true });
  await page.goto("/#/devices");
  await page.getByRole("button", { name: "Connect a hub by USB" }).click();
  await page.goto("/#/");
  await expect(page.getByTestId("hub-profiles")).toHaveCount(0);
  await page.evaluate(() => (window as unknown as { __givePort: () => void }).__givePort());
  await expect.poll(async () => (await serialState(page)).closed).toBe(true);
  expect((await serialState(page)).written).toEqual([]);
});

test("a browser with no Web Serial says so and keeps the 88-key default", async ({ page }) => {
  await page.addInitScript(() => Object.defineProperty(navigator, "serial", { value: undefined, configurable: true }));
  await page.goto("/#/devices");
  await expect(page.getByTestId("hub-profiles-unsupported")).toContainText("Without a hub connected the Studio uses the 88-key keyboard.");
});

test("guide notes go to the chosen MIDI output while a piece is practised and the lights go out after", async ({ page }) => {
  await page.addInitScript(() => {
    const sent: number[][] = [];
    (window as unknown as { __midiSent: number[][] }).__midiSent = sent;
    const output = { name: "MELOPHOS hub", state: "connected", send: (bytes: number[]) => sent.push([...bytes]) };
    const input = { name: "Keys", state: "connected", onmidimessage: null };
    const access = { inputs: new Map([["k", input]]), outputs: new Map([["o", output]]), onstatechange: null };
    Object.defineProperty(navigator, "requestMIDIAccess", { value: () => Promise.resolve(access), configurable: true });
  });
  await page.goto("/#/devices");
  await page.getByRole("button", { name: "Connect a keyboard" }).click();
  await page.getByTestId("midi-output").selectOption("MELOPHOS hub");
  expect(await axe(page)).toBe("");
  await page.goto("/#/practise/twinkle");
  await expect(page.locator("main h1")).toBeVisible();
  await expect.poll(() => page.evaluate(() => (window as unknown as { __midiSent: number[][] }).__midiSent.length)).toBeGreaterThan(2);
  const sent = await page.evaluate(() => (window as unknown as { __midiSent: number[][] }).__midiSent);
  // a newly chosen output first gets all notes off, since what it shows is not known. then
  // twinkle starts on middle C in the right hand: note on, channel 1, at the guide's velocity
  expect(sent.slice(0, 3)).toEqual([
    [0xb0, 123, 0],
    [0xb1, 123, 0],
    [0x90, 60, 101],
  ]);
  for (const m of sent.slice(2)) expect([0x80, 0x90, 0x81, 0x91]).toContain(m[0]);
  await page.goto("/#/devices");
  const after = await page.evaluate(() => (window as unknown as { __midiSent: number[][] }).__midiSent);
  expect(after.slice(-2)).toEqual([
    [0xb0, 123, 0],
    [0xb1, 123, 0],
  ]);
});
