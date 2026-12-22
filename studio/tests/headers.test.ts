// the headers file the build writes for the host. the site sends the same transport and opener rules
// (site/public/_headers), so the Studio is held to them here
import { describe, expect, it } from "vitest";
import { headersFile } from "../scripts/csp.ts";

function block(file: string, path: string): Record<string, string> {
  const lines = file.split("\n");
  const start = lines.indexOf(path);
  const out: Record<string, string> = {};
  for (const line of lines.slice(start + 1)) {
    if (!line.startsWith("  ")) break;
    const at = line.indexOf(":");
    out[line.slice(0, at).trim()] = line.slice(at + 1).trim();
  }
  return out;
}

describe("the headers file", () => {
  const file = headersFile();

  it("sends strict transport security and an opener policy on every page", () => {
    const all = block(file, "/*");
    expect(all["Strict-Transport-Security"]).toBe("max-age=31536000; includeSubDomains");
    expect(all["Cross-Origin-Opener-Policy"]).toBe("same-origin");
    expect(all["X-Content-Type-Options"]).toBe("nosniff");
  });

  it("gives the worker its own policy and no wider scope than its own folder, which is already the root", () => {
    const sw = block(file, "/sw.js");
    expect(sw["Content-Security-Policy"]).toMatch(/^default-src 'none'/);
    expect(sw["Cache-Control"]).toBe("no-cache");
    expect(sw).not.toHaveProperty("Service-Worker-Allowed");
  });
});
