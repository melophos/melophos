# Architecture decisions

Short records of the choices that shape MELOPHOS, why they were made and what would change them. Newest last.

## ADR 1: ESP32-S3 for the hub

**Decision.** The hub is designed to run on an ESP32-S3.

**Why.** It is the one widely available chip with a USB OTG host port (to read and power a USB-MIDI keyboard), Bluetooth LE (for Bluetooth MIDI) and Wi-Fi in a single pre-certified module with its antenna.

| Option | USB host | Bluetooth LE | Wi-Fi | Why not |
| --- | --- | --- | --- | --- |
| ESP32-S3 | Yes | Yes | Yes | Chosen |
| Classic ESP32 | No | Yes | Yes | Cannot read a USB-MIDI keyboard. Kept as the `esp32-bringup` build for early LED and Bluetooth work |
| RP2350 (Pico 2 W) | Yes | Through a separate radio chip | Through a separate radio chip | A custom board needs a second radio module and antenna layout. Bluetooth MIDI support is less mature |
| STM32F4 | Yes | No | No | No radio. A good fit for the v3 optical sensor bar, which needs fast scanning rather than wireless |
| ATmega (Arduino Nano, Mega) | No | No | No | Too little RAM to hold a song, no radio |

**Revisit if** a single-module part adds USB host, Bluetooth LE and Wi-Fi with better tooling.

## ADR 2: C++ for firmware

**Decision.** Firmware is C++ on the Arduino core over ESP-IDF, built with PlatformIO.

**Why.** The two hardest inputs, USB-MIDI host (TinyUSB) and Bluetooth MIDI (NimBLE), have mature C and C++ stacks. Rust on the ESP32-S3 needs Espressif's forked Xtensa compiler and lacks both stacks today.

**Revisit if** Rust gains a stable USB host and Bluetooth MIDI stack for the ESP32-S3. A Rust port is planned as a v3 experiment.

## ADR 3: Rust for the scoring engine

**Decision.** Scoring (aligning played notes with expected notes, then scoring accuracy, timing and tempo) is one Rust crate, compiled to WebAssembly for the Studio and to a Python module for the server.

**Why.** The Studio and the server must agree exactly on a score. One implementation in a fast, memory-safe language that targets both avoids two copies drifting apart.

## ADR 4: Monorepo with published component repositories

**Decision.** All work happens in `melophos/melophos`. Each component folder is published to its own read-only repository on every merge.

**Why.** Changes that cross components (a protocol field used by the hub, the server and the Studio) land in one pull request and one review. People who only need one component still get a small, focused repository with its own history.

## ADR 5: AGPL for software, CERN-OHL-S for hardware

**Decision.** Software is AGPL-3.0-or-later. Hardware is CERN-OHL-S-2.0.

**Why.** Both keep improvements open. The AGPL also covers modified servers offered as a network service, which matters for a self-hostable platform. Both licences are accepted for open hardware certification.

## ADR 6: KiCad for hardware design

**Decision.** Boards are designed in KiCad.

**Why.** It is free, open source and runs on macOS, Linux and Windows, so anyone can open and modify the designs as the hardware licence intends. Fabrication houses accept its outputs directly.

## ADR 7: MQTT between hubs and the server

**Decision.** Hubs publish to an MQTT broker rather than calling the HTTP API.

**Why.** MQTT keeps a hub's connection light and resilient on flaky Wi-Fi, fits the publish-and-forget nature of note batches and lets other home systems (Home Assistant, for example) subscribe to the same topics.

## ADR 8: TimescaleDB for note events

**Decision.** Note events live in a TimescaleDB hypertable inside the main Postgres database.

**Why.** A single session can produce thousands of rows. A hypertable keeps time-range queries fast and compresses old data, without running a second database.

## ADR 9: Profiles as data

**Decision.** Instruments are described by JSON profiles validated against one schema.

**Why.** Supporting a new keyboard or a guitar becomes a data change anyone can contribute, not a firmware change.

## ADR 10: Five languages, each with one job

**Decision.** MELOPHOS uses C++, Rust, Python, TypeScript and SQL. No other language is added without a new decision record.

| Language | Where | Why this one |
| --- | --- | --- |
| C++ | `firmware/` | Mature ESP32-S3 stacks for USB host, Bluetooth MIDI and LED output |
| Rust | `core/` | One fast, memory-safe scoring engine that compiles to WebAssembly and to a Python module |
| Python | `server/`, `client/` | FastAPI plus the transcription models, which are Python |
| TypeScript | `studio/` | The browser is where WebMIDI, Web Bluetooth and WebRTC live |
| SQL | `server/db/` | Postgres and TimescaleDB schema |

**Why not others.** Every extra language adds a toolchain, a CI job and a skill every contributor needs. Go would duplicate what Python already does on the server. Java, Ruby and Lua have no job here. Hand-written assembly would only make the firmware harder to read: timing-critical LED output already runs in the RMT peripheral in hardware. Dart or Swift may earn a place later for a native mobile app, because iOS browsers have no WebMIDI.

## ADR 11: Update signing keys rotate through two slots

Decided December 2026 for [issue #187](https://github.com/melophos/melophos/issues/187). Designed, not yet built: the code comes with the first over-the-air release.

**Decision.** The hub holds two update public keys, one in each of two slots. A key is replaced by a key-change manifest:

| Field | Size | Meaning |
| --- | --- | --- |
| Magic | 4 bytes | `MPKC` |
| Format | 1 byte | 1 |
| Slot | 1 byte | The slot to fill, 0 or 1 |
| Version | 4 bytes | Goes up by at least one with every key change. The hub refuses a manifest whose version is not above the last one it took |
| Expires | 8 bytes | Seconds since the Unix epoch in UTC. The hub refuses a manifest whose expiry has passed or that it cannot check because its clock is not yet trusted |
| New key | 32 bytes | The Ed25519 public key for the slot |
| Signature | 64 bytes | Ed25519 over every byte before it, made with the key in the other slot |

A manifest that fills slot 0 must verify against the key in slot 1 and the other way round. A leaked key can then be replaced using the key that has not leaked. The leaked key alone cannot replace its partner. The hub writes the new key and the version together in one flash record, the same way it keeps its update trial record. A power cut leaves either the old pair or the new one. Update manifests gain the same expiry. An image manifest is accepted when it verifies against either slot.

Hubs fetch updates only from their own household server. The server mirrors the signed releases we publish and serves the manifests and images over the same TLS connection the hub is designed to check against the household's own certificate authority. The hub checks every signature itself. Trust never rests on whoever hosts the files.

**Why.** A single compiled-in key could never be revoked once hubs are in homes. Two slots and a signed change let either key be replaced without a cable. The version that only goes up stops an old key change from being replayed and the expiry stops a held-back manifest from being used months later. Serving updates from the household server means there is no central host for us to keep running. The hubs keep taking signed updates even if the project stops, as long as someone mirrors the signed files. The hub already trusts that server's certificate authority for the broker and needs no second certificate setting.

**Rejected.** One public host with its own pinned key: it puts every hub's updates behind a host we must keep running and makes it a target for every household at once.

**Revisit if** the hub gains secure boot with eFuse key revocation, which would move part of this into the bootloader.

## ADR 12: The hub sends the room light stream

Decided December 2026 for [issue #188](https://github.com/melophos/melophos/issues/188).

**Decision.** For room lights within 50 ms of a key press, the hub sends the light stream itself over DDP to the controller on the home network. The sender is `firmware/lib/ddp`. It stays off unless the active profile asks for it with `"room_lights": {"ddp": true}` and the hub has a controller address. The server's WLED integration stays for households without a hub stream and for its session start and end effects. Both should not drive the same controller at once.

**Why.** The hub reads every note first. The server receives notes in 250 ms batches and a stream from it adds a network round trip on top. It cannot meet 50 ms. Per-note MQTT messages were the other route: they would multiply the broker traffic of every playing hub and still add the round trip. The DDP sender, its refresh and its colours were already written and host-tested.

**Still open.** The latency is measured with real lights once boards exist. The controller address setting and the UDP glue are board work.

**Revisit if** a controller cannot take DDP or the measured latency misses 50 ms.

## ADR 13: Profile commands travel over MQTT

Decided December 2026 for [issue #189](https://github.com/melophos/melophos/issues/189). Designed here first, then built: the server side is in `server/app/commands.py` and the hub side in `firmware/lib/hubcmd`, both with tests. No board has run it yet.

**Decision.** The Studio can list and switch a hub's profiles without a cable through the household server, which relays the hub's existing profile commands over MQTT.

| Part | Design |
| --- | --- |
| Command topic | `melophos/<device_id>/cmd/profile`. Four levels: neither the hub's own publish rule nor the server's `melophos/+/+` subscription reaches it |
| Reply topic | `melophos/<device_id>/ack`. Three levels: the server reads it on its existing shared subscription |
| Command body | One line of plain text, `<id> <expires_at> <command>`. Plain text because the hub's JSON reader takes no escapes and a `put` carries a profile that is JSON already |
| Command set | The Web Serial profile commands, `list`, `switch <id>`, `put <profile json>` and `remove <id>`, run by the same handler with the same checks and rate limits as the serial path |
| Broker rules | Only the server's role may publish to `melophos/+/cmd/profile`. A hub may subscribe to its own command topic only (`melophos/%u/cmd/profile`), publish its replies only to `melophos/%u/ack` and subscribe to nothing else |
| Command id | 16 to 32 characters of letters, digits, `-` and `_`, made by the server at random. The hub keeps the last 16 ids it has answered in memory and runs each id once. A repeat is dropped without a second reply. A restart forgets the list, which the 30 second expiry covers |
| Expiry | Every command carries `expires_at` in whole seconds since the Unix epoch, 30 seconds after the server made it. The hub refuses a command whose expiry has passed, one that expires more than 120 seconds ahead of its clock and any command while its clock is not trusted. The id list only needs to cover that window |
| Reply | `{"id":"<command id>","reply":<the handler's JSON reply>}` at QoS 0. A refusal by the relay itself (expired, too far ahead, no trusted clock) is a reply with `"ok":false` and a message. A line that does not parse has no id to answer and is dropped so the server shows the command as expired after 30 seconds |
| Delivery | The hub subscribes at QoS 0. A command lost on the way or one that comes while the last is still being run, shows as expired and the person sends it again. A queue on the hub would only run commands later than the person meant |
| Server route | `POST /api/v1/devices/{device_id}/profile-commands` stores the command, publishes it and answers 202 with its id. `GET /api/v1/devices/{device_id}/profile-commands/{id}` gives `pending`, `answered` with the hub's reply or `expired`. Both need the owning account |

**Why.** The serial path already has the checks, the limits and the replies a person can act on. The relay reuses them rather than adding a second command set. The broker's rules, not the server, decide who may send a command: a hub that holds a valid secret can neither command another hub nor read its commands. The id and the expiry together refuse a replayed command: the expiry bounds how long a captured or redelivered message can be used and the id list catches a copy inside that window. The reply goes through the server's existing subscription and the database. Any of the server's processes can then answer the Studio.

**Still open.** The Studio does not use the relay yet when no cable is connected. Real hub testing waits for boards and the hub's command topic needs a board's MQTT stack to be proved.

**Revisit if** commands other than profiles need the relay: each must reuse a serial command and its checks or come with its own decision.
