import { describe, expect, it } from "vitest";
import { leavesSite, renderMarkdown, rewriteHref } from "../src/lib/markdown.ts";
import { parseFlowchart, parseSequence } from "../src/lib/mermaid.ts";
import { parseCsv } from "../src/lib/hardware.ts";

const options = { file: "docs/overview.md", routes: { "docs/protocol.md": "/docs/protocol/" } };

describe("links", () => {
  it("point a published document at its page", () => expect(rewriteHref("protocol.md#note-event", options)).toBe("/docs/protocol/#note-event"));
  it("point other repository files at GitHub", () => expect(rewriteHref("../firmware/README.md", options)).toBe("https://github.com/melophos/melophos/blob/main/firmware/README.md"));
  it("leave addresses and fragments alone", () => {
    expect(rewriteHref("https://example.com", options)).toBe("https://example.com");
    expect(rewriteHref("#top", options)).toBe("#top");
    expect(rewriteHref("mailto:hello@example.com", options)).toBe("mailto:hello@example.com");
  });
  it("refuse a scheme that runs code or carries its own page, however it is written", () => {
    for (const href of ["javascript:alert(1)", "JavaScript:alert(1)", " javascript:alert(1)", "java\tscript:alert(1)", "java\nscript:x", "java\rscript:x", "data:text/html,<b>x</b>", "vbscript:msgbox(1)", "\u0001javascript:x"]) {
      expect(() => rewriteHref(href, options), JSON.stringify(href)).toThrow(/link/);
    }
    expect(() => renderMarkdown("[x](javascript:alert(1))", options)).toThrow(/link/);
    expect(() => renderMarkdown("[x][a]\n\n[a]: javascript:alert(1)", options)).toThrow(/link/);
  });
  it("allow only http, https and mailto among the schemes", () => {
    for (const href of ["file:///etc/passwd", "ftp://example.com/a", "tel:+441234567890", "blob:https://example.com/a", "intent://a"]) {
      expect(() => rewriteHref(href, options), href).toThrow(/scheme/);
    }
    expect(rewriteHref("HTTPS://example.com", options)).toBe("HTTPS://example.com");
    // a colon after something that is not a scheme is a path, as it is to a browser
    expect(rewriteHref("notes on 2:4.md", options)).toContain("github.com");
  });
  it("refuse two slashes without a scheme, which a browser reads as another host", () => {
    for (const href of ["//evil.example/a", "/\\evil.example/a", "\\\\evil.example/a", " //evil.example/a", "\t//evil.example/a"]) {
      expect(() => rewriteHref(href, options), JSON.stringify(href)).toThrow(/another host/);
    }
    expect(() => renderMarkdown("[x](//evil.example/a)", options)).toThrow(/another host/);
    expect(leavesSite("//evil.example/a")).toBe(true);
    expect(leavesSite("/\\evil.example")).toBe(true);
    expect(leavesSite("\\\\evil.example")).toBe(true);
    expect(leavesSite("/docs/protocol/")).toBe(false);
  });
  it("refuse http or https without two slashes, which a browser reads against the page's own address", () => {
    // on the https site, http:evil.example is http://evil.example/ and it would carry no mark that it leaves
    for (const href of ["http:evil.example", "http:/evil.example", "HTTP:evil.example/a", "https:evil.example", "http:\\\\evil.example", " http:evil.example"]) {
      expect(() => rewriteHref(href, options), JSON.stringify(href)).toThrow(/in full/);
    }
    expect(() => renderMarkdown("[x](http:evil.example)", options)).toThrow(/link/);
    expect(() => renderMarkdown("![x](https:evil.example/a.png)", options)).toThrow(/image/);
    expect(rewriteHref("HTTP://example.com/a", options)).toBe("HTTP://example.com/a");
    expect(renderMarkdown("[x](HTTPS://example.com/a)", options).html).toContain("(opens another site)");
  });
});

describe("images", () => {
  it("refuse a source that runs code, carries its own page or names another host, inline or by reference", () => {
    for (const source of ["![x](javascript:alert(1))", "![x][a]\n\n[a]: javascript:alert(1)", "![x](data:image/png;base64,AAAA)", "![x](//evil.example/a.png)", "![x][a]\n\n[a]: //evil.example/a.png"]) {
      expect(() => renderMarkdown(source, options), source).toThrow(/image/);
    }
  });
  it("keep a source in the repository or on the web", () => {
    expect(renderMarkdown("![x](images/a.png)", options).html).toContain('src="images/a.png"');
    expect(renderMarkdown("![x][a]\n\n[a]: https://example.com/a.png", options).html).toContain('src="https://example.com/a.png"');
  });
});

describe("rendering", () => {
  it("gives a callout its word", () => {
    const { html } = renderMarkdown("> [!WARNING]\n> Careful.", options);
    expect(html).toContain("callout");
    expect(html).toContain("Warning");
  });
  it("marks an external link and says so", () => {
    const { html } = renderMarkdown("[x](https://example.com)", options);
    expect(html).toContain("opens another site");
  });
  it("puts a table in its own scrolling region", () => {
    expect(renderMarkdown("| a | b |\n| - | - |\n| 1 | 2 |", options).html).toContain("table-scroll");
  });
  it("gives every heading an id and a link", () => {
    const { headings, html } = renderMarkdown("## Two words", options);
    expect(headings[0]?.id).toBe("two-words");
    expect(html).toContain('href="#two-words"');
  });
  it("adds no colour to code", () => expect(renderMarkdown("```ts\nconst a = 1;\n```", options).html).not.toContain("style="));
  it("shows a diagram as text", () => {
    const { html } = renderMarkdown("```mermaid\nflowchart LR\n    A[\"One\"] -- \"MQTT\" --> B[\"Two\"]\n```", options);
    expect(html).toContain("<table>");
    expect(html).toContain("MQTT");
  });
});

describe("diagram text", () => {
  it("reads flowchart edges with labels", () => {
    const { nodes, edges } = parseFlowchart('flowchart LR\n  A["One<br/>x"] -- "via" --> B[("Two")]\n  B --> C["Three"]');
    expect(edges).toEqual([
      { from: "A", to: "B", label: "via" },
      { from: "B", to: "C", label: "" },
    ]);
    expect(nodes.get("A")).toBe("One x");
    expect(nodes.get("B")).toBe("Two");
  });
  it("reads sequence steps", () => {
    const { steps } = parseSequence("sequenceDiagram\n participant I as Instrument\n participant H as Hub\n I->>H: Note on\n Note over H: Wait");
    expect(steps[0]).toEqual({ kind: "message", from: "Instrument", to: "Hub", text: "Note on" });
    expect(steps[1]?.kind).toBe("note");
  });
});

describe("the bill of materials reader", () => {
  it("keeps commas inside quotes", () => expect(parseCsv('a,"b,c",d')).toEqual([["a", "b,c", "d"]]));
});
