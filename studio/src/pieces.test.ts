import { createElement, type ReactNode } from "react";
import { renderToString } from "react-dom/server";
import { describe, expect, it, vi } from "vitest";

import type { StoredPiece } from "./app/store";
import { allSongs, describePiece, findSong, getLibrary, handsLabel, setStoredPieces, storedPiece, subscribeLibrary, useLibrary } from "./pieces";
import { SONGS } from "./songs";

const imported: StoredPiece = {
  id: "import-1",
  title: "My piece",
  fileName: "mine.mid",
  importedAt: "2026-11-01T10:00:00Z",
  tempo: 120,
  beatsPerBar: 4,
  lengthMs: 2000,
  method: "pitch",
  notes: [[0, 500, 48, 0, 0], [500, 500, 72, 0, 0], [1000, 500, 74, 0, 0]],
  guess: ["l", "r", "r"],
  corrections: {},
  serverId: null,
  file: null,
};

describe("the library", () => {
  it("holds the built-in pieces and adds the imported ones once they have loaded", () => {
    expect(allSongs().length).toBeGreaterThanOrEqual(SONGS.length);
    setStoredPieces([imported]);
    expect(allSongs()).toHaveLength(SONGS.length + 1);
    expect(findSong("import-1")?.title).toBe("My piece");
    expect(storedPiece("import-1")?.fileName).toBe("mine.mid");
    expect(findSong("twinkle")?.title).toMatch(/Twinkle/);
    expect(findSong("nothing")).toBeUndefined();
    setStoredPieces([]);
    expect(findSong("import-1")).toBeUndefined();
    expect(storedPiece("import-1")).toBeUndefined();
  });
});

describe("the library as a store", () => {
  it("is not ready until the imported pieces have loaded, even when there are none", async () => {
    vi.resetModules();
    const fresh = await import("./pieces");
    expect(fresh.getLibrary().ready).toBe(false);
    expect(fresh.getLibrary().songs).toHaveLength(SONGS.length);
    fresh.setStoredPieces([]);
    expect(fresh.getLibrary().ready).toBe(true);
  });

  it("tells each subscriber once for each change and stops when asked", () => {
    const heard = vi.fn();
    const stop = subscribeLibrary(heard);
    setStoredPieces([imported]);
    expect(heard).toHaveBeenCalledTimes(1);
    setStoredPieces([]);
    expect(heard).toHaveBeenCalledTimes(2);
    stop();
    setStoredPieces([imported]);
    expect(heard).toHaveBeenCalledTimes(2);
    setStoredPieces([]);
  });

  it("gives a view the library as it stands", () => {
    setStoredPieces([imported]);
    function Probe(): ReactNode {
      const library = useLibrary();
      return `${String(library.ready)} ${library.songs.length} ${library.stored.has("import-1")}`;
    }
    expect(renderToString(createElement(Probe))).toBe(`true ${SONGS.length + 1} true`);
    expect(getLibrary().stored.get("import-1")?.title).toBe("My piece");
    setStoredPieces([]);
  });
});

describe("what a piece is", () => {
  it("describes a piece with no notes as one empty bar around middle C", () => {
    const empty = { id: "empty", title: "Empty", composer: "Exercise", tempo: 100, notes: [] };
    expect(describePiece(empty)).toMatchObject({ notes: 0, bars: 1, hands: "right", lowest: 60, highest: 60, source: "Built in, written for the Studio" });
  });

  it("describes an imported piece with its file, hands and range", () => {
    setStoredPieces([imported]);
    const info = describePiece(findSong("import-1")!);
    expect(info).toMatchObject({ notes: 3, hands: "both", lowest: 48, highest: 74, source: "Imported from mine.mid" });
    expect(info.bars).toBeGreaterThanOrEqual(1);
    setStoredPieces([]);
  });

  it("says where a built-in piece comes from", () => {
    expect(describePiece(findSong("c-major-scale")!).source).toBe("Built in, written for the Studio");
    expect(describePiece(findSong("twinkle")!).source).toBe("Built in, public domain");
  });

  it("names one hand when every note is in it", () => {
    const right = { ...imported, id: "r", guess: ["r", "r", "r"] as ("l" | "r")[] };
    const left = { ...imported, id: "l", guess: ["l", "l", "l"] as ("l" | "r")[] };
    setStoredPieces([right, left]);
    expect(describePiece(findSong("r")!).hands).toBe("right");
    expect(describePiece(findSong("l")!).hands).toBe("left");
    setStoredPieces([]);
  });

  it("labels the hands in words", () => {
    expect(["both", "left", "right"].map((h) => handsLabel(h as "both"))).toEqual(["Both hands", "Left hand", "Right hand"]);
  });
});
