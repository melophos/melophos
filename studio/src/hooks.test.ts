// the settings and library hooks on the client. renderToString asks only for the server snapshot, so the hook's own
// arguments are checked here: the subscribe that is told of every change and the same snapshot for client and server
import { createElement, type ReactNode } from "react";
import { renderToString } from "react-dom/server";
import { describe, expect, it, vi } from "vitest";

const spy = vi.hoisted(() => ({ calls: [] as unknown[][] }));
vi.mock("react", async (importOriginal) => {
  const actual = await importOriginal<typeof import("react")>();
  return {
    ...actual,
    useSyncExternalStore: (...args: Parameters<typeof actual.useSyncExternalStore>) => {
      spy.calls.push(args);
      return actual.useSyncExternalStore(...args);
    },
  };
});

import { getSettings, subscribeSettings, useSettings } from "./app/settings";
import { getLibrary, setStoredPieces, subscribeLibrary, useLibrary } from "./pieces";

const lastCall = (render: () => ReactNode): unknown[] | undefined => {
  spy.calls.length = 0;
  renderToString(createElement(render));
  return spy.calls.at(-1);
};

describe("the hooks read the stores the views are told about", () => {
  it("useSettings subscribes to every change and reads the current settings on the client and the server", () => {
    expect(lastCall(() => (useSettings(), null))).toEqual([subscribeSettings, getSettings, getSettings]);
  });

  it("useLibrary subscribes to every change and reads the current library on the client and the server", () => {
    expect(lastCall(() => (useLibrary(), null))).toEqual([subscribeLibrary, getLibrary, getLibrary]);
  });

  it("a subscriber of the library hears a change and stops hearing once it leaves", () => {
    const heard = vi.fn();
    const leave = subscribeLibrary(heard);
    setStoredPieces([]);
    expect(heard).toHaveBeenCalledTimes(1);
    leave();
    setStoredPieces([]);
    expect(heard).toHaveBeenCalledTimes(1);
  });
});
