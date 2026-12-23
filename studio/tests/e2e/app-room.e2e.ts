// a room between two browsers on this machine. each browser is its own context with its own storage, as two people would
// be. the server's room route is stood in for by a small relay in this test that speaks the messages and close codes of
// server/app/routers/rooms.py, so the signalling never leaves the test. the notes then go straight from one browser to the other
// over loopback. two networks, STUN and TURN are not covered here.
import AxeBuilder from "@axe-core/playwright";
import { expect, test, type BrowserContext, type Page, type WebSocketRoute } from "@playwright/test";

const AXE_TAGS = ["wcag2a", "wcag2aa", "wcag21a", "wcag21aa", "wcag22aa", "best-practice"];

// chromium hides local addresses behind mdns names, which a test machine may not resolve. the real addresses are used here
test.use({ launchOptions: { args: ["--disable-features=WebRtcHideLocalIpsWithMdns"] } });

const ROOM = "Tq3vX9bLmR2kW8yZp4NcHA";
const JOIN = `mpr_${"Zk3-_q".repeat(7)}w`;
const ACCOUNT = "mpa_tok-123";

// the stand-in for the server's room route: a hello first with the account token or the join token, then joined and
// peer messages, offer, answer, candidate and bye passed on with from, a second teacher or student closed with 4009 and
// the student closed with 1001 when the teacher leaves
function relay() {
  const people = new Map<string, WebSocketRoute>();
  const seen: string[] = [];
  const hellos: string[] = [];
  const handler = (ws: WebSocketRoute): void => {
    const url = new URL(ws.url());
    seen.push(`${url.protocol}//${url.host}${url.pathname}`);
    if (url.pathname !== `/api/v1/rooms/${ROOM}/ws`) return void ws.close({ code: 4004, reason: "no such room" });
    let role: string | null = null;
    const other = () => people.get(role === "teacher" ? "student" : "teacher");
    ws.onMessage((m) => {
      const body = JSON.parse(String(m)) as { type?: string; token?: string };
      if (role === null) {
        hellos.push(`${body.type} ${body.token}`);
        const as = body.type === "hello" && body.token === ACCOUNT ? "teacher" : body.type === "hello" && body.token === JOIN ? "student" : null;
        if (!as) return void ws.close({ code: 1008, reason: "that token does not open this room" });
        if (people.has(as)) return void ws.close({ code: 4009, reason: `the ${as} is already in this room` });
        role = as;
        people.set(as, ws);
        ws.send(JSON.stringify({ type: "joined", role, peer: other() !== undefined, ice_servers: [] }));
        other()?.send(JSON.stringify({ type: "peer", present: true }));
        return;
      }
      if (!["offer", "answer", "candidate", "bye"].includes(String(body.type))) return void ws.close({ code: 1008, reason: "only offer, answer, candidate and bye are relayed" });
      other()?.send(JSON.stringify({ ...body, from: role }));
    });
    ws.onClose(() => {
      if (role === null || people.get(role) !== ws) return;
      people.delete(role);
      const them = other();
      them?.send(JSON.stringify({ type: "peer", present: false }));
      if (role === "teacher") void them?.close({ code: 1001, reason: "the teacher left" });
    });
  };
  // a message to one seat as the other browser could send it, passed on with from like the server does
  const relayTo = (role: string, body: object): void => void people.get(role)?.send(JSON.stringify({ ...body, from: role === "student" ? "teacher" : "student" }));
  return { handler, seen, hellos, relayTo };
}

const cors = { "access-control-allow-origin": "*", "access-control-allow-headers": "authorization, content-type", "access-control-allow-methods": "GET, POST, PUT, DELETE" };

// the stand-in for the server's HTTP side: sign in and make a room, which needs the account's token. every call is kept
async function person(context: BrowserContext, outside: string[], room: ReturnType<typeof relay>, calls: string[] = [], createStatus = 201): Promise<Page> {
  const appOrigin = new URL(test.info().project.use.baseURL ?? "http://127.0.0.1:5182").origin;
  // every request either browser makes. anything not to the app itself or the saved server is recorded and refused
  await context.route("**/*", (route) => {
    const req = route.request();
    const url = new URL(req.url());
    if (url.origin === appOrigin || url.protocol === "data:" || url.protocol === "blob:") return route.continue();
    if (url.origin === "https://own.test") {
      if (req.method() === "OPTIONS") return route.fulfill({ status: 204, headers: cors });
      calls.push(`${req.method()} ${url.pathname} ${req.headers()["authorization"] ?? "no token"}`);
      const json = (body: unknown, status = 200) => route.fulfill({ status, headers: { ...cors, "content-type": "application/json" }, body: JSON.stringify(body) });
      if (url.pathname === "/api/v1/auth/signin") return json({ token: ACCOUNT });
      if (url.pathname === "/api/v1/rooms" && req.method() === "POST")
        return createStatus === 201 ? json({ room_id: ROOM, join_token: JOIN, join_expires_in: 1800, idle_expires_in: 600, socket_path: `/api/v1/rooms/${ROOM}/ws`, ice_servers: [] }, 201) : json({ detail: "no" }, createStatus);
      return json({ detail: "Not Found" }, 404);
    }
    outside.push(req.url());
    return route.abort();
  });
  await context.routeWebSocket(/.*/, (ws) => {
    const url = new URL(ws.url());
    if (url.host === "own.test" && url.pathname.startsWith("/api/v1/rooms/")) return room.handler(ws);
    outside.push(ws.url());
    void ws.close();
  });
  const page = await context.newPage();
  await page.goto("/#/settings/server");
  await page.getByTestId("server-address").fill("https://own.test");
  await page.getByTestId("server-save").click();
  await expect(page.getByTestId("server-message")).toContainText("Nothing has been sent to it yet");
  return page;
}

async function signIn(page: Page): Promise<void> {
  await page.getByLabel("Email").fill("teacher@example.net");
  await page.getByLabel("Password").fill("a long password");
  await page.getByRole("button", { name: "Sign in", exact: true }).click();
  await expect(page.getByTestId("server-message")).toContainText("Signed in");
}

test("two people in a room: one presses a key and it lights on the other's rail, with the round trip shown", async ({ browser }) => {
  const outside: string[] = [];
  const room = relay();
  const teacherContext = await browser.newContext();
  const studentContext = await browser.newContext();
  const teacherCalls: string[] = [];
  const studentCalls: string[] = [];
  const teacher = await person(teacherContext, outside, room, teacherCalls);
  const student = await person(studentContext, outside, room, studentCalls);

  // the teacher signs in and the server makes the room. the link is built from the id and join token it returns, with the
  // token after the # so no request ever carries it
  await signIn(teacher);
  await teacher.goto("/#/room");
  await teacher.getByTestId("room-make").click();
  await expect(teacher.getByTestId("room-link")).toHaveValue(new RegExp(`/#/room/${ROOM}/${JOIN}$`));
  const link = await teacher.getByTestId("room-link").inputValue();
  expect(new URL(link).pathname + new URL(link).search).toBe("/");
  // the settings page also reads the account's usage after sign-in. the room itself is one call with the token
  expect(teacherCalls.filter((c) => c.includes("/rooms"))).toEqual([`POST /api/v1/rooms Bearer ${ACCOUNT}`]);
  // making a room and showing its link opens no socket
  expect(room.seen).toEqual([]);
  expect(await new AxeBuilder({ page: teacher }).withTags(AXE_TAGS).options({ rules: { "color-contrast-enhanced": { enabled: true }, "target-size": { enabled: true } } }).analyze().then((r) => r.violations.map((v) => `${v.id}: ${v.nodes[0]?.target.join(" ")}`))).toEqual([]);

  await teacher.getByTestId("room-join").click();
  await expect(teacher.getByTestId("room-state")).toHaveAttribute("data-state", "waiting");
  await student.goto(`/${new URL(link).hash}`);
  await student.getByTestId("room-join").click();
  await expect(student.getByTestId("room-state")).toHaveAttribute("data-state", "connected", { timeout: 15_000 });
  await expect(teacher.getByTestId("room-state")).toHaveAttribute("data-state", "connected");
  expect(room.seen).toEqual([`wss://own.test/api/v1/rooms/${ROOM}/ws`, `wss://own.test/api/v1/rooms/${ROOM}/ws`]);
  // the teacher says hello with the sign-in and the student with the join token from the link
  expect(room.hellos).toEqual([`hello ${ACCOUNT}`, `hello ${JOIN}`]);

  // the teacher holds middle C on the screen. it lights on the student's rail as the right hand with a disc
  const key = teacher.locator('.key[data-note="60"]');
  await key.scrollIntoViewIfNeeded();
  const box = (await key.boundingBox())!;
  await teacher.mouse.move(box.x + box.width / 2, box.y + box.height - 10);
  await teacher.mouse.down();
  const light = student.locator('.light[data-note="60"]');
  await expect(light).toHaveAttribute("data-cue", "remote");
  await expect(light).toHaveAttribute("data-hand", "right");
  await expect(student.getByTestId("room-last")).toHaveText("The other person played C4.");
  await expect(student.getByTestId("room-last")).toHaveAttribute("aria-live", "polite");
  await expect(student.locator('.key[data-note="60"]')).toHaveAttribute("aria-label", /played by the other person, right hand/);
  // the join token left the address once Join was pressed. the room id stays
  expect(new URL(student.url()).hash).toBe(`#/room/${ROOM}`);
  await teacher.mouse.up();
  await expect(light).toHaveAttribute("data-cue", "none");

  // a low note from the student lights on the teacher's rail as the left hand
  const low = student.locator('.key[data-note="48"]');
  await low.scrollIntoViewIfNeeded();
  const lowBox = (await low.boundingBox())!;
  await student.mouse.move(lowBox.x + lowBox.width / 2, lowBox.y + lowBox.height - 10);
  await student.mouse.down();
  await expect(teacher.locator('.light[data-note="48"]')).toHaveAttribute("data-hand", "left");
  await expect(teacher.locator('.light[data-note="48"]')).toHaveAttribute("data-cue", "remote");

  // the round trip is measured with pings on the same channel and shown in words with its percentiles
  await expect(teacher.getByTestId("room-latency")).toContainText(/Round trip over \d+ pings?: median \d+ ms, 95th percentile \d+ ms/, { timeout: 10_000 });

  // the student leaves while still holding the key: the teacher's light from the student goes out and the teacher waits again
  await student.keyboard.press("Tab");
  await student.getByTestId("room-leave").focus();
  await student.keyboard.press("Enter");
  await expect(student.getByTestId("room-state")).toHaveAttribute("data-state", "closed");
  await expect(teacher.locator('.light[data-note="48"]')).toHaveAttribute("data-cue", "none");
  await expect(teacher.getByTestId("room-state")).toHaveAttribute("data-state", "waiting");

  // the student joined with the link and the saved address alone: no sign-in and no call but the socket
  expect(studentCalls).toEqual([]);
  expect(outside, "requests to anything but the app and the saved server").toEqual([]);
  await teacherContext.close();
  await studentContext.close();
});

test("a join that failed lets go of its seat, so joining again is not refused as full", async ({ browser }) => {
  const outside: string[] = [];
  const room = relay();
  const teacherContext = await browser.newContext();
  const studentContext = await browser.newContext();
  const teacher = await person(teacherContext, outside, room);
  const student = await person(studentContext, outside, room);
  await signIn(teacher);
  await teacher.goto("/#/room");
  await teacher.getByTestId("room-make").click();
  const link = await teacher.getByTestId("room-link").inputValue();
  await teacher.getByTestId("room-join").click();
  await expect(teacher.getByTestId("room-state")).toHaveAttribute("data-state", "waiting");
  // the teacher leaves before the student comes, so the student waits alone
  await teacher.getByTestId("room-leave").click();

  await student.goto(`/${new URL(link).hash}`);
  await student.getByTestId("room-join").click();
  await expect(student.getByTestId("room-state")).toHaveAttribute("data-state", "waiting");
  // an offer the browser cannot read fails the join
  room.relayTo("student", { type: "offer", sdp: "not an sdp" });
  await expect(student.getByTestId("room-state")).toHaveAttribute("data-state", "failed");
  await expect(student.getByTestId("room-state")).toContainText("could not agree how to connect");
  // joining again finds the seat free
  await student.getByTestId("room-join").click();
  await expect(student.getByTestId("room-state")).toHaveAttribute("data-state", "waiting");
  await expect(student.getByTestId("room-state")).not.toContainText("already");
  expect(outside).toEqual([]);
  await teacherContext.close();
  await studentContext.close();
});

test("a quick double press on Join holds one seat, so the second press is not refused as full", async ({ context }) => {
  const outside: string[] = [];
  const room = relay();
  const student = await person(context, outside, room);
  await student.goto(`/#/room/${ROOM}/${JOIN}`);
  // two presses in one task, before the page has drawn the Leave button in place of Join, so both reach join()
  await student.getByTestId("room-join").evaluate((button: HTMLElement) => {
    button.click();
    button.click();
  });
  await expect(student.getByTestId("room-state")).toHaveAttribute("data-state", "waiting");
  // both presses asked for a socket. the first was let go before the second said hello, so only one hello reached the room
  expect(room.seen).toHaveLength(2);
  expect(room.hellos).toEqual([`hello ${JOIN}`]);
  await expect(student.getByTestId("room-state")).not.toContainText("already");
  expect(outside).toEqual([]);
});

test("the skip link moves focus to the content and leaves the page where it is", async ({ page }) => {
  for (const hash of ["#/", "#/room", "#/settings/server"]) {
    // the app moves focus to the main region on each view, so the link is focused directly here
    await page.goto(`/${hash}`);
    await page.locator(".skip-link").focus();
    await expect(page.locator(".skip-link")).toBeFocused();
    await page.keyboard.press("Enter");
    await expect(page.locator("main#main")).toBeFocused();
    expect(new URL(page.url()).hash).toBe(hash);
    await expect(page.getByRole("heading", { name: "That page is not here" })).toHaveCount(0);
  }
});

test("a room link with no server saved says what to do and sends nothing", async ({ page, context }) => {
  const sockets: string[] = [];
  await context.routeWebSocket(/.*/, (ws) => {
    sockets.push(ws.url());
    void ws.close();
  });
  await page.goto(`/#/room/${ROOM}/${JOIN}`);
  await expect(page.getByTestId("room")).toContainText("both people need the same server address saved");
  await expect(page.getByTestId("room-join")).toHaveCount(0);
  await page.goto("/#/room/not-a-room");
  await expect(page.getByRole("alert")).toContainText("That room link is not complete");
  // a link without its join token cannot open the room
  await page.goto(`/#/room/${ROOM}`);
  await expect(page.getByRole("alert")).toContainText("That room link is not complete");
  expect(sockets).toEqual([]);
});

for (const [status, words] of [
  [404, "Your server does not have rooms yet. It needs a newer version of the MELOPHOS server."],
  [409, "Your account already has as many rooms open as your server allows. Leave one and try again."],
  [429, "Your server says too many rooms have been made this hour. Try again later."],
  [503, "Your server has as many rooms open as it allows. Try again later."],
  [401, "Your server wants you to sign in again before it makes a room."],
] as const) {
  test(`making a room says so in words when the server answers ${status}`, async ({ context }) => {
    const outside: string[] = [];
    const room = relay();
    const p = await person(context, outside, room, [], status);
    await signIn(p);
    await p.goto("/#/room");
    await p.getByTestId("room-make").click();
    await expect(p.getByTestId("room-make-failed")).toHaveText(words);
    expect(p.url()).toMatch(/#\/room$/);
    expect(room.seen).toEqual([]);
    expect(outside).toEqual([]);
  });
}

test("making a room needs a sign-in and says so before anything is sent", async ({ context }) => {
  const outside: string[] = [];
  const calls: string[] = [];
  const p = await person(context, outside, relay(), calls);
  await p.goto("/#/room");
  await expect(p.getByText("Making a room needs you to be signed in")).toBeVisible();
  await expect(p.getByTestId("room-make")).toHaveCount(0);
  expect(calls).toEqual([]);
});

test("at 320 px, the narrowest supported width, every black key on the room's keyboard takes a press 44 px wide", async ({ page, context }) => {
  await context.routeWebSocket(/.*/, (ws) => void ws.close());
  await page.setViewportSize({ width: 320, height: 800 });
  await page.goto(`/#/room/${ROOM}/${JOIN}`);
  const blacks = page.locator(".kb-svg .key-black");
  await expect(blacks.first()).toBeAttached();
  const count = await blacks.count();
  expect(count).toBeGreaterThan(0);
  const short: string[] = [];
  for (let i = 0; i < count; i++) {
    const key = blacks.nth(i);
    await key.scrollIntoViewIfNeeded();
    // a press anywhere on the hit area plays the key: points 21 px either side of its centre must reach it (hit testing snaps to whole pixels)
    const found = await key.evaluate((group) => {
      const hit = group.querySelector(".hit") ?? group;
      const r = hit.getBoundingClientRect();
      const y = r.top + r.height / 2;
      const centre = r.left + r.width / 2;
      const reach = [-21, 0, 21].map((dx) => document.elementFromPoint(centre + dx, y)?.closest(".key") === group);
      return { note: group.getAttribute("data-note"), width: r.width, reach };
    });
    if (found.width < 43.5 || found.reach.includes(false)) short.push(`${found.note}: ${found.width.toFixed(1)} px, reached ${found.reach.join(" ")}`);
  }
  expect(short).toEqual([]);
  // a white key between two black keys keeps a target of its own below them, at least 44 px each way
  const d = page.locator(".kb-svg .key-white[data-note='62']");
  await d.scrollIntoViewIfNeeded();
  const below = await d.evaluate((group) => {
    const body = group.querySelector(".body")!.getBoundingClientRect();
    const black = document.querySelector(".kb-svg .key-black[data-note='61'] .hit")!.getBoundingClientRect();
    const x = body.left + body.width / 2;
    const y = (black.bottom + body.bottom) / 2;
    return { width: body.width, height: body.bottom - black.bottom, reached: document.elementFromPoint(x, y)?.closest(".key") === group };
  });
  expect(below.width).toBeGreaterThanOrEqual(43.5);
  expect(below.height).toBeGreaterThanOrEqual(43.5);
  expect(below.reached).toBe(true);
});
