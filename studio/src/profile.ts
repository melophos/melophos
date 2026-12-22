export interface KeyboardProfile {
  id: string;
  lowest: number;
  highest: number;
}

// mirrors profiles/piano-88.json, the hub's built-in profile, which it uses when no stored profile is active. the
// on-screen keys and the lane always use it. the profiles stored on a hub are listed and switched from Devices over its
// USB cable with Web Serial (hub-profiles.ts and serial-transport.ts) and nothing is read from a server
export const DEFAULT_PROFILE: KeyboardProfile = { id: "piano-88", lowest: 21, highest: 108 };
