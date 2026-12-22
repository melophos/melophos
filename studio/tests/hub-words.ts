// what the hub says, word for word, for the fake hubs in the tests. a fake that words a refusal its own way would let
// a test pass that the real hub fails. src/hub-profiles.test.ts checks that each one is still a string in the firmware
export const HUB_WORDS = {
  // firmware/lib/profilestore/profilestore.cpp
  notFound: "no profile with that id",
  full: "profile storage is full: remove a profile first (8 at most)",
  // firmware/lib/profilecmd/profilecmd.cpp
  unknown: "unknown command: use list, switch, put or remove",
  // a line the hub prints on the same port between answers, which the Studio must skip
  log: "ble: pairing is open for two minutes",
} as const;

// the most profiles the hub stores (the 8 in HUB_WORDS.full)
export const HUB_PROFILES_MAX = 8;
