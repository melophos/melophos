import { mkdtempSync, rmSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { randomBytes } from "node:crypto";
import { afterEach, describe, expect, it } from "vitest";
import { checkBudgets, gzipKb, readmeFigure } from "../scripts/check-budget";

const dirs: string[] = [];
function assets(files: Record<string, Uint8Array>): string {
  const dir = mkdtempSync(join(tmpdir(), "budget-"));
  dirs.push(dir);
  for (const [name, bytes] of Object.entries(files)) writeFileSync(join(dir, name), bytes);
  return dir;
}
afterEach(() => {
  for (const d of dirs.splice(0)) rmSync(d, { recursive: true, force: true });
});

// random bytes barely compress, so their gzip size is close to their own size
const noise = (kb: number): Uint8Array => randomBytes(kb * 1000);

describe("the size budgets", () => {
  it("pass when both files are under their limits", () => {
    expect(checkBudgets(assets({ "index-a1.js": noise(140), "melophos_core_wasm_bg-b2.wasm": noise(40) }))).toEqual([]);
  });

  it("fail a first script over 150 kB gzip and name it", () => {
    const problems = checkBudgets(assets({ "index-a1.js": noise(151), "melophos_core_wasm_bg-b2.wasm": noise(40) }));
    expect(problems).toHaveLength(1);
    expect(problems[0]).toMatch(/index chunk.*over the 150 kB budget \(index-a1\.js\)/);
  });

  it("fail an engine module over 100 kB gzip", () => {
    expect(checkBudgets(assets({ "index-a1.js": noise(10), "melophos_core_wasm_bg-b2.wasm": noise(101) }))[0]).toMatch(/WebAssembly module.*over the 100 kB budget/);
  });

  it("fail when a budgeted file is missing or matched twice, so a renamed chunk cannot slip past", () => {
    expect(checkBudgets(assets({ "melophos_core_wasm_bg-b2.wasm": noise(1) }))[0]).toMatch(/found 0/);
    expect(checkBudgets(assets({ "index-a1.js": noise(1), "index-c3.js": noise(1), "melophos_core_wasm_bg-b2.wasm": noise(1) }))[0]).toMatch(/found 2/);
  });

  it("do not count other chunks or source maps", () => {
    expect(checkBudgets(assets({ "index-a1.js": noise(10), "index-a1.js.map": noise(400), "Progress-z9.js": noise(400), "melophos_core_wasm_bg-b2.wasm": noise(1) }))).toEqual([]);
  });

  it("measure in thousands of bytes, as the build prints", () => {
    expect(gzipKb(new Uint8Array(0))).toBeCloseTo(0.02, 2);
  });
});

describe("the README's measured figures", () => {
  const table = (index: string, wasm: string): string =>
    `| Budget | Limit | Measured here |\n| --- | --- | --- |\n| Shell and practice route script: the index chunk | 150 kB gzip | ${index} |\n| WebAssembly module (\`melophos_core_wasm_bg\`) | 100 kB gzip | ${wasm} |\n`;
  // the bytes are random, so the figures are read back from the files themselves
  const measured = (): { dir: string; index: number; wasm: number } => {
    const index = noise(20);
    const wasm = noise(5);
    return { dir: assets({ "index-a1.js": index, "melophos_core_wasm_bg-b2.wasm": wasm }), index: gzipKb(index), wasm: gzipKb(wasm) };
  };

  it("reads the figure in the last cell of a budget's row", () => {
    expect(readmeFigure(table("144.3 kB", "39.05 kB"), "| Shell and practice route script")).toBe(144.3);
    expect(readmeFigure(table("144.3 kB", "39.05 kB"), "| WebAssembly module")).toBe(39.05);
    expect(readmeFigure("no table here", "| WebAssembly module")).toBeNull();
  });

  it("pass when each figure is within 0.1 kB of the build", () => {
    const m = measured();
    const problems = checkBudgets(m.dir, undefined, table(`${(m.index + 0.09).toFixed(2)} kB`, `${(m.wasm - 0.09).toFixed(2)} kB`));
    expect(problems).toEqual([]);
  });

  it("fail a figure further off than that and name the budget", () => {
    const m = measured();
    const problems = checkBudgets(m.dir, undefined, table(`${(m.index - 0.2).toFixed(2)} kB`, `${m.wasm.toFixed(2)} kB`));
    expect(problems).toHaveLength(1);
    expect(problems[0]).toMatch(/index chunk.*the README says/);
  });

  it("fail when the README has no figure for a budget", () => {
    const m = measured();
    expect(checkBudgets(m.dir, undefined, table("soon", `${m.wasm.toFixed(2)} kB`))[0]).toMatch(/no measured figure/);
  });
});
