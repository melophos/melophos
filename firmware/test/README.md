# Firmware tests

Unity tests for the libraries in [`../lib/`](../lib/), run on the development machine:

```bash
pio test -e native             # every suite but test_release and test_pins_bringup
pio test -e native-sanitize    # the same under AddressSanitizer and UndefinedBehaviorSanitizer
pio test -e native-release     # the release configuration: no plain MQTT
pio test -e native-tsan -f test_threads -f test_ddp   # ThreadSanitizer on the two thread tests
MELOPHOS_FUZZ_SECONDS=60 pio test -e native-sanitize -f test_fuzz
```

Fakes for the clock, flash (with a power cut at any step), LED strip, USB power and port, Bluetooth, MQTT client, firmware slot and fetcher are in [`support/fakes.h`](support/fakes.h).

| Test | Covers |
| --- | --- |
| `test_keymap` | Black-key detection, per-key and strip mapping, range checks, offsets on per-key bars and strips, reversed bars and strips, a black lowest key, the clamp at a black highest key, middle C and the black keys by the ends, the 61 and 76 key profiles on a strip and per key and every shipped keyboard profile through the parser |
| `test_fretmap` | Every string and fret for a note, serpentine and reversed grids with an offset, open strings and the shipped guitar profile |
| `test_console` | The serial commands: every existing reply, tempo, window and count-in bounds, the lesson loader (a note twice in a step, a tick of any length, 1 step), the score at the end, the notice when a new mode stops a lesson, a line with a NUL byte, a fretboard refused as the active profile, the profiles read again after a factory reset and the start-up notice for an active profile that cannot be read |
| `test_notebus` | Event ordering, overflow handling and the dropped-event counter |
| `test_profile` | Profile validation and limits, every file in `profiles/invalid` against its expected message, storage and its power cuts, the wear figures, the cached active profile and the Studio commands |
| `test_practice` | The three modes, count-in notes (free only until the first step's window opens), the lights without colour, the approach dot on a reversed bar and at the end of the bar and of the frame, the flash-rate limit, the current ceiling and the press-to-light timing |
| `test_audiogate` | Audio refused without the DC inlet, allowed with it, switched off when it goes |
| `test_guard2` | The three outputs as one frame (the ceiling is a total, the flash limits count across outputs, a 150 light strip cannot put the total over any ceiling, the floor edge at 511 mA, the estimate after the floor never over the ceiling) and the strip-level limit (30 falls and 2 large luminance rises over any second, summed across groups), scaling inside the guard, the re-show on a ceiling change, with an independent meter. Mutations of the thresholds and of `pending()` fail it |
| `test_encoder` | The encoder's quadrature decoder (every sample sequence up to 9 steps against an oracle) and the debounced switch with press and long press. Awaits a board |
| `test_buzzer` | The buzzer driver: off by default, longest sound, least gap, duty limit, never driven when a build claims the pin for JTAG. Awaits a board |
| `test_guard3` | An independent check of the guard written from the documents: the limits as plain numbers and the ceiling worked out from the supply setting, audio and inlet, at full brightness with the ceiling changing every pass and going to 0. Awaits a board |
| `test_clock` | The SNTP guard: build-time floor, a large jump held until a second answer agrees, the backlog kept meanwhile |
| `test_pins_bringup` | The classic ESP32 pin set and bench-supply rule (`native-bringup`) |
| `test_guard` | The flash limit at the sink driven from every input at 20 Hz, the current ceiling, the supply rating, the audio ceiling and the rail backstop |
| `test_netctl` | The network task's decisions against a model of the server: pairing, the broker only after the claim, the boot counter, the hourly cap across restarts, unclaim |
| `test_inlet` | The DC inlet rule: latched at start-up, dropped only under 3.0 V, SENSE_VIN as the authority and what an absent inlet turns off |
| `test_pins` | `melophos_config.h` against the hub board's pin table, line for line |
| `test_reset` | Factory reset erases the identity, profiles and the saved session and keeps the counters |
| `test_threads` | The queue and the status driven from two threads (run it under `native-tsan`) |
| `test_edge_cases` | Hostile and awkward cases across the modules: a malformed MQTT byte, odd profile shapes, a clock that is not at zero, small order keys, the boot counter's log and more |
| `test_midi` | The byte parser, USB-MIDI packets and Bluetooth MIDI framing |
| `test_usbhost` | Power cycling, enumeration time-outs, rejection and overcurrent |
| `test_blemidi` | Guide lights in, played notes out and the connection rules |
| `test_status_inputs` | `ble_midi` in the status inputs: the golden status with it and without it. The status is encoded from the Bluetooth link at every step of a host's life |
| `test_publish` | Topics, payloads against golden files, the offline queue, the link and the boot counter |
| `test_ota` | Every refusal of a manifest and an image, the strict parsing of the update address, the version scheme and the marker the signing tool reads, the trial and rollback machine and its power cuts. The cross-check with the signing tool runs only under `tools/check_signing.sh`, which makes it fail rather than skip if its fixture is missing |
| `test_monocypher` | Known answers for the vendored Monocypher on long input. The RFC 8032 TEST 1024 signature over a 1023-byte message passes the call the hub makes. SHA-512 of long messages, fed in pieces as an update is, matches RFC 6234's published digests and a digest from two other implementations |
| `test_mqttwire` | MQTT packets byte for byte, the client, keep-alive, the broker's faults and the command subscription (SUBSCRIBE, SUBACK and a QoS 0 PUBLISH on the hub's own topic only) |
| `test_hubcmd` | Profile commands over MQTT: the framing, the expiry window, a repeated id, the ack, the one-slot mailbox and the link that subscribes and sends the replies in the pace |
| `test_identity` | Provisioning, validation, factory reset, pairing and certificate dates |
| `test_pairing_reply` | How the hub treats a device reply it cannot read in full, an answer other than 200 and a server_time it cannot use. A reply cut at any byte changes nothing and passes on no time, on the poll, the check after a restart and the time check alike. The hub keeps asking, starts over when its code expires and the network task says why once a minute. The broker is tried only once a reply is read in full. A new identity after a paired hub shows no claimant until the new claim. server_time is taken only from 1 up to 2^53 |
| `test_provision` | The provisioning parser's optional words: a port or a Wi-Fi password left out takes its default, one too long to read or with a quote left open is refused with a message and changes nothing |
| `test_outbox` | The last session across a power cut, with a cut at every step and the wear figures |
| `test_release` | That a release build refuses plain MQTT (built by `native-release` only) |
| `test_jsonlite` | The JSON reader: every limit at its edge, flat paths and container events, a key given twice at any depth, empty and dotted keys, escapes and control characters, leading zeros, exponents and hostile input |
| `test_textout` | The text writer: an exact fit, no write past the buffer at any size, strings escaped whole, after an overflow a prefix of the whole text, the limits of a long long and rewind |
| `test_store` | The profile store's limits and active pointer: the save burst and its refill, the switch limit, refusals that leave both limits alone, a failed write that still counts, the wait in words, the 49.7 day wrap of the millisecond counter, a remove whose pointer clear fails, a pointer at start-up to a profile that cannot be read, was removed or has no record, a day of switches with removes and the list and switch replies for a profile that cannot be read |
| `test_ddp` | The DDP sender for room lights: packets byte for byte, a long frame split with push on the last packet only, sequence numbers given back by an abandoned frame, out-of-range arguments that write nothing, colours and brightness against the vectors shared with the server and the on and off switch read from a second thread (run it under `native-tsan` too) |
| `test_pitch` | The pitch detector on synthetic samples at 44.1 and 48 kHz: accuracy across the guitar range, a weak fundamental, the ends of the range and tones past them, plucked notes in white noise, silence and a DC offset under the gate, refused rates and a note change at two hops. Awaits a board |
| `test_fuzz` | Time-boxed fuzzing of every parser |

Other checks, run from the firmware folder:

```bash
python ../profiles/check_profiles.py     # profiles and the invalid corpus against the schema
python test/contract_check.py            # the hub against the server: golden MQTT messages, pairing replies, room light colours
python test/test_contract_check.py       # the check's own tests and the room light vectors rebuilt from wled.py
tools/check_signing.sh                   # the signing tool against the device's verifier
python -m unittest installer/test_make_manifest.py
tools/ota_compile.sh                     # compiles the Wi-Fi update glue with a throwaway secrets.h
```

CI runs all of these. It installs its Python tools at the exact versions in [`../tools/requirements-ci.txt`](../tools/requirements-ci.txt).
