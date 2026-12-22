import { describe, expect, it } from "vitest";
import { readRoot, readSite } from "./lib/files.ts";
import { APP_URL } from "../src/site.config.ts";
import { cacheProblems, cachedForGood, headerRules, hostMatches } from "../src/lib/caching.ts";

const headers = readSite("public/_headers");
const csp = /Content-Security-Policy:\s*(.+)/.exec(headers)?.[1] ?? "";
const forGood = headerRules(headers).filter(cachedForGood).map((r) => r.path);

const directive = (name: string): string[] => (csp.split(";").map((d) => d.trim().split(/\s+/)).find((d) => d[0] === name) ?? []).slice(1);

describe("the hosting headers", () => {
  it("lets nothing load from another origin", () => {
    expect(directive("default-src")).toEqual(["'none'"]);
    for (const name of ["script-src", "style-src", "img-src", "font-src"]) expect(directive(name), name).toEqual(["'self'"]);
    expect(csp).not.toMatch(/https?:|\*|unsafe-inline|unsafe-eval|data:/);
  });
  it("forbids framing, forms and a base address", () => {
    expect(directive("frame-ancestors")).toEqual(["'none'"]);
    expect(directive("form-action")).toEqual(["'none'"]);
    expect(directive("base-uri")).toEqual(["'none'"]);
    expect(directive("connect-src")).toEqual(["'none'"]);
  });
  it("withholds the device permissions from the site", () => {
    for (const p of ["midi", "bluetooth", "serial", "usb", "camera", "microphone"]) expect(headers).toContain(`${p}=()`);
  });
  it("sends the other protective headers", () => {
    for (const h of ["Strict-Transport-Security", "X-Content-Type-Options: nosniff", "Referrer-Policy", "Cross-Origin-Opener-Policy"]) expect(headers).toContain(h);
  });
  it("caches for good only the folder the build names by content", () => {
    // the export writes its hashed files under _next/static and the inline scripts beside them
    expect(readSite("scripts/finish-export.ts")).toContain('INLINE_DIR = "_next/static/inline"');
    expect(forGood).toEqual(["/_next/static/*"]);
    expect(hostMatches(forGood[0] ?? "", "/_next/static/inline/0123456789abcdef0123.js")).toBe(true);
    expect(hostMatches(forGood[0] ?? "", "/index.html")).toBe(false);
    // the build itself fails when a file it writes there is cached under a name the next build can reuse
    expect(readSite("scripts/verify-dist.ts")).toMatch(/problems\.push\(\.\.\.cacheProblems\(/);
  });
  it("redirects /try to a route the Studio really has", () => {
    const m = /^\/try\s+(\S+)\s+302/m.exec(readSite("public/_redirects"));
    expect(m?.[1]).toBe(`${APP_URL}/#/try`);
    // the Studio routes on the address hash: "#/try" is the case "try" in its router
    expect(readRoot("studio/src/app/App.tsx")).toContain('case "try":');
  });
});

describe("the build's cache check", () => {
  const rules = ["/_next/static/*", "  Cache-Control: public, max-age=31536000, immutable", "", "/theme-init.js", "  Cache-Control: public, max-age=3600"].join("\n");
  const id = "qB8uPaCmACDJJugH5cdk3";
  // names as next build and scripts/finish-export.ts give them
  const good = [
    "/index.html",
    "/theme-init.js",
    "/_next/static/chunks/main-app-0123abcd4567ef89.js",
    "/_next/static/chunks/890.0123abcd4567ef89.js",
    "/_next/static/css/a5c2e2b208abff80.css",
    "/_next/static/inline/d32dc1d6540f11ed9d1d.js",
    "/_next/static/media/Font-Variable.0c7ea814.woff2",
    "/_next/static/chunks/1234567890123456.js",
    `/_next/static/${id}/_buildManifest.js`,
  ];
  const reused = (name: string): string => `${name}: cached for good under a name the next build can reuse`;

  it("passes an export whose long-cached files are named by their content or by the build", () => {
    expect(cacheProblems(rules, good, id)).toEqual([]);
  });
  it("fails a file cached for good under a name the next build can reuse", () => {
    for (const name of [
      "/_next/static/chunks/main.js",
      // a date, a time stamp and a word are not hashes, however many hex characters they hold
      "/_next/static/chunks/main-20261221.js",
      "/_next/static/chunks/main-20261221093000.js",
      "/_next/static/chunks/main-cafebabe.js",
      // a whole name needs 16 characters of hash
      "/_next/static/css/a5c2e2b2.css",
      "/_next/static/0ldBuildId1234567890/_buildManifest.js",
    ]) {
      expect(cacheProblems(rules, [...good, name], id), name).toEqual([reused(name)]);
    }
  });
  it("takes a max-age or s-maxage above a day as cached for good, as it does immutable", () => {
    const fonts = (control: string): string => `${rules}\n\n/fonts/*\n  Cache-Control: ${control}`;
    for (const control of ["public, max-age=31536000", "public, max-age=86401", "public, s-maxage=604800, max-age=60", "immutable"]) {
      expect(cacheProblems(fonts(control), [...good, "/fonts/plain.woff2"], id), control).toEqual([reused("/fonts/plain.woff2")]);
    }
    // a day itself is not more than a day. a max-age in another header is no cache rule
    expect(cacheProblems(fonts("public, max-age=86400"), [...good, "/fonts/plain.woff2"], id)).toEqual([]);
    const hsts = `${rules}\n\n/fonts/*\n  Strict-Transport-Security: max-age=31536000`;
    expect(cacheProblems(hsts, [...good, "/fonts/plain.woff2"], id)).toEqual([]);
  });
  it("fails a file under /_next/static/ that is not cached for good", () => {
    const short = rules.replace("max-age=31536000, immutable", "max-age=3600");
    expect(cacheProblems(short, good, id)).toContain("/_next/static/css/a5c2e2b208abff80.css: under /_next/static/ but not cached for good by public/_headers");
  });
  it("fails a rule that matches no file", () => {
    expect(cacheProblems(`${rules}\n\n/gone/*\n  Cache-Control: no-store`, good, id)).toEqual(["public/_headers: the rule for /gone/* matches no file in the site"]);
  });
  it("fails when the build's own id is not known", () => {
    expect(cacheProblems(rules, good, "")).toContain(".next/BUILD_ID: not found, so the build's own folder is not known: run the build first");
  });
});
