// two option groups with the same label on one page must not share an id. a shared id names the second group by the first
import { createElement, Fragment } from "react";
import { renderToString } from "react-dom/server";
import { describe, expect, it } from "vitest";
import { Segmented } from "./ui";

describe("option groups", () => {
  it("give each group its own id even when two share a label", () => {
    const group = () => createElement(Segmented<"a" | "b">, { label: "Hand", value: "a", onChange: () => undefined, options: [{ value: "a", label: "A" }, { value: "b", label: "B" }] });
    const html = renderToString(createElement(Fragment, null, group(), group()));
    const ids = [...html.matchAll(/ id="([^"]+)"/g)].map((m) => m[1]);
    const labelled = [...html.matchAll(/aria-labelledby="([^"]+)"/g)].map((m) => m[1]);
    expect(labelled).toHaveLength(2);
    expect(new Set(labelled).size).toBe(2);
    for (const id of labelled) expect(ids).toContain(id);
    expect(new Set(ids).size).toBe(ids.length);
  });
});
