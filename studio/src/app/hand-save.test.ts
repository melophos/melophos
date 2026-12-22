import { describe, expect, it, vi } from "vitest";
import { openStore, type StoredPiece } from "./store";

// the runtime opens the MIDI connection when it loads, which reads the page's window. a bare one is enough here
vi.stubGlobal("window", { isSecureContext: false, addEventListener: () => undefined, removeEventListener: () => undefined });
const { saveCorrections, savePiece, updatePiece } = await import("./runtime");

const piece: StoredPiece = { id: "p", title: "t", fileName: "f.mid", importedAt: "2026-11-01T10:00:00Z", tempo: 100, beatsPerBar: 4, lengthMs: 1000, method: "pitch", notes: [[0, 1, 60, 0, 0], [10, 5, 64, 1, 9]], guess: ["r", "l"], corrections: {}, serverId: null, file: null } as StoredPiece;

describe("the hand editor's save", () => {
  it("keeps an upload's server id when a correction lands before the library refresh", async () => {
    await savePiece(piece);
    // the editor still holds the piece as it was drawn, before the upload
    const drawn = structuredClone(piece);
    // the upload is held until the server answers, then writes its id. the editor has not been given the new copy yet
    let answer = (): void => undefined;
    const upload = new Promise<void>((r) => (answer = r)).then(() => updatePiece("p", { serverId: "song-1", serverBase: "https://own.test" }));
    answer();
    await upload;
    // a correction clicked in that gap, saved from the older copy
    await saveCorrections(drawn, { 0: "left" } as StoredPiece["corrections"]);
    const [stored] = await (await openStore()).listPieces();
    expect(stored).toMatchObject({ id: "p", serverId: "song-1", serverBase: "https://own.test", corrections: { 0: "left" } });
  });
});
