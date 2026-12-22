// importing a MIDI file, correcting the hands and the optional link to the player's own server
import AxeBuilder from "@axe-core/playwright";
import { expect, test, type Page } from "@playwright/test";
import { name, noteOff, noteOn, smf, track } from "../lib/smf";

// two named tracks, so the split is certain to be a guess from the names. the right hand has a low note that is really the left hand's
const FILE = Buffer.from(
  smf([
    track([name("Right hand"), noteOn(0, 0, 72), noteOff(240, 0, 72), noteOn(0, 0, 74), noteOff(240, 0, 74), noteOn(0, 0, 45), noteOff(240, 0, 45), noteOn(0, 0, 76), noteOff(240, 0, 76)]),
    track([name("Left hand"), noteOn(0, 1, 48), noteOff(480, 1, 48), noteOn(0, 1, 43), noteOff(480, 1, 43)]),
  ]),
);

async function open(page: Page, hash: string): Promise<void> {
  await page.goto(`/#${hash}`);
  await expect(page.locator("main h1")).toBeVisible();
}

async function importIt(page: Page): Promise<string> {
  await open(page, "/library");
  await page.getByTestId("import-input").setInputFiles({ name: "my_tune.mid", mimeType: "audio/midi", buffer: FILE });
  await expect(page.getByTestId("import-found")).toBeVisible();
  await page.getByRole("button", { name: "Add to my library" }).click();
  // the piece is written to IndexedDB before its page opens, which a busy machine can take a while over
  await expect(page.getByRole("heading", { name: "my tune", level: 1 })).toBeVisible({ timeout: 15_000 });
  return page.url();
}

test("a file is read in the browser, shown with its guess at the hands and added", async ({ page }) => {
  await open(page, "/library");
  await page.getByTestId("import-input").setInputFiles({ name: "my_tune.mid", mimeType: "audio/midi", buffer: FILE });
  const found = page.getByTestId("import-found");
  await expect(found).toContainText("Notes");
  await expect(found).toContainText("6");
  await expect(found).toContainText("The split into hands is a first guess");
  await expect(found).toContainText("Two tracks are named for a hand");
  // no request left the page for the file
  expect(await new AxeBuilder({ page }).analyze().then((r) => r.violations.map((v) => v.id))).toEqual([]);
  await page.getByRole("button", { name: "Add to my library" }).click();
  await expect(page.getByTestId("hand-editor")).toContainText("This is a guess made from the file, not a fact about the music");
  await expect(page.getByTestId("hand-editor")).toContainText("You have not corrected it");
  // it stays after a reload, in the library and as a piece
  await page.reload();
  await expect(page.getByTestId("hand-editor")).toBeVisible();
  await open(page, "/library");
  await expect(page.getByText("hands are a first guess")).toBeVisible();
});

test("a file that cannot be read gives a plain reason and adds nothing", async ({ page }) => {
  await open(page, "/library");
  await page.getByTestId("import-input").setInputFiles({ name: "notes.txt", mimeType: "text/plain", buffer: Buffer.from("this is not music at all, just words") });
  await expect(page.getByTestId("import-rejected")).toContainText("not a MIDI file");
  await page.getByTestId("import-input").setInputFiles({ name: "huge.mid", mimeType: "audio/midi", buffer: Buffer.alloc(1024 * 1024 + 10) });
  await expect(page.getByTestId("import-rejected")).toContainText("larger than the 1024 KiB limit");
  await expect(page.getByTestId("import-found")).toHaveCount(0);
});

test("hands can be corrected note by note and by a split point, undone and put back to the guess", async ({ page }) => {
  await importIt(page);
  const editor = page.getByTestId("hand-editor");
  // the guess follows the names: the low note in the right hand track is called right
  const lowRow = editor.locator("tr", { hasText: "A2" });
  await expect(lowRow).toContainText("Right");
  await lowRow.getByRole("button").click();
  await expect(lowRow).toContainText("Left (corrected)");
  await expect(editor).toContainText("You have corrected 1 note");
  await page.getByTestId("undo").click();
  await expect(lowRow).toContainText("Right");
  await expect(editor).toContainText("You have not corrected it");
  // a split point at middle C moves every note below it to the left hand
  await page.getByTestId("split-point").selectOption({ label: "C4" });
  await page.getByTestId("apply-split").click();
  await expect(editor).toContainText("You have corrected");
  await expect(lowRow).toContainText("Left");
  // the corrections are kept with the piece
  await page.reload();
  await expect(page.getByTestId("hand-editor").locator("tr", { hasText: "A2" })).toContainText("Left (corrected)");
  await page.getByTestId("reset-guess").click();
  await expect(page.getByTestId("hand-editor")).toContainText("You have not corrected it");
  expect(await new AxeBuilder({ page }).analyze().then((r) => r.violations.map((v) => `${v.id}: ${v.nodes[0]?.target.join(" ")}`))).toEqual([]);
});

test("an imported piece can be practised with each hand and scored", async ({ page }) => {
  const url = await importIt(page);
  const id = decodeURIComponent(new URL(url).hash.split("/")[2] ?? "");
  await open(page, `/practise/${id}?hand=right`);
  await expect(page.locator(".practice[data-engine=ready]")).toBeVisible({ timeout: 10_000 });
  await expect(page.getByTestId("next-line")).toContainText("right hand");
  await page.getByTestId("play").click();
  // right hand: C5, D5, A2 (guessed right), E5 are the notes of the right track. the computer keys cannot reach them, so
  // the on-screen keys are used
  for (const note of [72, 74, 45, 76]) {
    await page.locator(`.key[data-note='${note}']`).dispatchEvent("pointerdown", { pointerId: 1, button: 0, bubbles: true });
    await page.locator(`.key[data-note='${note}']`).dispatchEvent("pointerup", { pointerId: 1, button: 0, bubbles: true });
  }
  await expect(page.getByRole("heading", { name: "Summary" })).toBeVisible();
  await expect(page.locator(".facts")).toContainText("4 of 4");
  await open(page, `/practise/${id}?hand=left`);
  await expect(page.getByTestId("next-line")).toContainText("left hand");
});

test("nothing from a server shows until the Studio is linked to one", async ({ page }) => {
  await open(page, "/devices");
  await expect(page.getByTestId("pair")).toHaveCount(0);
  await importIt(page);
  await expect(page.getByTestId("server-piece")).toHaveCount(0);
  await open(page, "/settings/server");
  await expect(page.getByTestId("server-settings")).toContainText("works fully with no server");
  await page.getByTestId("server-address").fill("http://192.168.1.10:8000");
  await page.getByTestId("server-save").click();
  await expect(page.getByTestId("server-message")).toContainText("only works on this machine");
  await open(page, "/devices");
  await expect(page.getByTestId("pair")).toHaveCount(0);
});

// a fake of the server, to prove the Studio sends what the documents say. it is not a real server
async function fakeServer(page: Page): Promise<{ requests: { method: string; path: string; auth: string | null; body: string | null }[] }> {
  const requests: { method: string; path: string; auth: string | null; body: string | null }[] = [];
  const cors = { "access-control-allow-origin": "*", "access-control-allow-headers": "authorization, content-type", "access-control-allow-methods": "GET, POST, PUT, DELETE" };
  await page.route("https://own.test/**", async (route) => {
    const req = route.request();
    const url = new URL(req.url());
    if (req.method() === "OPTIONS") return route.fulfill({ status: 204, headers: cors });
    requests.push({ method: req.method(), path: url.pathname + url.search, auth: req.headers()["authorization"] ?? null, body: req.postData() });
    const json = (body: unknown, status = 200) => route.fulfill({ status, headers: { ...cors, "content-type": "application/json" }, body: JSON.stringify(body) });
    const song = (over = {}) => ({ id: "song-1", title: "my tune", import_state: "ready", note_count: 6, hands_method: "track_name", hands_edited: false, import_error: null, ...over });
    if (url.pathname === "/api/v1/auth/signin") return json({ token: "tok-123", expires_at: "2030-01-01T00:00:00Z", user: {} });
    if (url.pathname === "/health") return json({ status: "ok" });
    if (url.pathname === "/api/v1/devices/pair") return JSON.parse(req.postData() ?? "{}").code === "ABCDEFGH" ? json({ id: "dev-1", name: "Piano hub" }) : json({ detail: "bad code" }, 404);
    if (url.pathname === "/api/v1/songs" && req.method() === "POST") return json(song({ import_state: "queued" }), 202);
    if (url.pathname === "/api/v1/songs/song-1" && req.method() === "GET") return json(song());
    if (url.pathname === "/api/v1/songs/song-1/notes") {
      // the server's reading of the file: the same six notes in time order with its own split
      const notes = [[0, 72, "right"], [0, 48, "left"], [240, 74, "right"], [480, 45, "right"], [480, 43, "left"], [720, 76, "right"]].sort((a, b) => Number(a[0]) - Number(b[0]) || Number(a[1]) - Number(b[1]));
      return json({ items: notes.map((n, idx) => ({ idx, t_ms: n[0], dur_ms: 250, note: n[1], velocity: 90, hand: n[2] })), next_after: null });
    }
    if (url.pathname === "/api/v1/songs/song-1/hands") return json(song({ hands_edited: true }));
    if (url.pathname === "/api/v1/songs/song-1/hands/reset") return json(song());
    if (req.method() === "DELETE" || url.pathname.endsWith("signout-everywhere")) {
      if (url.pathname === "/api/v1/auth/account" && JSON.parse(req.postData() ?? "{}").password !== "right pw") return json({ detail: "wrong" }, 401);
      return route.fulfill({ status: 204, headers: cors });
    }
    if (url.pathname === "/api/v1/devices") return json([{ id: "dev-1", name: "Piano hub", firmware: null, hardware_rev: null, last_seen_at: null, paired_at: "2026-11-22T10:00:00Z" }]);
    if (url.pathname === "/api/v1/sessions") return json({ items: [{ id: "s1", started_at: "2026-11-01T10:00:00Z", song_id: "song-1", mode: "rhythm", summary: { duration_ms: 60000, notes_played: 40 }, accuracy: null, final_speed_ppm: null, score_state: "pending" }, { id: "s2", started_at: "2026-11-02T10:00:00Z", song_id: "song-1", mode: "rhythm", summary: { duration_ms: 60000, notes_played: 40 }, accuracy: 0.9, final_speed_ppm: 900000, score_state: "scored" }], next_cursor: null });
    return json({}, 404);
  });
  return { requests };
}

test("linked to a server: sign in, pair a hub, send a piece and its corrected hands, read sessions with honest score states", async ({ page }) => {
  const server = await fakeServer(page);
  await open(page, "/settings/server");
  await page.getByTestId("server-address").fill("https://own.test");
  await page.getByTestId("server-save").click();
  await expect(page.getByTestId("server-message")).toContainText("Nothing has been sent to it yet");
  expect(server.requests).toHaveLength(0);
  await page.getByLabel("Email").fill("me@example.net");
  await page.getByLabel("Password").fill("a long password");
  await page.getByRole("button", { name: "Sign in", exact: true }).click();
  await expect(page.getByTestId("server-message")).toContainText("Signed in");

  // pairing
  await open(page, "/devices");
  await page.getByTestId("pair-code").fill("zzzz zzzz");
  await page.getByTestId("pair-button").click();
  await expect(page.getByTestId("pair-message")).toContainText("wrong or has expired");
  await page.getByTestId("pair-code").fill("abcd-efgh");
  await page.getByTestId("pair-button").click();
  await expect(page.getByTestId("pair-message")).toContainText("Paired");
  const pair = server.requests.filter((r) => r.path === "/api/v1/devices/pair");
  expect(pair[1]).toMatchObject({ method: "POST", auth: "Bearer tok-123" });
  expect(JSON.parse(pair[1]?.body ?? "{}")).toEqual({ code: "ABCDEFGH" });

  // a piece and its hands
  await importIt(page);
  await page.getByTestId("rights-confirm").check();
  await page.getByRole("button", { name: "Send this piece to my server" }).click();
  await expect(page.getByTestId("server-piece-message")).toContainText("Sent");
  await page.getByRole("button", { name: "Check on the server" }).click();
  await expect(page.getByTestId("server-piece")).toContainText("The server has read the file");
  // the player moves the low note to the left hand, then sends the correction
  await page.getByTestId("hand-editor").locator("tr", { hasText: "A2" }).getByRole("button").click();
  await page.getByRole("button", { name: "Send my corrected hands" }).click();
  await expect(page.getByTestId("server-piece-message")).toContainText("Sent 1 change");
  const put = server.requests.find((r) => r.method === "PUT");
  expect(put?.path).toBe("/api/v1/songs/song-1/hands");
  expect(JSON.parse(put?.body ?? "{}")).toEqual({ changes: [{ idx: 4, hand: "left" }] });
  await page.getByRole("button", { name: /Put the server.s hands back/ }).click();
  await expect(page.getByTestId("server-piece-message")).toContainText("back to its first guess");
  // the click returns before the request lands, so the fake server's record is polled with a limit
  await expect.poll(() => server.requests.some((r) => r.method === "POST" && r.path === "/api/v1/songs/song-1/hands/reset"), { timeout: 5000 }).toBe(true);

  // sessions: a pending score shows no number
  await open(page, "/settings/server");
  await page.getByLabel("Email").waitFor({ state: "detached" });
  await page.getByRole("button", { name: "Read my sessions from the server" }).click();
  await expect(page.getByTestId("server-message")).toContainText("Read 2 sessions");
  await open(page, "/progress");
  await page.getByText("Show these sessions as a table").click();
  const table = page.getByTestId("server-progress").locator("table");
  await expect(table).toContainText("score pending");
  await expect(table).toContainText("90%");
  expect(await new AxeBuilder({ page }).analyze().then((r) => r.violations.map((v) => v.id))).toEqual([]);
});

test("taking data away: each action says what goes, asks first and can be cancelled", async ({ page }) => {
  const server = await fakeServer(page);
  await open(page, "/settings/server");
  await page.getByTestId("server-address").fill("https://own.test");
  await page.getByTestId("server-save").click();
  await page.getByLabel("Email").fill("me@example.net");
  await page.getByLabel("Password").fill("pw");
  await page.getByRole("button", { name: "Sign in", exact: true }).click();
  await expect(page.getByTestId("server-delete")).toContainText("may be a child");

  // a hub the owner did not expect can be removed from Devices
  await open(page, "/devices");
  await expect(page.getByTestId("hub-list")).toContainText("Claimed by your account");
  await page.getByRole("button", { name: "Remove Piano hub" }).click();
  await expect(page.getByText("deletes every practice session it stored")).toBeVisible();
  await page.getByRole("button", { name: "Cancel" }).click();
  expect(server.requests.some((r) => r.method === "DELETE")).toBe(false);
  await page.getByRole("button", { name: "Remove Piano hub" }).click();
  await page.getByRole("button", { name: "Yes, remove this hub" }).click();
  // the click returns before the request lands, so the fake server's record is polled with a limit
  await expect.poll(() => server.requests.some((r) => r.method === "DELETE" && r.path === "/api/v1/devices/dev-1"), { timeout: 5000 }).toBe(true);

  // one session
  await open(page, "/settings/server");
  await page.getByRole("button", { name: "Read my sessions from the server" }).click();
  await expect(page.getByTestId("server-message")).toContainText("Read 2 sessions");
  await open(page, "/progress");
  await page.getByText("Show these sessions as a table").click();
  await page.getByRole("button", { name: "Delete", exact: true }).last().click();
  await expect(page.getByText("This cannot be undone.")).toBeVisible();
  await page.getByRole("button", { name: "Yes, delete this session" }).click();
  // the click returns before the request lands, so the fake server's record is polled with a limit
  await expect.poll(() => server.requests.some((r) => r.method === "DELETE" && r.path === "/api/v1/sessions/s2"), { timeout: 5000 }).toBe(true);

  // the account: a wrong password deletes nothing, the right one does
  await open(page, "/settings/server");
  await page.getByTestId("delete-account").click();
  await expect(page.getByText("for good")).toBeVisible();
  await page.getByLabel("Your password").fill("wrong");
  await page.getByRole("button", { name: "Yes, delete my account" }).click();
  await expect(page.getByTestId("server-message")).toContainText("Nothing was deleted");
  await page.getByTestId("delete-account").click();
  await page.getByLabel("Your password").fill("right pw");
  await page.getByRole("button", { name: "Yes, delete my account" }).click();
  await expect(page.getByTestId("server-message")).toContainText("deleted from the server");
  const del = server.requests.filter((r) => r.path === "/api/v1/auth/account");
  expect(JSON.parse(del[1]?.body ?? "{}")).toEqual({ password: "right pw" });
  await expect(page.getByLabel("Email")).toBeVisible();
});

// the server's song as the fake answers for the piece these tests send
const SONG = { id: "song-1", title: "my tune", import_state: "queued", note_count: null, hands_method: null, hands_edited: false, import_error: null };
const READY = { ...SONG, import_state: "ready", note_count: 6 };
const CORS = { "access-control-allow-origin": "*", "access-control-allow-headers": "authorization, content-type", "access-control-allow-methods": "GET, POST, PUT, DELETE" };

// a fake of the server for sending a piece and the checks after it. each GET of the song takes the next answer from the
// list and the last one repeats. a held answer waits until the test lets it go, so the page can be left or changed while
// it is on its way. it answers at two addresses, so a test can link another server
interface Answer {
  status?: number;
  body?: Record<string, unknown>;
  headers?: Record<string, string>;
  held?: boolean;
}

interface SongServer {
  requests: { host: string; method: string; path: string; search: string }[];
  // held answers that have reached the fake and wait for the test
  waiting: () => number;
  release: () => void;
}

async function songServer(page: Page, answers: Answer[], upload: Answer = {}): Promise<SongServer> {
  const requests: SongServer["requests"] = [];
  let waiting = 0;
  let release: () => void = () => undefined;
  const held = new Promise<void>((resolve) => {
    release = () => resolve();
  });
  let gets = 0;
  await page.route(/^https:\/\/(own|other)\.test\//, async (route) => {
    const req = route.request();
    const url = new URL(req.url());
    if (req.method() === "OPTIONS") return route.fulfill({ status: 204, headers: CORS });
    requests.push({ host: url.host, method: req.method(), path: url.pathname, search: url.search });
    const answer = async (a: Answer, status: number, body: unknown): Promise<void> => {
      if (a.held) {
        waiting += 1;
        await held;
        waiting -= 1;
      }
      await route.fulfill({ status: a.status ?? status, headers: { ...CORS, ...a.headers, "content-type": "application/json" }, body: JSON.stringify(a.body ?? body) });
    };
    if (url.pathname === "/api/v1/auth/signin") return answer({}, 200, { token: "tok-123" });
    if (url.pathname === "/api/v1/songs" && req.method() === "POST") return answer(upload, 202, SONG);
    if (url.pathname === "/api/v1/songs/song-1" && req.method() === "GET") {
      gets += 1;
      return answer(answers[Math.min(gets - 1, answers.length - 1)] ?? {}, 200, { ...SONG, import_state: "running" });
    }
    if (url.pathname === "/api/v1/songs/song-1/hands/reset") return answer({}, 200, READY);
    return answer({}, 404, {});
  });
  return { requests, waiting: () => waiting, release: () => release() };
}

// what the page does, counted inside the page: each check on the song as it is asked and each answer once the page has
// read it to the end. a timer that fires asks at once, so once the clock has been moved on the count of checks is exact
async function watchPage(page: Page): Promise<{ checks: () => Promise<number>; answers: () => Promise<number> }> {
  await page.addInitScript(() => {
    const seen = { checks: 0, answers: 0 };
    (window as unknown as { __seen: typeof seen }).__seen = seen;
    const fetchFirst = window.fetch.bind(window);
    window.fetch = (input: RequestInfo | URL, init?: RequestInit): Promise<Response> => {
      const url = new URL(input instanceof Request ? input.url : String(input), location.href);
      if ((init?.method ?? "GET") === "GET" && url.pathname === "/api/v1/songs/song-1") seen.checks += 1;
      return fetchFirst(input, init);
    };
    // the Studio reads every answer as a stream. what it does with an answer, up to its next wait, follows the read that
    // finds the end with no other task in between, so a count read after that sees the page with that work done
    const read = ReadableStreamDefaultReader.prototype.read;
    ReadableStreamDefaultReader.prototype.read = function (this: ReadableStreamDefaultReader<unknown>) {
      return read.call(this).then((r) => {
        if (r.done) seen.answers += 1;
        return r;
      });
    } as typeof read;
  });
  const count = (key: "checks" | "answers") => () => page.evaluate((k) => (window as unknown as { __seen: Record<string, number> }).__seen[k] ?? 0, key);
  return { checks: count("checks"), answers: count("answers") };
}

// the page's clock starts here and runs by itself while the page loads, until a test stops it
const START = new Date("2026-12-01T09:00:00Z");

// stops the page's clock. from here a timer only fires when the test moves the clock on, so no step depends on how fast
// the machine is
const stopClock = (page: Page): Promise<void> => page.clock.pauseAt(new Date(START.getTime() + 60 * 60_000));

const HOUR = 60 * 60_000;

async function signInToFake(page: Page, base = "https://own.test"): Promise<void> {
  await open(page, "/settings/server");
  await page.getByTestId("server-address").fill(base);
  await page.getByTestId("server-save").click();
  await page.getByLabel("Email").fill("me@example.net");
  await page.getByLabel("Password").fill("a long password");
  await page.getByRole("button", { name: "Sign in", exact: true }).click();
  await expect(page.getByTestId("server-message")).toContainText("Signed in");
}

async function sendPiece(page: Page): Promise<void> {
  await page.getByTestId("rights-confirm").check();
  await page.getByRole("button", { name: "Send this piece to my server" }).click();
}

// signs in, adds the piece and stops the clock, ready for a send
async function readyToSend(page: Page): Promise<string> {
  await page.clock.install({ time: START });
  await signInToFake(page);
  const piece = await importIt(page);
  await stopClock(page);
  return piece;
}

const pieceId = (url: string): string => decodeURIComponent(new URL(url).hash.split("/")[2] ?? "");

// where the stored piece says it was sent, read from IndexedDB in the page. with drop, that field is taken out first, as
// a piece stored by an earlier Studio would be
async function sentTo(page: Page, id: string, drop = ""): Promise<{ serverId: unknown; serverBase: unknown }> {
  return page.evaluate(
    ([id, drop]) =>
      new Promise<{ serverId: unknown; serverBase: unknown }>((resolve, reject) => {
        const open = indexedDB.open("melophos");
        open.onerror = () => reject(open.error);
        open.onsuccess = () => {
          const tx = open.result.transaction("pieces", "readwrite");
          const pieces = tx.objectStore("pieces");
          const get = pieces.get(id);
          get.onsuccess = () => {
            const piece = { ...(get.result as Record<string, unknown>) };
            if (drop) {
              delete piece[drop];
              pieces.put(piece);
            }
            tx.oncomplete = () => {
              open.result.close();
              resolve({ serverId: piece["serverId"], serverBase: piece["serverBase"] });
            };
          };
          tx.onerror = () => reject(tx.error);
        };
      }),
    [id, drop] as const,
  );
}

test("sending a piece asks for the rights first, then shows how far the server has got without a button", async ({ page }) => {
  // the server's state moves on each time it is asked: half read with a progress figure, still reading, then read
  const server = await songServer(page, [{ body: { ...SONG, import_state: "running", progress: 0.5 } }, { body: { ...SONG, import_state: "running" } }, { body: READY }]);
  const seen = await watchPage(page);
  await page.clock.install({ time: START });
  await signInToFake(page);
  await importIt(page);

  // the notice is there and the button waits for the confirmation, saying in words what it waits for
  await expect(page.getByTestId("rights-notice")).toContainText("Only send music you have the right to use");
  const send = page.getByRole("button", { name: "Send this piece to my server" });
  await expect(send).toBeDisabled();
  await expect(send).toHaveAccessibleDescription('Tick "I have the right to use this music" to send.');
  // axe waits on the page's own timers, so it runs before the clock stops
  expect(await new AxeBuilder({ page }).options({ rules: { "target-size": { enabled: true } } }).analyze().then((r) => r.violations.map((v) => `${v.id}: ${v.nodes[0]?.target.join(" ")}`))).toEqual([]);
  await stopClock(page);
  await page.getByTestId("rights-confirm").check();
  await send.click();
  const message = page.getByTestId("server-piece-message");
  await expect(message).toContainText("Sent");
  expect(server.requests.find((r) => r.method === "POST" && r.path === "/api/v1/songs")?.search).toContain("rights_confirmed=true");

  // the first check comes a second after the send and each wait after that is twice the one before. the clock only
  // moves when the test moves it, so every wait is exact
  await page.clock.runFor(999);
  expect(await seen.checks()).toBe(0);
  await page.clock.runFor(1);
  expect(await seen.checks()).toBe(1);
  // progress in words as well as the bar
  await expect(page.getByTestId("server-piece-progress")).toContainText("About 50 per cent read.");
  await page.clock.runFor(1999);
  expect(await seen.checks()).toBe(1);
  await page.clock.runFor(1);
  expect(await seen.checks()).toBe(2);
  await expect(page.getByTestId("server-piece-progress")).toHaveCount(0);
  await page.clock.runFor(3999);
  expect(await seen.checks()).toBe(2);
  await page.clock.runFor(1);
  expect(await seen.checks()).toBe(3);
  // the end is said in the live region, in place of what was said before, with no button pressed
  await expect(message).toHaveAttribute("role", "status");
  await expect(message).toHaveText("The server has read the file.");
  await expect(page.getByText("Checking on the server by itself")).toHaveCount(0);
  // and it stops once the file is read
  await page.clock.runFor(HOUR);
  expect(await seen.checks()).toBe(3);
});

test("the end of the checks is said in the live region when the server could not read the file", async ({ page }) => {
  await songServer(page, [{ body: { ...SONG, import_state: "failed", import_error: "The file has no notes." } }]);
  const seen = await watchPage(page);
  await readyToSend(page);
  await sendPiece(page);
  const message = page.getByTestId("server-piece-message");
  await expect(message).toContainText("Sent");
  await page.clock.runFor(1000);
  expect(await seen.checks()).toBe(1);
  await expect(message).toHaveText("The server could not read the file. The file has no notes.");
  await expect(page.getByTestId("server-piece")).toContainText("This piece is on your server. The server could not read the file. The file has no notes.");
  await page.clock.runFor(HOUR);
  expect(await seen.checks()).toBe(1);
});

test("a hidden page does not ask the server and asks again at once when it is shown", async ({ page }) => {
  await songServer(page, [{}]);
  const seen = await watchPage(page);
  await page.addInitScript(() => {
    // the test decides whether the page counts as hidden
    let hidden = false;
    Object.defineProperty(document, "visibilityState", { get: () => (hidden ? "hidden" : "visible"), configurable: true });
    (window as unknown as { __setHidden: (h: boolean) => void }).__setHidden = (h) => {
      hidden = h;
      document.dispatchEvent(new Event("visibilitychange"));
    };
  });
  await readyToSend(page);
  await page.getByTestId("rights-confirm").check();
  await page.evaluate(() => (window as unknown as { __setHidden: (h: boolean) => void }).__setHidden(true));
  await page.getByRole("button", { name: "Send this piece to my server" }).click();
  await expect(page.getByTestId("server-piece-message")).toContainText("Sent");
  // an hour on the page's clock with the page hidden asks nothing
  await page.clock.runFor(HOUR);
  expect(await seen.checks()).toBe(0);
  // shown again, it asks at once, with no time passed
  await page.evaluate(() => (window as unknown as { __setHidden: (h: boolean) => void }).__setHidden(false));
  expect(await seen.checks()).toBe(1);
});

test("leaving the piece while the Studio checks on the server stops the checks", async ({ page }) => {
  await songServer(page, [{}]);
  const seen = await watchPage(page);
  await readyToSend(page);
  await sendPiece(page);
  await expect(page.getByTestId("server-piece-message")).toContainText("Sent");
  await page.clock.runFor(1000);
  expect(await seen.checks()).toBe(1);
  // the answer says the server is still reading, so the next check is set for 2 s later
  await expect(page.getByTestId("server-piece")).toContainText("The server is reading the file.");
  await open(page, "/library");
  await page.clock.runFor(HOUR);
  expect(await seen.checks()).toBe(1);
});

test("moving to another piece while the Studio checks starts that piece afresh and stops the checks", async ({ page }) => {
  await songServer(page, [{}]);
  const seen = await watchPage(page);
  await page.clock.install({ time: START });
  await signInToFake(page);
  const first = await importIt(page);
  const second = await importIt(page);
  await page.goto(first);
  await stopClock(page);
  await sendPiece(page);
  await expect(page.getByTestId("server-piece-message")).toContainText("Sent");
  await page.clock.runFor(1000);
  expect(await seen.checks()).toBe(1);
  await expect(page.getByTestId("server-piece")).toContainText("The server is reading the file.");
  await page.goto(second);
  await expect(page.getByRole("heading", { name: "my tune", level: 1 })).toBeVisible();
  // the second piece has not been sent: its box is not ticked, Send says in words why it is off and nothing is checked
  await expect(page.getByTestId("rights-confirm")).not.toBeChecked();
  const send = page.getByRole("button", { name: "Send this piece to my server" });
  await expect(send).toBeDisabled();
  await expect(send).toHaveAccessibleDescription('Tick "I have the right to use this music" to send.');
  await expect(page.getByTestId("server-piece-message")).toHaveText("");
  await page.clock.runFor(HOUR);
  expect(await seen.checks()).toBe(1);
});

test("leaving the piece while the upload is on its way starts no checks", async ({ page }) => {
  const server = await songServer(page, [{}], { held: true });
  const seen = await watchPage(page);
  const piece = await readyToSend(page);
  await sendPiece(page);
  await expect.poll(server.waiting).toBe(1);
  await open(page, "/library");
  server.release();
  // back on the piece, its panel says it is on the server once the upload's answer has been taken in. the Studio
  // stores the server's id and then, with no other task in between, would start the checks
  await page.goto(piece);
  await expect(page.getByTestId("server-piece")).toContainText("This piece is on your server");
  await page.clock.runFor(HOUR);
  expect(await seen.checks()).toBe(0);
});

test("leaving the piece while a check is on its way starts no more checks", async ({ page }) => {
  // the first check finds the file read, so the Studio stops by itself. the one asked for by hand is held back and
  // says the server is still reading, which would start the checks again a second after it lands
  const server = await songServer(page, [{ body: READY }, { held: true }]);
  const seen = await watchPage(page);
  await readyToSend(page);
  await sendPiece(page);
  const message = page.getByTestId("server-piece-message");
  await expect(message).toContainText("Sent");
  await page.clock.runFor(1000);
  await expect(message).toHaveText("The server has read the file.");
  await page.getByRole("button", { name: "Check on the server" }).click();
  await expect.poll(server.waiting).toBe(1);
  await open(page, "/library");
  const answers = await seen.answers();
  server.release();
  await expect.poll(seen.answers).toBeGreaterThan(answers);
  await page.clock.runFor(HOUR);
  expect(await seen.checks()).toBe(2);
});

test("a failed check says why until a check works, then a refusal stops the checks in words", async ({ page }) => {
  await songServer(page, [
    // busy, asking for 3 s where the Studio's own wait would be 2 s. the header is exposed to the page as a server must
    { status: 503, body: { detail: "the server is busy, try again in a moment" }, headers: { "retry-after": "3", "access-control-expose-headers": "retry-after" } },
    {},
    { status: 401, body: { detail: "sign in again" } },
  ]);
  const seen = await watchPage(page);
  await readyToSend(page);
  await sendPiece(page);
  const message = page.getByTestId("server-piece-message");
  await expect(message).toContainText("Sent");
  await page.clock.runFor(1000);
  await expect(message).toContainText("The last check did not work. The server is busy, try again in a moment.");
  // the server's 3 s, not the Studio's own 2 s
  await page.clock.runFor(2999);
  expect(await seen.checks()).toBe(1);
  await page.clock.runFor(1);
  expect(await seen.checks()).toBe(2);
  await expect(page.getByTestId("server-piece")).toContainText("The server is reading the file.");
  // the check that worked cleared the failure itself: the clock has not moved since, so nothing else could have
  await expect(message).not.toContainText("did not work");
  await page.clock.runFor(4000);
  expect(await seen.checks()).toBe(3);
  await expect(message).toContainText("The Studio has stopped checking on this piece. The server wants you to sign in again.");
  await expect(page.getByText("Checking on the server by itself")).toHaveCount(0);
  await page.clock.runFor(HOUR);
  expect(await seen.checks()).toBe(3);
});

test("a busy answer whose wait the page is not allowed to read is asked again after the Studio's own wait", async ({ page }) => {
  // Retry-After asks for 30 s, but without Access-Control-Expose-Headers the browser hides it from the page
  await songServer(page, [{ status: 503, body: { detail: "busy" }, headers: { "retry-after": "30" } }, {}]);
  const seen = await watchPage(page);
  await readyToSend(page);
  await sendPiece(page);
  const message = page.getByTestId("server-piece-message");
  await expect(message).toContainText("Sent");
  await page.clock.runFor(1000);
  await expect(message).toContainText("The last check did not work. The server is busy, try again in a moment. It said: busy");
  await page.clock.runFor(1999);
  expect(await seen.checks()).toBe(1);
  await page.clock.runFor(1);
  expect(await seen.checks()).toBe(2);
});

test("a failed check by hand gives way to the end once the checks find the file read", async ({ page }) => {
  // the check by hand finds the server busy. the automatic check after it finds the file read
  await songServer(page, [{ status: 503, body: { detail: "busy" } }, { body: READY }]);
  const seen = await watchPage(page);
  await readyToSend(page);
  await sendPiece(page);
  const message = page.getByTestId("server-piece-message");
  await expect(message).toContainText("Sent");
  await page.getByRole("button", { name: "Check on the server" }).click();
  await expect(message).toHaveText("The server is busy, try again in a moment. It said: busy");
  await page.clock.runFor(1000);
  expect(await seen.checks()).toBe(2);
  await expect(message).toHaveText("The server has read the file.");
});

test("a check by hand that finds the file read stops the automatic checks, so what comes after stays on screen", async ({ page }) => {
  await songServer(page, [{ body: READY }]);
  const seen = await watchPage(page);
  await readyToSend(page);
  await sendPiece(page);
  const message = page.getByTestId("server-piece-message");
  await expect(message).toContainText("Sent");
  await page.getByRole("button", { name: "Check on the server" }).click();
  await expect(message).toHaveText("The server has read the file.");
  await page.getByRole("button", { name: /Put the server.s hands back/ }).click();
  await expect(message).toContainText("back to its first guess");
  // the automatic check was due a second after the send. none comes, so the words stay
  await page.clock.runFor(HOUR);
  expect(await seen.checks()).toBe(1);
  await expect(message).toContainText("back to its first guess");
});

test("a piece sent to one server counts as not sent once another is linked and the new one is asked nothing about it", async ({ page }) => {
  // the server has read the file by the time it answers the upload, so no checks follow a send
  const server = await songServer(page, [{ body: READY }], { body: READY });
  await signInToFake(page);
  const piece = await importIt(page);
  await sendPiece(page);
  const message = page.getByTestId("server-piece-message");
  await expect(message).toContainText("Sent");
  await signInToFake(page, "https://other.test");
  await page.goto(piece);
  const panel = page.getByTestId("server-piece");
  await expect(page.getByTestId("server-piece-elsewhere")).toHaveText("This piece was sent to a different server (https://own.test). It has not been sent to the one linked now.");
  await expect(panel.getByRole("button", { name: "Check on the server" })).toHaveCount(0);
  await expect(page.getByTestId("rights-confirm")).not.toBeChecked();
  expect(await new AxeBuilder({ page }).analyze().then((r) => r.violations.map((v) => `${v.id}: ${v.nodes[0]?.target.join(" ")}`))).toEqual([]);
  // the new server is asked nothing about the piece, so it never hears the old server's id
  expect(server.requests.filter((r) => r.host === "other.test" && r.path.startsWith("/api/v1/songs"))).toEqual([]);
  // sent again, it belongs to the new server
  await sendPiece(page);
  await expect(message).toContainText("Sent");
  await expect(panel).toContainText("This piece is on your server");
  await expect(page.getByTestId("server-piece-elsewhere")).toHaveCount(0);
  expect(server.requests.filter((r) => r.method === "POST" && r.path === "/api/v1/songs").map((r) => r.host)).toEqual(["own.test", "other.test"]);
  expect(await sentTo(page, pieceId(piece))).toEqual({ serverId: "song-1", serverBase: "https://other.test" });
});

test("a piece sent before the Studio kept the server's address counts as on the server linked now and is tied to it at the first check", async ({ page }) => {
  await songServer(page, [{ body: READY }], { body: READY });
  await signInToFake(page);
  const piece = await importIt(page);
  await sendPiece(page);
  await expect(page.getByTestId("server-piece-message")).toContainText("Sent");
  // stored as an earlier Studio stored it: the server's id with no address. the reload reads it back and forgets the
  // sign-in, which is kept in the page only
  expect(await sentTo(page, pieceId(piece), "serverBase")).toEqual({ serverId: "song-1", serverBase: undefined });
  await page.reload();
  await signInToFake(page);
  await page.goto(piece);
  await expect(page.getByTestId("server-piece")).toContainText("This piece is on your server.");
  await page.getByRole("button", { name: "Check on the server" }).click();
  await expect(page.getByTestId("server-piece-message")).toHaveText("The server has read the file.");
  await expect.poll(() => sentTo(page, pieceId(piece))).toEqual({ serverId: "song-1", serverBase: "https://own.test" });
});

test("a correction made while the piece is on its way to the server is kept once the server has it", async ({ page }) => {
  const server = await songServer(page, [{ body: READY }], { body: READY, held: true });
  await signInToFake(page);
  const piece = await importIt(page);
  await sendPiece(page);
  await expect.poll(server.waiting).toBe(1);
  // the player moves the low note to the left hand while the upload is held
  const editor = page.getByTestId("hand-editor");
  await editor.locator("tr", { hasText: "A2" }).getByRole("button").click();
  await expect(editor).toContainText("You have corrected 1 note");
  server.release();
  await expect(page.getByTestId("server-piece-message")).toContainText("Sent");
  // both stay with the piece: the correction and where it was sent
  await page.reload();
  await expect(page.getByTestId("hand-editor").locator("tr", { hasText: "A2" })).toContainText("Left (corrected)");
  await expect(page.getByTestId("hand-editor")).toContainText("You have corrected 1 note");
  expect(await sentTo(page, pieceId(piece))).toEqual({ serverId: "song-1", serverBase: "https://own.test" });
});

test("a hub name the server refuses is explained in words that are read out each time and the name is not repeated", async ({ page }) => {
  await fakeServer(page);
  // the server refuses a name with a control character with a 422 whose detail is a list
  await page.route("https://own.test/api/v1/devices/pair", (route) => {
    const cors = { "access-control-allow-origin": "*", "access-control-allow-headers": "authorization, content-type" };
    if (route.request().method() === "OPTIONS") return route.fulfill({ status: 204, headers: cors });
    const detail = [{ type: "value_error", loc: ["body", "name"], msg: "Value error, the name holds a control character", input: "Piano\thub" }];
    return route.fulfill({ status: 422, headers: { ...cors, "content-type": "application/json" }, body: JSON.stringify({ detail }) });
  });
  await open(page, "/settings/server");
  await page.getByTestId("server-address").fill("https://own.test");
  await page.getByTestId("server-save").click();
  await page.getByLabel("Email").fill("me@example.net");
  await page.getByLabel("Password").fill("a long password");
  await page.getByRole("button", { name: "Sign in", exact: true }).click();
  await expect(page.getByTestId("server-message")).toContainText("Signed in");
  await open(page, "/devices");
  const message = page.getByTestId("pair-message");
  await expect(message).toHaveAttribute("role", "status");
  // every text the live region is given, in order
  await message.evaluate((el) => {
    const w = window as unknown as { said: string[] };
    w.said = [];
    new MutationObserver(() => {
      if (el.textContent) w.said.push(el.textContent);
    }).observe(el, { childList: true, characterData: true, subtree: true });
  });
  await page.getByTestId("pair-code").fill("abcd-efgh");
  await page.getByLabel("Name for the hub (optional)").fill("Piano\thub");
  const sentence = "The hub name holds a character the server does not accept, such as a tab or another invisible character. Type the name again.";
  await page.getByTestId("pair-button").click();
  await expect(message).toHaveText(sentence);
  await page.getByTestId("pair-button").click();
  await expect.poll(() => page.evaluate(() => (window as unknown as { said: string[] }).said)).toEqual([sentence, sentence]);
  // the name is never read back, since the character in it may not show
  expect(await message.textContent()).not.toContain("Piano");
});

test("the Pair button keeps focus while the request runs and after the hub is paired", async ({ page }) => {
  await fakeServer(page);
  // the pairing answer waits until the test lets it through
  let release: () => void = () => undefined;
  const answered = new Promise<void>((r) => (release = r));
  let pairs = 0;
  await page.route("https://own.test/api/v1/devices/pair", async (route) => {
    const cors = { "access-control-allow-origin": "*", "access-control-allow-headers": "authorization, content-type" };
    if (route.request().method() === "OPTIONS") return route.fulfill({ status: 204, headers: cors });
    pairs += 1;
    await answered;
    return route.fulfill({ status: 200, headers: { ...cors, "content-type": "application/json" }, body: JSON.stringify({ id: "dev-1", name: "Piano hub" }) });
  });
  await open(page, "/settings/server");
  await page.getByTestId("server-address").fill("https://own.test");
  await page.getByTestId("server-save").click();
  await page.getByLabel("Email").fill("me@example.net");
  await page.getByLabel("Password").fill("a long password");
  await page.getByRole("button", { name: "Sign in", exact: true }).click();
  await expect(page.getByTestId("server-message")).toContainText("Signed in");
  await open(page, "/devices");
  const button = page.getByTestId("pair-button");
  // too short a code: the button says it cannot be used yet but stays reachable and answers in words
  await expect(button).toHaveAttribute("aria-disabled", "true");
  await button.focus();
  await page.keyboard.press("Enter");
  await expect(page.getByTestId("pair-message")).toHaveText("Type the code the hub is showing. It has 8 characters.");
  await page.getByTestId("pair-code").fill("abcd-efgh");
  await button.focus();
  await page.keyboard.press("Enter");
  await expect(button).toHaveAttribute("aria-disabled", "true");
  await expect(button).toBeFocused();
  // a second press while the first is on its way sends nothing more
  await page.keyboard.press("Enter");
  release();
  await expect(page.getByTestId("pair-message")).toContainText("Paired");
  await expect(button).toBeFocused();
  expect(pairs).toBe(1);
});
