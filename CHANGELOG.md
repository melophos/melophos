# Changelog

All notable changes to this project are documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/) and the project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [Unreleased]

## [0.2.1] - 2026-12-23

Everything here is checked by host tests, a test database and broker, fakes and browser tests. Nothing in it has run on a real hub, light bar, controller or keyboard yet.

### Added

- Profile commands over MQTT (issue 189, ADR 13): `POST /api/v1/devices/{id}/profile-commands` relays list, switch, put and remove to a hub through the household server and `GET .../profile-commands/{command_id}` shows the hub's reply. Only the server may publish to a hub's command topic. Each command has an id the hub runs once and a 30 second expiry. The hub subscribes to its own topic and answers on `melophos/<device_id>/ack` with the serial port's own reply. The Studio does not use it yet.
- A profile can turn on the hub's own room light stream over DDP with `"room_lights": {"ddp": true}` (issue 188, ADR 12). It is off by default and `docs/protocol.md` has a Room lights section.
- ADR 11 decides how the update signing key is rotated (issue 187): two key slots, a signed key-change manifest with an expiry and a rising version and updates fetched only from the household server. It is a design only.
- A release test holds the engine image's Rust compiler to `core/rust-toolchain.toml` and a client contract test holds the simulator's profile id limit to the hub's.

### Changed

- The engine and server images build with Rust 1.99.1, the version the toolchain file pins. Dependabot leaves those images' Rust minor and patch versions alone.
- The server's dev extra uses `httpx2` and the test client no longer warns that its `httpx` use is deprecated.
- The room route's limit on tracked lookups has a name that says what it counts.
- Server dependencies are locked to versions published up to 22 December 2026, which brings cryptography 51. The firmware tools pin moves with it.

### Fixed

- The black keys on the Studio's on-screen keyboards take a press 44 px wide at 320 px, up from 31.7 px.
- The public hub bill of materials draft names the parts the design fits: the H11L1, the 6 A fuse, the SJ1-3523N jacks, JST VH connectors, B3U-1000P switches and the LED data resistors.
- The hub's broker refusal line and `docs/protocol.md` say the same words and the board checklist in `firmware/docs/mqtt.md` is numbered in order. The server test README lists every test file.
- The hub bill of materials lists the level shifter fitted on the board, a 74HCT125 in SOIC-14, in line with the firmware docs (issue 190).

## [0.2.0] - 2026-12-22

Everything here is checked by host tests, a test database and broker, fakes and browser tests. Nothing in it has run on a real hub, light bar, keyboard or third-party service yet.

### Added

- Remote lesson rooms (issue 29): a signed-in WebSocket room on the player's own server that passes call offers and answers between two Studios, with lights on the on-screen rail and the measured delay shown. Tried on one machine only.
- Audio import (issue 30): recordings go to the stack's object storage, a worker job takes them through a transcriber interface with progress shown in the Studio and an upload needs the uploader to confirm their right to the recording. No transcription model is installed yet.
- A video import prototype (issue 31) behind the optional `video` extra, with an accuracy harness run on synthetic videos made from known MIDI.
- Spotify linking on the player's own server (issue 32), finished in the Studio with the account's own sign-in, with tokens sealed at rest and the top and recent tracks matched to the library. Tested against a fake Spotify server only.
- WLED room lights over JSON and DDP and session start and end events for Home Assistant over the broker (issue 33), plus a DDP sender in the hub firmware that is off by default.
- A single-note pitch detector for the guitar range in the hub firmware (issue 37), tested on synthetic samples.
- Finger-to-key calibration in the Studio (issue 38) with feedback in words, numbers and shape. It adds no hand-tracking model and the camera stays off.
- A profile panel on the Studio's Devices page that reads and sets the hub's profiles over Web Serial (issue 15). It checks each file with a copy of the hub's own reader first.
- Guide notes sent from the Studio to a chosen MIDI output (issue 14).
- Serial commands on the hub for tempo, timing window and count-in, a lesson loader and a score at the end of a lesson (issue 16).
- Every string and fret position for a note on a fretboard profile (issue 36). A fretboard profile the hub cannot show is refused with a message.
- The device routes show each hub's last status report: firmware, profile, active inputs (now including Bluetooth MIDI) and dropped events.
- Sessions whose end message never arrives close after 6 quiet hours. Late messages are still taken and `end_reason` (`message` or `quiet`) appears in the API and in webhooks.
- The worker's hourly tidy-up removes stored recordings that no song points at. Recordings younger than an hour are left alone, so an upload in progress is never touched.
- An `API_DOCS` switch for the interactive API pages, off by default in the compose stack.
- A dependency audit job for cargo, npm and pip on pull requests and on a schedule, with Dependabot covering the WebAssembly package, the test compose file, the Discord worker and the installer page test.
- The Studio's Lighthouse runs now include the app pages in CI.
- Direct tests for the hub's JSON reader and text writer, the key map on 61, 76 and 88 key boards and a check that the server's pairing and device replies fit the hub's limits.

### Changed

- Dependency updates for the Studio, the site, the server images and compose files, the WebAssembly package, the Discord worker and the installer page test.
- The pictures of the hub and the five light bars in `hardware/images/` show every part, with the makers' own shapes for the jack, the encoder, the feed headers and the LEDs. The hub and octave bar pages gain three more views: from the other side, from the front edge and the underside at an angle.
- The hub keeps a whole offline session of up to 4096 note events (batches are joined and the queue holds 160 messages). The saved last session keeps the newest 1000 note events and counts the older ones.
- The hub saves profiles in a burst of 8 and then one a minute. Refusals name the limit and the wait.
- Each hub may send 10 messages a second with 2,400 in hand, so a backlog after an outage fits. Session messages have their own allowance of 120 an hour and refusals are logged once per hub every 10 seconds.
- The broker carries session bodies up to 132 KiB and the server holds MQTT sessions to the per-account cap.
- `profile_id` follows the hub's own rule: 1 to 32 lower case letters and digits joined by single dashes. Firmware versions must be printable ASCII.
- The profile schema and the hub refuse the same files apart from the gaps listed in `profiles/README.md`. The invalid corpus has a file for every schema rule.
- Home Assistant reads session events from the broker. `HOME_ASSISTANT_URL` and `HOME_ASSISTANT_TOKEN` are replaced by `HOME_ASSISTANT_MQTT_USERNAME` and `HOME_ASSISTANT_MQTT_PASSWORD`. See [docs/integrations.md](docs/integrations.md).
- Set `SPOTIFY_REDIRECT_URI` to the Studio page address. The old callback address no longer links anything.
- Every lesson room ends 4 hours after it was made and a full room no longer ends after 10 quiet minutes. Refused room sign-ins are counted for each room.
- Room WebSocket frames are capped at 32 KiB with compression off.
- Webhooks try each checked address in turn, IPv4 first, so a host with no IPv6 route still gets its deliveries.
- `httpx` is a runtime dependency again, for the object storage client. The dev tools are locked with hashes and held to the runtime lock.
- Every compose service drops privileges and capabilities with a read-only root, the database has a real health check and the test database image is pinned.
- The stand-in scorer agrees with the engine's plain scorer on empty pieces and wrong presses.
- The engine caps `pause_ms` between 500 and 60,000 and refuses a jump with nothing played or past the end of a batch.
- One console line for each USB state change on the hub.
- The hub and the host build the LED count with the same floating point rounding. CI checks the hub build for fused multiply-add in that code.
- The firmware docs list all nine build environments, the status LED's real use and one version scheme.

### Fixed

- A session saved and delivered in the same run is not sent again after a restart.
- The hub's wall clock no longer steps back at the 49.7 day wrap.
- A damaged boot counter is recovered by a factory reset and a new pairing.
- Bluetooth MIDI follows the BLE-MIDI 1.0 running status rules and a sysex ends at its end byte. The bad packet count counts each broken packet once and a returning device keeps its bond.
- One USB overcurrent is counted once and a failed enumeration takes the retry path.
- The profile store is reloaded after a factory reset and a stale active profile is cleared at start-up.
- Rhythm count-in notes are not scored wrong and the approach dot is mirrored on a reversed bar.
- The installer packs the release builds and the signing tool refuses a version the image does not carry.
- A display name with a lone surrogate gets a 422 instead of a 500.
- A song failed by the stuck-job rule stops its transcription.
- An import keeps the better of two bests with the same id and a keyboard plugged back in shows no old key.
- A hand correction made while a piece is being sent no longer loses the server's copy and a piece stays tied to its own server.
- The Studio stops checking a sent piece on leave, sign-out, a server change or a refused request and honours `Retry-After`.
- The simulator honours `--server`, warns before it overwrites a pairing, saves its credentials owner-only and tells a closed broker from a refused login.
- The Python module and the WebAssembly wrapper refuse malformed hands and jumps before they allocate.
- The site's cache rule matches the built path.

### Security

- The Lighthouse tooling in `site` and `studio` uses `chrome-launcher` 1.x, which drops an old `glob` with a published advisory. Nothing a user installs changes.
- Hardening across the hub, the server, the Studio and CI from an internal review. It covers address and name checks, the TLS date check, the profile reader, the installer page, the update address and the Studio's headers. The release gate and the secret scan are tighter and CI tools are pinned.
- The vendored Monocypher moves to 4.0.3.
- The installer serves its own pinned copy of ESP Web Tools 10.5.2 under a strict content security policy and publishes the SHA-256 of every image beside the manifest.

### Removed

- The unused `UPDATE_CA_CERT` setting.

## [0.1.0] - 2026-11-27

### Added

- The server stores and returns the scoring engine's `unsure` count (a press it cannot place with confidence, which counts neither for nor against the player) and scores every session again with the redesigned engine. The scoring call can take the hand practised, the start position and jumps, which no message carries yet. See [server/README.md](server/README.md).
- Container images and a one-command install for the server. A release workflow builds the server and broker images natively for amd64 and arm64 and signs them without a stored key. It attaches build provenance and a bill of materials and attests the release files. It creates a draft release only after a gate has checked the tag, the commit and CI. The compose file names every image by digest. The images install Python packages from hashed lock files. `deploy/install.sh` checks every download and every signature before it changes anything. The backup and restore scripts check the dump first, restore into a new database and can encrypt with age. A Raspberry Pi 5 section has measured memory. The workflow has not run yet. Nothing has run on a Raspberry Pi 5. The release path is covered by the server tests, with lint, types, shellcheck and actionlint clean. See [docs/self-hosting.md](docs/self-hosting.md).
- The public website in `site/`: a Next.js static site that reads `docs/`, `CHANGELOG.md`, the bill of materials and the Studio design tokens at build time, with a keyboard figure, a status word on every part, accessibility, privacy and licence pages and a build that fails on a broken link, a missing alt text or a failed check. It is not published to its own repository. See [site/README.md](site/README.md).
- The server stores sessions and note events in Postgres and TimescaleDB with recorded migrations, stable paginated lists and tests against a real database. Accounts with argon2id passwords, revocable sign-ins and rate limits, hub pairing with a short code and per-account isolation. Hub traffic over MQTT with a broker that lets a hub publish only under its own id, payload and rate checks and replay protection. Signed session webhooks that refuse internal addresses and back off on failure. A song library with a bounded MIDI reader, a hand split and a difficulty rating. The simulator can pair and publish over MQTT. See [server/README.md](server/README.md).
- The scoring engine as a Python module (`core/python/`, PyO3 and maturin). One `abi3` wheel runs on Python 3.9 and later. It has typed results and a `ScoringError`. The shared fixtures through Python match the native build bit for bit. The interface is written in `core/README.md`. CI builds the wheel on Python 3.12 and 3.14 in the new `Core (Python module)` job.
- The scoring engine builds to WebAssembly with a small typed wrapper and a reproducible build script (`core/wasm/`, an 84 KB module with the `unsure` outcome). Node tests run the same fixtures as the native build and compare every result bit for bit. CI builds it in the new `Core (WebAssembly)` job and `make test-core-wasm` runs it locally. The Studio loads it for scoring.
- Tempo tracking in the scoring engine. `follow` reads a live performance against the piece with each hand on its own line and one shared tempo, so a steady slow performance is not scored as late and one early hesitation does not fix the tempo. A press it cannot place with confidence comes back as `unsure` and counts neither for nor against the player. The caller can name the hand practised and give the start and jumps. It copes with wrong notes, skipped notes, repeated passages, rolled chords, a pause and a restart. A labelled corpus (1,814 cases) and property tests guard it and it passes its own checks in Rust, WebAssembly and Python. [docs/scoring.md](docs/scoring.md) states its algorithm and bounds. The earlier followers called 109 of 62,959 right presses wrong on one synthetic set. On a second unseen synthetic set the redesign called 33 of 86,197 right notes wrong. It is still work in progress: a chord struck twice on purpose can shift the reading, practising one hand while playing the other is read inconsistently where the hands share keys and hesitations still cost late marks.
- Design foundations for the Studio: colour tokens in four sets (light and dark with a more contrast version of each, chosen with `data-theme` and `data-contrast`) with a measured contrast pair list, self-hosted Atkinson Hyperlegible fonts with fallback metrics and a small music font subset for sharp, flat and natural signs, base styles with a visible focus ring, the Phosphor icon set and a specimen page (`npm run specimen`). The Studio screens use the tokens and the specimen page shows them.
- Checks for contrast, colour vision, product rules, fonts, licences and accessibility, with Lighthouse budgets and a browser job, run in CI as the new `studio-licences` and `studio-browser` jobs and through `npm run check`. `make test-studio` now runs `npm test` first.
- The wrong-note light is rose-magenta in the design tokens, with a cross and words, so it does not rely on red against green. The hub firmware uses the same colour (checked by host tests only, never on a real light).
- `NOTICE.md` lists the bundled fonts and the Phosphor icons with their licences.
- A rhythm game in the Studio with personal bests (issue 34). A best is kept in the browser with the song, the difficulty and the engine build. Export, import and Delete everything cover it and nothing is sent to a server.
- Hub firmware: profiles kept in flash and set from the Studio, Melody, Rhythm and Listen modes with lights that do not rely on colour, USB-MIDI keyboards, Bluetooth MIDI (`ble pair` for two minutes and at most 4 accepted devices), practice sessions published over MQTT at QoS 1 with a flash copy of the last session and Wi-Fi updates. No light makes more than 3 large rises a second, the whole strip makes no more than 2, no more than 30 lights go out a second and the current ceiling is 2,700 mA (1,200 mA while audio runs). The hub asks the server for the time every 15 minutes and accepts a 180 second difference. The tests are host tests. The clock rework and the Bluetooth allow-list are covered by them only. Nothing has run on a real hub or a real light strip.
- The server reports `server_time` (whole UTC seconds) and `server_time_synced`. It refuses to start before its own build time. `server_time_synced` is true, false or null and a hub holds sessions when it is false. The server stores and returns the engine's `unsure` count. The server's engine wheel was built before the latest follower change and needs rebuilding and proving.
- The website's claims about the Studio each carry a status word (13 built, 1 planned and 3 unchecked of 17) and a check that reads the Studio code. We closed an unqualified privacy claim and four gaps in the checks and tested the checks with breakages of our own. Nothing is deployed.
- Status badges for CI, markdown linting, the secret scan and the licence at the top of the README.
- The Studio practice and progress views, built on the design foundations. The practice view has an SVG keyboard and light rail with a shape for every state (disc and square for the hands, ring and hollow square for coming up, cross for wrong), Melody, Rhythm and Listen modes, falling notes on a canvas with a still page under reduced motion, loop, speed from 25 to 125 per cent, one hand at a time, a count-in and a metronome, hands-free keys and pedal, a screen reader text line with one announcement a phrase and scoring from the WebAssembly engine, where a key the engine is not sure about shows as Not judged and counts neither way. A wrong note is shown at once and taken back if the engine reads it differently. Bests set with an older engine appear under Earlier results. The progress view has the days practised (no streak counter), per piece charts with a table behind each and a per key view of the keys that went wrong. Also a Web MIDI flow with every state, input calibration, settings for display and note names, export and import of the record and a diagnostics page. The Studio also imports a MIDI file in the browser and treats the split into hands as a first guess that can be corrected and undone, works offline from a hand-written service worker with an update that is offered and never forced, installs from a manifest and has an optional link to the player's own server (pairing, sending a piece and its hands, reading sessions with honest score states). See [studio/README.md](studio/README.md).
- Melody practice in the Studio. A light strip above the on-screen keyboard shows the next note in amber with the two after it dimmed, as the hub's LEDs will. Each note is checked for pitch and timing, a wrong note is marked while the light waits on the right one and a summary shows accuracy, average timing and best streak.
- Three public-domain songs and a **Play demo** button that plays a song with a simulated player, driving the same scoring as a MIDI keyboard.
- The MELOPHOS wordmark and mark in the Studio, with the brand palette and a keyboard that fits the screen without scrolling.
- `assets/brand/linkedin/`: the logo, cover image and profile text for the [MELOPHOS LinkedIn page](https://www.linkedin.com/company/melophos/), linked from the brand README.
- An email-safe mark with outlined keys that reads on light and dark backgrounds, as an SVG source plus 256, 512 and 1000px PNGs.
- `ACCESSIBILITY.md` at the root, summarising [docs/accessibility.md](docs/accessibility.md) so the statement shows on the repository page.
- A **Research** discussion form for papers, datasets and open questions that are not an issue yet
- melophos.com in every copyright line alongside isaacadjei.me.
- Monorepo scaffold: firmware, hardware, core, server, studio, client, profiles and docs components, each self-contained with its own README and licence.
- Discussion forms for Q&A and General alongside Ideas and Show and tell.
- `assets/` folder for brand files, photos, diagrams, renders and screenshots, with a social preview card.
- Rust scoring engine that matches played notes with expected notes and scores hits, misses, wrong notes and timing.
- Instrument profile schema with profiles for 61, 76 and 88 key keyboards and a six-string guitar in standard tuning.
- Initial database schema for devices, instruments, practice sessions, note events, songs and recordings.
- Hub simulator for developing the server and Studio without hardware.
- Continuous integration for every component, markdown linting, secret scanning and publishing of each component folder to its own repository.

### Changed

- Monocypher is marked as vendored code in `.gitattributes`, so GitHub leaves it out of the language statistics. Routine tidy-up of two firmware comments.
- Routine tidy-up of the docs: the bench inventory, the owner setup and publishing steps and internal references leave the repository. The test keyboard's USB facts move to `firmware/docs/usb-midi.md`.
- The site's guards check private names by hash, so the lists no longer spell them out.
- `CONTRIBUTING.md` has a Security section pointing at SECURITY.md and security@melophos.com.
- Community files follow the [AI policy](https://github.com/melophos/.github/blob/main/AI_POLICY.md): pull requests declare AI use and issue forms ask whether AI helped. Security reports go to security@melophos.com.
- Conduct reports, security reports and general enquiries go to contact@melophos.com.
- CI keeps the firmware's compiled objects between runs, so a firmware build only recompiles what changed.
- The published component repositories credit the project's automation account for each commit. Messages and dates are unchanged.
- Tidied the contributor guide.
- The README and `docs/architecture.md` use Mermaid diagrams. The architecture doc adds a practice session walkthrough and a table of what each component has built so far. The README explains the name.
- CI tests the server and client on Python 3.12 and 3.14. 3.12 is the minimum they support and 3.14 is what the server image runs.

### Fixed

- The community privacy page said a report keeps up to 500 characters of the reported message. A report holds a link to the message and the reporter's own words.
- The browser support notes in the root and Studio READMEs agree: WebMIDI works in Chrome, Edge and desktop Firefox 108 and later (behind a site permission add-on prompt), not in Safari or Firefox for Android. The architecture status table lists the note bus ring buffer as built.
- Each publish run checks out the latest `main`, so a push event that arrives late can no longer publish stale history to the component repositories.
- The pull request template's links and two support answers now match the project and current browser support.
