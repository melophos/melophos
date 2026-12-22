// the installer page in a real browser: its exact policy, where it fetches from and the dialogs ESP Web Tools draws, from a
// port picker closed without a choice to the dashboard, the logs view and the erase question. a fake Web Serial stands in
// for the board and no test goes as far as flashing
import { expect, test as base, type Page } from "@playwright/test";
import { createHash } from "node:crypto";
import { readFile } from "node:fs/promises";
import { createServer } from "node:http";
import type { AddressInfo } from "node:net";
import { fileURLToPath } from "node:url";

// the policy in index.html word for word, so a looser one cannot pass unseen. The hashes allow three inline styles of
// ESP Web Tools and nothing else inline: vendor/esp-web-tools-10.5.2/README.md says which and how to find new ones
const POLICY = "default-src 'none'; script-src 'self'; style-src 'self' 'sha256-jLz4m+bQtRRNYT1KB+4CQl0MJ8YH9uvYCYIZTXRQYXM='; style-src-attr 'unsafe-hashes' 'sha256-w68cv7ZL7DW/1c2v0g4i6aPlMi0iRw663JuMxEmNmU4=' 'sha256-2PZQPqAcY6IE7H879XiZ2Hm3cBUNVB41T1m3kjNvN6E='; connect-src 'self'; img-src 'self'; base-uri 'none'; form-action 'none'; object-src 'none'";

const INSTALLER = fileURLToPath(new URL("../", import.meta.url));
const TYPES: Record<string, string> = { html: "text/html; charset=utf-8", css: "text/css; charset=utf-8", js: "text/javascript; charset=utf-8" };
const parts = (env: string, bootloader: number) =>
  ([["bootloader", bootloader], ["partitions", 0x8000], ["boot_app0", 0xe000], ["firmware", 0x10000]] as const).map(([name, offset]) => ({ path: `${env}-${name}.bin`, offset }));
// the shape make_manifest.py writes. the images are never asked for
const MANIFEST = {
  name: "MELOPHOS hub",
  version: "0.1.0",
  new_install_prompt_erase: true,
  builds: [
    { chipFamily: "ESP32-S3", parts: parts("esp32-s3-release", 0x0) },
    { chipFamily: "ESP32", parts: parts("esp32-bringup-release", 0x1000) },
  ],
};

const test = base.extend<{ site: string }>({
  // the folder as a host serves it: the page, its stylesheet, the vendored library and a manifest. anything else is a 404
  site: async ({}, use) => {
    const server = createServer(async (req, res) => {
      const path = new URL(req.url ?? "/", "http://host").pathname;
      if (path === "/manifest.json") {
        res.writeHead(200, { "content-type": "application/json" }).end(JSON.stringify(MANIFEST));
        return;
      }
      const file = path === "/" ? "index.html" : path.slice(1);
      const served = /^(index\.html|style\.css|vendor\/esp-web-tools-[0-9.]+\/[A-Za-z0-9_-]+\.js)$/.test(file);
      const body = served ? await readFile(INSTALLER + file).catch(() => null) : null;
      if (body === null) {
        res.writeHead(404).end();
        return;
      }
      res.writeHead(200, { "content-type": TYPES[file.slice(file.lastIndexOf(".") + 1)] ?? "application/octet-stream" }).end(body);
    });
    await new Promise<void>((done) => server.listen(0, "127.0.0.1", done));
    await use(`http://127.0.0.1:${(server.address() as AddressInfo).port}`);
    server.closeAllConnections();
    await new Promise<void>((done) => server.close(() => done()));
  },
});

// "none": the port picker is closed without a choice. "port": one port that never answers Improv and prints a line each time
// it is read, as a board running firmware without Improv does
async function fakeSerial(page: Page, mode: "none" | "port"): Promise<void> {
  await page.addInitScript((mode) => {
    const line = new TextEncoder().encode("MELOPHOS hub 0.1.0 started\r\n");
    let open = false;
    let readable: ReadableStream<Uint8Array> | null = null;
    let writable: WritableStream<Uint8Array> | null = null;
    // as with a real port, a stream that was cancelled is replaced by a new one the next time it is asked for
    const port = {
      get readable() {
        if (open && readable === null) readable = new ReadableStream<Uint8Array>({ start: (c) => c.enqueue(line), cancel: () => void (readable = null) });
        return open ? readable : null;
      },
      get writable() {
        if (open && writable === null) writable = new WritableStream<Uint8Array>({ abort: () => void (writable = null) });
        return open ? writable : null;
      },
      open: async () => void (open = true),
      close: async () => void ((open = false), (readable = null), (writable = null)),
      getInfo: () => ({ usbVendorId: 0x303a, usbProductId: 0x1001 }),
      setSignals: async () => undefined,
      getSignals: async () => ({ clearToSend: false, dataCarrierDetect: false, dataSetReady: false, ringIndicator: false }),
      forget: async () => undefined,
      addEventListener: () => undefined,
      removeEventListener: () => undefined,
    };
    const serial = {
      requestPort: () => (mode === "none" ? Promise.reject(new DOMException("No port selected by the user.", "NotFoundError")) : Promise.resolve(port)),
      getPorts: () => Promise.resolve(mode === "none" ? [] : [port]),
      addEventListener: () => undefined,
      removeEventListener: () => undefined,
    };
    Object.defineProperty(Navigator.prototype, "serial", { get: () => serial, configurable: true });
  }, mode);
}

// records every request and every policy report, from the document and from the console. the returned check fails on a
// report or on a request to another origin
async function watch(page: Page, origin: string): Promise<() => Promise<void>> {
  const requests: string[] = [];
  const errors: string[] = [];
  page.on("request", (r) => void requests.push(r.url()));
  page.on("console", (m) => void (m.text().includes("Content Security Policy") && errors.push(m.text())));
  await page.addInitScript(() => {
    const seen: string[] = [];
    Object.defineProperty(window, "__reports", { value: seen });
    // the event is composed, so a report from inside a dialog's shadow root reaches the document
    document.addEventListener("securitypolicyviolation", (e) => void seen.push(`${e.effectiveDirective} ${e.blockedURI} ${e.sourceFile}:${e.lineNumber}:${e.columnNumber} ${e.sample}`), true);
  });
  return async () => {
    // the dialogs animate in over half a second. anything they break is reported by then
    await page.waitForTimeout(750);
    expect(await page.evaluate(() => (window as unknown as { __reports: string[] }).__reports), "policy reports").toEqual([]);
    expect(errors, "policy errors in the console").toEqual([]);
    expect(requests.length).toBeGreaterThan(2);
    expect(requests.filter((u) => new URL(u).origin !== origin), "requests to another origin").toEqual([]);
  };
}

const sha256 = (text: string) => createHash("sha256").update(text, "utf8").digest("base64");

// the WCAG contrast ratio of two computed rgb() colours
function contrast(a: string, b: string): number {
  const luminance = (colour: string) => {
    const [r, g, bl] = (colour.match(/[\d.]+/g) ?? []).slice(0, 3).map((v) => {
      const s = Number(v) / 255;
      return s <= 0.04045 ? s / 12.92 : ((s + 0.055) / 1.055) ** 2.4;
    });
    return 0.2126 * (r ?? 0) + 0.7152 * (g ?? 0) + 0.0722 * (bl ?? 0);
  };
  const [hi, lo] = [luminance(a), luminance(b)].sort((x, y) => y - x);
  return ((hi ?? 0) + 0.05) / ((lo ?? 0) + 0.05);
}

// the colour the dialog is drawn on, read from the dialog itself
const surface = (page: Page, host: string) =>
  page.locator(host).evaluate((el) => {
    const dialog = el.shadowRoot!.querySelector("ew-dialog")!;
    // Material's dialog paints its surface on the container's ::before. the container itself is transparent
    return getComputedStyle(dialog.shadowRoot!.querySelector(".container")!, "::before").backgroundColor;
  });

async function openDashboard(page: Page, site: string) {
  await fakeSerial(page, "port");
  const check = await watch(page, site);
  await page.goto(`${site}/`);
  await expect(page.locator('meta[http-equiv="Content-Security-Policy"]')).toHaveAttribute("content", POLICY);
  await page.getByRole("button", { name: "Install firmware" }).click();
  const dialog = page.locator("ewt-install-dialog");
  // the fake board never answers Improv, so after its 1.5 s wait the dialog offers to install or to show the logs
  await expect(dialog.getByText("Logs & Console")).toBeVisible({ timeout: 10_000 });
  await expect(dialog.getByText("Install MELOPHOS hub")).toBeVisible();
  return { dialog, check };
}

test("a port picker closed without a choice shows the help and breaks nothing in the policy", async ({ page, site }) => {
  await fakeSerial(page, "none");
  const check = await watch(page, site);
  await page.goto(`${site}/`);
  await expect(page.locator('meta[http-equiv="Content-Security-Policy"]')).toHaveAttribute("content", POLICY);
  await page.getByRole("button", { name: "Install firmware" }).click();
  const dialog = page.locator("ewt-no-port-picked-dialog");
  await expect(dialog.getByText("No port selected")).toBeVisible();
  await check();
  // the icons in this dialog carry style attributes. the policy allows each by its hash and nothing else inline
  const attributes = await dialog.evaluate((el) => [...el.shadowRoot!.querySelectorAll("[style]")].map((e) => e.getAttribute("style")!));
  for (const a of new Set(attributes)) expect(POLICY, `style="${a}"`).toContain(`'sha256-${sha256(a)}'`);
  const link = dialog.getByRole("link").first();
  const colour = await link.evaluate((el) => getComputedStyle(el).color);
  const ratio = contrast(colour, await surface(page, "ewt-no-port-picked-dialog"));
  console.log(`no-port dialog links: ${colour} at ${ratio.toFixed(2)}:1`);
  expect(colour, "links in the page's blue").toBe("rgb(11, 61, 145)");
  expect(ratio).toBeGreaterThanOrEqual(4.5);
});

test("the dashboard and the logs view load from this origin only and break nothing in the policy", async ({ page, site }) => {
  const { dialog, check } = await openDashboard(page, site);
  await dialog.getByText("Logs & Console").click();
  const logs = dialog.locator("ewt-console");
  await expect(logs).toContainText("MELOPHOS hub 0.1.0 started");
  // the console's style block applies only because the policy names its hash
  const block = await logs.evaluate((el) => el.shadowRoot!.querySelector("style")!.textContent!);
  expect(POLICY, "the console's style block").toContain(`'sha256-${sha256(block)}'`);
  await expect(logs).toHaveCSS("background-color", "rgb(28, 28, 28)");
  // the buttons take the page's blue
  const back = dialog.locator("ew-text-button", { hasText: "Back" });
  const colour = await back.evaluate((el) => getComputedStyle(el.shadowRoot!.querySelector("button")!).color);
  const ratio = contrast(colour, await surface(page, "ewt-install-dialog"));
  console.log(`logs view buttons: ${colour} at ${ratio.toFixed(2)}:1`);
  expect(colour).toBe("rgb(11, 61, 145)");
  expect(ratio).toBeGreaterThanOrEqual(4.5);
  // the library loaded, so the message for one that did not is gone for good
  await expect(page.locator(".not-loaded")).toHaveCSS("display", "none");
  await check();
});

test("the erase question warns in a red that reads on the dialog and breaks nothing in the policy", async ({ page, site }) => {
  const { dialog, check } = await openDashboard(page, site);
  await dialog.getByText("Install MELOPHOS hub").click();
  // the manifest asks before erasing, so saved profiles stay unless the box is ticked
  await expect(dialog.getByText("Do you want to erase the device")).toBeVisible();
  const box = dialog.locator("ew-checkbox.danger");
  await box.click();
  await expect.poll(() => box.evaluate((el) => (el as HTMLInputElement).checked)).toBe(true);
  const red = await box.evaluate((el) => getComputedStyle(el.shadowRoot!.querySelector(".background")!).backgroundColor);
  const ratio = contrast(red, await surface(page, "ewt-install-dialog"));
  console.log(`erase box when ticked: ${red} at ${ratio.toFixed(2)}:1`);
  expect(red).toBe("rgb(179, 38, 30)");
  expect(ratio).toBeGreaterThanOrEqual(4.5);
  await check();
});

test("a page whose library did not load says so once and shows no button", async ({ page, site }) => {
  await page.route("**/install-button.js", (route) => route.abort());
  await page.goto(`${site}/`);
  await expect(page.locator(".not-loaded")).toBeVisible({ timeout: 6_000 });
  await expect(page.getByRole("button", { name: "Install firmware" })).toBeHidden();
  await expect(page.getByText("This browser cannot install firmware")).toBeHidden();
  await expect(page.getByText("This page must be opened over https")).toBeHidden();
});
