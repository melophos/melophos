// guide notes to a MIDI output, driven in a real browser against a fake Web MIDI put in place before the page loads.
// every message an output is sent is kept in localStorage, so what a page sent while it was being left can be read by the
// next page. no real port or device is ever opened
import AxeBuilder from "@axe-core/playwright";
import { expect, test, type Page } from "@playwright/test";

const AXE_TAGS = ["wcag2a", "wcag2aa", "wcag21a", "wcag21aa", "wcag22aa", "best-practice"];
// GUIDE_VELOCITY in src/midi-connection.ts: the velocity every guide note on goes out with
const GUIDE = 101;

async function axe(page: Page): Promise<string> {
  const r = await new AxeBuilder({ page }).withTags(AXE_TAGS).options({ rules: { "color-contrast-enhanced": { enabled: true }, "target-size": { enabled: true } } }).analyze();
  return r.violations.map((v) => `${v.id}: ${v.help} (${v.nodes.length}, first: ${v.nodes[0]?.target.join(" ")})`).join("\n");
}

interface Sent {
  to: string;
  bytes: number[];
}

interface FakeOptions {
  outputs: { id: string; name: string }[];
  // each message sent to an output comes straight back on the input, stamped a millisecond later, as a loopback port does
  loopback?: boolean;
}

async function fakeMidi(page: Page, options: FakeOptions): Promise<void> {
  await page.addInitScript((o: FakeOptions) => {
    const log = (entry: Sent): void => {
      try {
        const all = JSON.parse(localStorage.getItem("__guideSent") ?? "[]") as Sent[];
        all.push(entry);
        localStorage.setItem("__guideSent", JSON.stringify(all));
      } catch {
        // a page with no storage of its own, such as about:blank
      }
    };
    const asked: unknown[][] = [];
    (window as unknown as { __midiAsked: unknown[][] }).__midiAsked = asked;
    const input = { id: "in-1", name: o.loopback ? "IAC Driver Bus 1" : "Keys", state: "connected", onmidimessage: null as ((e: { data: Uint8Array; timeStamp: number }) => void) | null };
    const outputs = new Map(
      o.outputs.map((p) => [
        p.id,
        {
          id: p.id,
          name: p.name,
          state: "connected",
          send: (bytes: number[]) => {
            log({ to: p.id, bytes: [...bytes] });
            // the browser stamps a message when it arrives, which can be well before the page gets to handle it
            const arrived = performance.now() + 1;
            if (o.loopback) setTimeout(() => input.onmidimessage?.({ data: new Uint8Array(bytes), timeStamp: arrived }), 1);
          },
        },
      ]),
    );
    const access = { inputs: new Map([["in-1", input]]), outputs, onstatechange: null };
    Object.defineProperty(navigator, "requestMIDIAccess", {
      value: (...args: unknown[]) => {
        asked.push(args);
        return Promise.resolve(access);
      },
      configurable: true,
    });
  }, options);
}

const sent = (page: Page): Promise<Sent[]> => page.evaluate(() => JSON.parse(localStorage.getItem("__guideSent") ?? "[]") as Sent[]);

async function chooseOutput(page: Page, label: string): Promise<void> {
  await page.goto("/#/devices");
  await page.getByRole("button", { name: "Connect a keyboard" }).click();
  await page.getByTestId("midi-output").selectOption({ label });
}

test("asks for MIDI with no options so never for system exclusive, then explains the output in words", async ({ page }) => {
  await fakeMidi(page, { outputs: [{ id: "hub-1", name: "MELOPHOS hub" }] });
  await chooseOutput(page, "MELOPHOS hub");
  expect(await page.evaluate(() => (window as unknown as { __midiAsked: unknown[][] }).__midiAsked)).toEqual([[]]);
  const panel = page.getByTestId("guide-output");
  await expect(panel).toContainText("all in the same colour whichever hand they are for");
  await expect(panel).toContainText("A piano or synth chosen here plays the guide notes out loud.");
  // pairing in plain steps: the serial port freed first, then the Mac and Windows ways to connect over Bluetooth MIDI
  await expect(page.getByTestId("guide-pairing").locator("li")).toHaveText([
    "Connect the hub to this computer with its USB cable. The Studio cannot send the two commands below. A serial terminal cannot open the hub's port while the Studio has it open, so first press Disconnect under Instrument profiles on a hub.",
    "From a serial terminal at 115200 baud, send ble pair to the hub. It then waits two minutes for a computer.",
    "On a Mac, open Audio MIDI Setup, choose Window, then Show MIDI Studio, press the Bluetooth button and connect the hub. On Windows, pair the hub in Settings under Bluetooth and devices.",
    "Send ble accept to the hub before the two minutes are up.",
  ]);
  expect(await axe(page)).toBe("");
});

test("leaving the page mid-piece puts the guide lights out", async ({ page }) => {
  await fakeMidi(page, { outputs: [{ id: "hub-1", name: "MELOPHOS hub" }] });
  await chooseOutput(page, "MELOPHOS hub");
  await page.goto("/#/practise/twinkle");
  // twinkle starts on middle C in the right hand
  await expect.poll(() => sent(page)).toContainEqual({ to: "hub-1", bytes: [0x90, 60, GUIDE] });
  // a real navigation away, which is what closing the tab or following a link does: the page gets pagehide and nothing else
  await page.goto("about:blank");
  await page.goto("/#/");
  const after = await sent(page);
  expect(after.slice(-3)).toEqual([
    { to: "hub-1", bytes: [0x80, 60, 0] },
    { to: "hub-1", bytes: [0xb0, 123, 0] },
    { to: "hub-1", bytes: [0xb1, 123, 0] },
  ]);
});

test("a loopback output does not play the piece by itself", async ({ page }) => {
  await fakeMidi(page, { outputs: [{ id: "iac-out", name: "IAC Driver Bus 1" }], loopback: true });
  await chooseOutput(page, "IAC Driver Bus 1");
  await page.goto("/#/practise/c-major-scale");
  await expect(page.locator("main h1")).toBeVisible();
  await page.getByTestId("play").click();
  const key = page.locator(".key[data-note='60']");
  await key.dispatchEvent("pointerdown", { pointerId: 1, button: 0, bubbles: true });
  await key.dispatchEvent("pointerup", { pointerId: 1, button: 0, bubbles: true });
  // the guide moves on to D and the loopback sends it straight back. every note of the scale differs from the one before,
  // so without the echo check that copy would count and the scale would play itself to the end
  await expect.poll(() => sent(page)).toContainEqual({ to: "iac-out", bytes: [0x90, 62, GUIDE] });
  await page.waitForTimeout(500);
  await expect(page.locator(".statusline")).toContainText("1 of 15 notes done");
  expect((await sent(page)).filter((m) => m.bytes[0] === 0x90)).toHaveLength(2);
});

test("two outputs with the same name are both offered and only the chosen one gets the notes", async ({ page }) => {
  await fakeMidi(page, {
    outputs: [
      { id: "hub-a", name: "MELOPHOS hub" },
      { id: "hub-b", name: "MELOPHOS hub" },
    ],
  });
  await page.goto("/#/devices");
  await page.getByRole("button", { name: "Connect a keyboard" }).click();
  const select = page.getByTestId("midi-output");
  await expect(select.locator("option")).toHaveText(["Nowhere", "MELOPHOS hub (1)", "MELOPHOS hub (2)"]);
  await select.selectOption({ label: "MELOPHOS hub (2)" });
  expect(await axe(page)).toBe("");
  // the choice is kept by the output's id, so it is still the second hub after a reload
  await page.reload();
  await page.getByRole("button", { name: "Connect a keyboard" }).click();
  await expect(page.getByTestId("midi-output")).toHaveValue("hub-b");
  await page.goto("/#/practise/twinkle");
  await expect.poll(() => sent(page)).toContainEqual({ to: "hub-b", bytes: [0x90, 60, GUIDE] });
  expect((await sent(page)).filter((m) => m.to === "hub-a")).toEqual([]);
});

test("an output whose id is too long to save gets the notes for this visit only and the panel says so", async ({ page }) => {
  const long = `port-${"x".repeat(130)}`;
  await fakeMidi(page, { outputs: [{ id: long, name: "Long id hub" }] });
  await chooseOutput(page, "Long id hub");
  const said = "This output's id is too long for the Studio to save, so it gets the guide notes only until you close or reload this page.";
  await expect(page.getByTestId("midi-output-visit")).toHaveText(said);
  await expect(page.getByTestId("midi-output")).toHaveAccessibleDescription(said);
  expect(await axe(page)).toBe("");
  await page.goto("/#/practise/twinkle");
  await expect.poll(() => sent(page)).toContainEqual({ to: long, bytes: [0x90, 60, GUIDE] });
  // nothing was saved, so after a reload no output is chosen
  await page.reload();
  await page.goto("/#/devices");
  await page.getByRole("button", { name: "Connect a keyboard" }).click();
  await expect(page.getByTestId("midi-output")).toHaveValue("");
  await expect(page.getByTestId("midi-output-visit")).toHaveCount(0);
});
