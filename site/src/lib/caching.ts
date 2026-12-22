// what public/_headers tells the host to cache and whether the export's names are safe to cache that long. a file kept
// for good needs a name no later build can give to other content: a content hash in the name or the folder named by
// this build's id. a hit fails the build (scripts/verify-dist.ts) and the tests (tests/headers.test.ts) feed it exports.

export type HeaderRule = { path: string; lines: string[] };

// each rule is a path line followed by its indented header lines
export function headerRules(text: string): HeaderRule[] {
  const rules: HeaderRule[] = [];
  for (const line of text.split("\n")) {
    if (line.startsWith("#") || line.trim() === "") continue;
    if (/^\s/.test(line)) rules.at(-1)?.lines.push(line.trim());
    else rules.push({ path: line.trim(), lines: [] });
  }
  return rules;
}

// the way the host matches a path: * takes the rest of it and :name one segment
export function hostMatches(pattern: string, path: string): boolean {
  return new RegExp(`^${pattern.replace(/[.+?^${}()|[\]\\]/g, "\\$&").replace(/\*/g, ".*").replace(/:\w+/g, "[^/]+")}$`).test(path);
}

// a day. a copy kept longer than this outlives the next release, so it counts as kept for good
export const LONGEST_SHORT_CACHE_S = 86_400;

// kept for good: marked immutable or kept by a browser (max-age) or by the host (s-maxage) for more than a day. only
// Cache-Control is read, so the max-age of Strict-Transport-Security is not taken for one
export function cachedForGood(rule: HeaderRule): boolean {
  return rule.lines.some((line) => {
    const control = /^Cache-Control:(.*)$/i.exec(line)?.[1];
    if (control === undefined) return false;
    if (/\bimmutable\b/i.test(control)) return true;
    return [...control.matchAll(/\b(?:max-age|s-maxage)\s*=\s*"?(\d+)/gi)].some((m) => Number(m[1]) > LONGEST_SHORT_CACHE_S);
  });
}

// a content hash in a name: hex characters just before the extension, after a dot or a hyphen or as the whole name.
// 16 or more always count. a run of 8 to 15 counts only with a letter a to f and a digit in it. a date, a time stamp
// or a counter is digits alone and a word is letters alone: none of them changes with the content, so the next build
// can give the same name to other content. YYYYMMDDHHMMSS has 14 digits. a real hash of 8 is all digits about 2
// times in 100, so a font of next's (named with 8) is refused now and then: the build then stops, which is safer than
// a stale file served for good. a whole name needs 16, as next gives its css
export function hashedName(path: string): boolean {
  const m = /([./-])([0-9a-f]{8,})\.\w+$/.exec(path);
  const run = m?.[2] ?? "";
  if (run.length >= 16) return true;
  return m?.[1] !== "/" && run.length >= 8 && /[a-f]/.test(run) && /\d/.test(run);
}

// every problem with the export's caching: a rule that matches no file, a file kept for good under a name the next build
// can reuse and a file under /_next/static/ that is not kept for good, so a stale copy of a changed one is never served
export function cacheProblems(headers: string, served: string[], buildId: string): string[] {
  const problems: string[] = [];
  const rules = headerRules(headers);
  const forGood = rules.filter(cachedForGood).map((r) => r.path);
  if (buildId === "") problems.push(".next/BUILD_ID: not found, so the build's own folder is not known: run the build first");
  for (const r of rules) if (!served.some((f) => hostMatches(r.path, f))) problems.push(`public/_headers: the rule for ${r.path} matches no file in the site`);
  for (const f of served) {
    const cached = forGood.some((p) => hostMatches(p, f));
    const ownFolder = buildId !== "" && f.startsWith(`/_next/static/${buildId}/`);
    if (cached && !hashedName(f) && !ownFolder) problems.push(`${f}: cached for good under a name the next build can reuse`);
    if (!cached && f.startsWith("/_next/static/")) problems.push(`${f}: under /_next/static/ but not cached for good by public/_headers`);
  }
  return problems;
}
