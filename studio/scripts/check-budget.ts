// the two size budgets in the README, checked on the files `npm run build` wrote: the bytes a browser downloads, gzipped at
// zlib's default level. vite's own printed figure for the same file can read a little higher, by about 1 percent
// (145.38 against 143.82 kB for the first script in December 2026), so the README's measured column comes from here
// and is checked against it
import { readdirSync, readFileSync } from "node:fs";
import { join } from "node:path";
import { gzipSync } from "node:zlib";

interface Budget {
  readonly name: string;
  readonly pattern: RegExp;
  readonly limitKb: number;
  // the start of the budget's row in the README table, whose last cell is the figure measured here
  readonly row: string;
}

export const BUDGETS: readonly Budget[] = [
  { name: "shell and practice route script (index chunk)", pattern: /^index-[\w-]+\.js$/, limitKb: 150, row: "| Shell and practice route script" },
  { name: "WebAssembly module", pattern: /^melophos_core_wasm_bg-[\w-]+\.wasm$/, limitKb: 100, row: "| WebAssembly module" },
];

// kB as thousands of bytes, the unit vite prints
export const gzipKb = (bytes: Uint8Array): number => gzipSync(bytes).length / 1000;

// the README's figure holds while the build moves by a few bytes (the commit it embeds changes with every build) and
// fails once the file has really grown or shrunk. gzip itself differs by machine: the zlib in CI's Linux runner and
// the one on a Mac give the same files up to 0.6 kB apart, so the README carries CI's figure with 1 kB either side
const README_SLACK_KB = 1;

// the figure in the last cell of the budget's README row. null when the row or its figure is missing
export function readmeFigure(readme: string, row: string): number | null {
  const line = readme.split("\n").find((l) => l.startsWith(row));
  const m = line?.match(/\| ([\d.]+) kB \|\s*$/);
  return m ? Number(m[1]) : null;
}

export function checkBudgets(assets: string, files: readonly string[] = readdirSync(assets), readme?: string): string[] {
  const problems: string[] = [];
  for (const b of BUDGETS) {
    const found = files.filter((f) => b.pattern.test(f));
    // exactly one file per budget, so a renamed chunk cannot slip past by matching nothing
    if (found.length !== 1) {
      problems.push(`${b.name}: expected one file in ${assets}, found ${found.length}`);
      continue;
    }
    const kb = gzipKb(readFileSync(join(assets, found[0]!)));
    if (kb > b.limitKb) problems.push(`${b.name}: ${kb.toFixed(2)} kB gzip, over the ${b.limitKb} kB budget (${found[0]})`);
    else console.log(`${b.name}: ${kb.toFixed(2)} kB gzip of ${b.limitKb} kB`);
    if (readme === undefined) continue;
    const written = readmeFigure(readme, b.row);
    if (written === null) problems.push(`${b.name}: the README's budget table has no measured figure for it`);
    else if (Math.abs(written - kb) > README_SLACK_KB) problems.push(`${b.name}: the README says ${written} kB but the build gives ${kb.toFixed(2)} kB`);
  }
  return problems;
}

if (import.meta.url === `file://${process.argv[1]}`) {
  const readme = readFileSync(join(import.meta.dirname, "..", "README.md"), "utf8");
  const problems = checkBudgets(join(import.meta.dirname, "..", "dist", "assets"), undefined, readme);
  for (const p of problems) console.error(p);
  process.exit(problems.length === 0 ? 0 : 1);
}
