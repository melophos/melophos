# Profiles in flash

The hub keeps up to eight instrument profiles in flash, so changing instrument is a setting and not a rebuild. Status: builds for the board, tested on the host, awaits a board.

## What is stored

A profile is the document described in [`profiles/schema.json`](../../profiles/schema.json). The hub checks every profile that reaches it with the same rules as the schema and a few that only the hub applies, all listed in [`profiles/README.md`](../../profiles/README.md#limits): the LED count, `notes.lowest` above `notes.highest`, a key given twice and the JSON its reader does not take (any escape, an exponent, more than 6 decimal places and a document over 1024 bytes).

| Limit | Value | Why |
| --- | --- | --- |
| Profiles kept | 8 | Two sectors each, 16 sectors in all |
| Profile document size | 1024 bytes | Bounds what a Studio message can ask the parser to read |
| Id | 1 to 32 characters, lower case letters and digits joined by single dashes | Used in topics and commands |
| Name | 1 to 64 printable ASCII characters without `"` or `\` | Shown in the Studio list. The parser reads no JSON escapes and keeps 64 bytes, so the schema allows only characters of one byte |
| `$schema` | 1 to 80 characters, with the rule for a name | Not stored. Checked so the hub and the schema refuse the same files |
| White key width | 5 to 50 mm | A bar cannot be laid out at 0 mm or 900 mm |
| Strip density | 10 to 300 LEDs per metre | |
| Offset | 0 to 32 LEDs | Negative offsets are refused |
| Strings | 1 to 8 | |
| Frets | 1 to 36 | |
| LEDs needed | 180 for a keyboard and 150 for a fretboard, offset included | The strip length the hub can drive |

A profile that needs more LEDs than the strip has is refused whole. The firmware never clips it, because a clipped profile lights the wrong keys without saying so.

A stored profile's values are checked with the same rules each time it is read back from flash. The rules on the JSON text (a key given twice, a leading zero, an escape) have nothing to check once it is stored. A profile an earlier build saved with a value these rules refuse keeps its place in flash but is never used. Today two values can do that: a name with a byte of 0x7F or above (an accented letter for one) and a grid whose offset takes it past 150 LEDs. `list` leaves such a profile out and `switch` to it is refused with `that profile was saved by earlier firmware and this firmware refuses it: put it again or remove it`. `put` with its id saves it again in its place and `remove` deletes it. Its earlier save, if one is still in flash, is never used in its place. If it was the active profile, the hub clears the pointer at start-up, lights the keys with the built-in `piano-88` and says `profiles: the active profile could not be read. The keys use the built-in piano-88` on serial. A profile that was not active goes without a word. Its place goes to a new profile only when no other place is free.

A fretboard profile is checked and stored like any other, but the hub cannot light a fret bar yet. `switch` to a fretboard is refused with `a fretboard profile can be stored but this firmware cannot light a fret bar yet: switch to a keyboard profile` and so is a `put` that would turn the active profile into a fretboard. A hub that finds a fretboard active at start-up (stored by an older build) lights the keys with the built-in `piano-88` and says so on serial. The fret mapping itself is in `lib/fretmap` and is tested on the host.

## How it is written

The store uses 18 sectors of 4 KiB. The `profiles` partition in [`partitions.csv`](../partitions.csv) has 20, so two are spare.

Each profile has two sectors (0 to 15) that take turns. A save erases the sector that does not hold the current copy and writes the new record there with the magic last. A record counts only when its magic, format version and CRC-32 agree and the newest valid one wins. A power cut at any point leaves either the old profile or the new one. The test cuts the power at every byte of a save and checks the result each time.

The active profile is an append-only log in sectors 16 and 17. A switch appends one 8 byte record and erases nothing until a sector is full: 511 records fit in a sector, so the two sectors take one erase per 1022 switches. Removing the active profile first appends a record that clears it. If that append fails the profile is kept and the reply says the write failed. If the log names a profile that is missing or that this build cannot read, the hub clears the pointer at start-up, lights the keys with the built-in 88 key profile and says on serial `profiles: the active profile could not be read. The keys use the built-in piano-88`. A log that reads as damaged (records behind a sector header that does not check out, as one flipped bit can leave it) would refuse every switch, so at start-up the hub erases both of its sectors (the one whose header still checks out first) and says the same line with no profile active. A power cut part way leaves the log damaged or empty, never an older choice. The next start finishes the job. The log is read once at start-up and the active profile is kept in memory after that, so the main loop does not read flash on every pass.

## Flash writes per day

A save is one sector erase and about 138 bytes programmed. A switch is one 8 byte append. An ordinary day of 3 saves and 10 switches is 3 erases. The host test runs 100 such days and checks that no sector goes past its share.

The store is given the hub's clock, so a sender in a loop is held to two limits. Saves and removes share one: up to 8 back to back, so all 8 profiles can be put at once, then one more for each minute since. Switches are held to one every 2 seconds. A refusal says which limit it hit and how long to wait, for example `too many profile saves and removes in a row: wait 45 seconds and try again (8 back to back, then one a minute)` or `too many profile switches: wait 2 seconds and try again (one every 2 seconds)`. Only a write that is attempted counts. A refusal that touches no flash (an unknown id, a full store, a profile that fails its checks or is already active) leaves the limits as they were. A write that fails still counts, since it may already have erased a sector. The main loop brings both limits up to date on every pass, so the 49.7 day wrap of the hub's millisecond counter never makes a long quiet spell count as a short one.

At those limits saves wear a profile's two sectors in about 139 days: 1440 a day in the long run, 720 on each sector. A day that starts with the whole burst allows at most 1448: the host test's day gets 1447 saves and 724 erases on the busier sector. A switch every 2 seconds wears the log's sectors in about 2400 days. Removing the active profile also appends to the log, but each such remove needs a put before it and the two share the save limit, so there are about 720 a day (722 in the host test's day, which starts with the whole burst). That is about 43 920 appends a day, 43 erases of the busier log sector in the test's day and about 2300 days. The full table is in [the firmware README](../README.md#flash-wear). Host tests check the figures: `test_profile` the saves and the switches and `test_store` the switches with those removes.

## Asking the hub

The Studio sends one command per message. The same commands work as lines on the serial port with the prefix `profile` and through the household server over MQTT, which wraps each one with an id and an expiry ([protocol.md](../../docs/protocol.md#profile-commands)). Both paths run the same handler with the same limits.

| Command | Reply |
| --- | --- |
| `list` | `{"ok":true,"active":"piano-88","profiles":[{"id":"piano-88","name":"..."}]}` |
| `switch <id>` | `{"ok":true,"active":"<id>"}` |
| `put <profile json>` | `{"ok":true,"id":"<id>"}` |
| `remove <id>` | `{"ok":true}` |

Every failure is `{"ok":false,"message":"..."}` with a message a person can act on, for example `leds.offset must be a whole number from 0 to 32` or `the profile needs more LEDs than the hub can drive (180)`. The list reply is valid JSON even when a stored profile cannot be read: that entry is left out. Its `active` is empty when the keys use the built-in `piano-88` in place of a stored profile: when none is set, when the stored one is a fretboard an older build made active and when the stored one could not be read after a restart or a profile change. A record that goes bad while the hub runs changes nothing until then: the keys keep the copy they were given and `active` still names it. A restart falls back to the profile's earlier save when that still reads back, otherwise to `piano-88` with the start-up line above. The `profile_id` in the hub's status comes from the same call as `active`, so the two name the same profile, with `piano-88` in the status for the built-in one. A `switch` to a listed profile whose record has gone bad since start-up is refused with `that profile could not be read from flash: put it again or remove it`. No other profile gets that reply.

```text
profile switch piano-61
```

`factory-reset` on the serial port erases every stored profile along with the provisioning.

## Checks on the host

`pio test -e native -f test_profile` covers the shipped profiles, every file in [`profiles/invalid/`](../../profiles/invalid/) (98 today) refused with the message [`expected.tsv`](../../profiles/invalid/expected.tsv) gives for it, nested values, hostile JSON, every truncation of a good document, the limits, a power cut at every step of a save and a switch and a remove, the rate limits, the cached active profile (no flash read once started) and the Studio commands. `python profiles/check_profiles.py` checks that each of those files fails the schema for exactly the reasons the same file gives, apart from 12 of them: the 9 that only the hub refuses must pass the schema and the 3 that are not JSON never reach it. `pio test -e native -f test_jsonlite` covers the reader's own rules. `pio test -e native -f test_fretmap` covers the fret mapping and `-f test_console` the serial commands.

`pio test -e native -f test_store` covers the save burst and its refill, the switch limit, refusals that leave the limits alone, the 49.7 day wrap of the millisecond counter (a quiet spell of a whole wrap included), a remove whose pointer clear fails, a pointer to a profile that cannot be read, the eighth profile kept active across a restart, a day of switches with removes and the profile the status and the list name (read from memory with no flash read). It also covers a damaged pointer log started again and a profile whose last save this build refuses (not listed or switched to, put again or removed), each with a power cut at every step.

## Not tested

Nothing has run on a board. Still to prove with one: that the `profiles` partition in [`partitions.csv`](../partitions.csv) is found at boot and that erasing and writing it works through the ESP-IDF partition API.
