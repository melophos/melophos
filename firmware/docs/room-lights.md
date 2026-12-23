# Room lights over DDP

The hub can light a room controller such as WLED straight from the notes it reads, over DDP (the [Distributed Display Protocol](http://www.3waylabs.com/ddp/)) on UDP port 4048. This is how room lights reach 50 ms ([ADR 12](../../docs/decisions.md#adr-12-the-hub-sends-the-room-light-stream)): the hub reads every note first, while the server gets notes in 250 ms batches. Status: the packet encoder, the frame sender, the refresh that keeps a held note lit, the colour mapping and the rule that turns the stream on are in [`lib/ddp`](../lib/ddp) and tested on the host. It is off by default. Nothing in the hub's main loop calls it yet. The UDP socket and the controller address setting are board glue that is not written. Awaits a board and a controller.

## Turning it on

Two things must both be true, checked by `followRoomLights` in `lib/ddp`:

1. The active profile asks for it with `"room_lights": {"ddp": true}` ([profiles/README.md](../../profiles/README.md)). A profile without the field, with `false` or with an empty object keeps the stream off. The setting is kept in flash in bit 2 of the profile's flags byte. A profile saved by an older build reads back with the stream off.
2. The owner has given the hub the controller's address. A profile copied from another home therefore never sends to an address on its own.

The board glue calls `followRoomLights` at start-up, after every profile change and when the address is set or cleared. A switch to a profile without the setting stops the stream at once. `test_ddp` covers the rule and a profile turning it on and off. `test_profile` covers reading the field, keeping it in flash and an old record. The server's WLED integration ([docs/integrations.md](../../docs/integrations.md#wled)) should not drive the same controller while the hub streams to it.

## Packets

Each packet is a 10 byte header followed by up to 1 440 bytes of RGB data:

| Byte | Field | Value the hub sends |
| --- | --- | --- |
| 0 | Flags `VVxTSRQP` | `0x40` (version 1), `0x41` on the last packet of a frame (push) |
| 1 | Sequence | 1 to 15, then back to 1. 0 is never sent with data |
| 2 | Data type `CRTTTSSS` | `0x0B`: standard type, RGB, 8 bits a channel |
| 3 | Destination | 1, the default output device |
| 4 to 7 | Offset in bytes | Most significant byte first |
| 8 to 9 | Length in bytes | Most significant byte first |

A frame longer than 1 440 bytes (480 lights) is split into several packets. Each packet holds whole lights and only the last one carries push. The specification uses push to tell a display to show the frame it has gathered, so a controller that follows it changes the whole frame at once. 1 440 bytes of data plus the header make 1 450 bytes of UDP payload. That is under the 1 472 bytes a 1 500 byte link carries, so a packet is never fragmented. The sender takes frames of up to 4 096 lights, which is 9 packets.

If a send fails, the rest of that frame is not sent and its push never goes out. The frame's sequence numbers are given back, so the next frame carries on from the last push as if the failed one had never started. The one exception is a frame whose first packet went out and whose second failed: that first packet keeps its number. Otherwise the next frame's first packet would follow it with the same number and the same header, which a receiver may drop as a duplicate.

## Colours

A note's colour is its pitch class around the hue wheel with C as red. Its brightness is twice its velocity with a floor of 8. These are the server's own WLED values from [`server/app/integrations/wled.py`](../../server/app/integrations/wled.py). The shared vectors are in [`test/data/wled_vectors.txt`](../test/data/wled_vectors.txt): the 12 pitch classes plus 5 other notes for colour, every velocity from 0 to 127 for brightness. [`test/make_wled_vectors.py`](../test/make_wled_vectors.py) rebuilds the file from `wled.py`. `test_ddp` checks the hub against it. [`test/contract_check.py`](../test/contract_check.py) checks the server against it. If either side changes, one of the two fails.

DDP has no brightness field, so the hub scales each colour by the note's brightness itself, rounded to the nearest step (`(c * b + 127) / 255`). A note-off (velocity 0) clears the frame on the hub. The server's JSON path has no note-off of its own.

## What a stock WLED does with a frame

This is read from the source of WLED v16.0.1. None of it has been seen on a controller yet.

The same note looks different over JSON and over DDP. WLED multiplies realtime data, DDP included, by its own master brightness unless "Force max brightness" is on (Sync Interfaces, Realtime). That setting is off by default. The master brightness is 128 after a power-up unless the owner changed the default. After that it is the last value set through WLED's app or its JSON API. So with the default settings a DDP note is scaled twice and at 128 shows at about half the brightness the hub chose.

Gamma differs too. WLED gamma corrects the colours it gets over its JSON API ("Use Gamma correction for color" under LED & Hardware, on by default with a gamma of 2.2). It leaves realtime data alone while "Disable realtime gamma correction" (Sync Interfaces, Realtime) is on, which is the default. Gamma leaves a channel at 0 or 255 where it is, so C, D, E, F sharp, G sharp and A sharp match. The other six colours have one channel at 127. The JSON path shows that channel at 55 and DDP shows it at 127, so those six do not match.

Two settings should make the paths match, to within a step of rounding: "Force max brightness" on and "Use Gamma correction for color" off, so that neither path applies gamma. An owner who wants to keep colour gamma needs realtime gamma on ("Disable realtime gamma correction" off) plus "Use Gamma correction for brightness" on, which WLED itself marks as not recommended. "Force max brightness" stays on in that set-up too.

Over DDP, WLED also:

- leaves realtime mode 2.5 s after the last packet (Timeout, Sync Interfaces) and goes back to its own effect, so a note held for longer needs its frame sent again. The refresh in `lib/ddp` is for that: see [Keeping a held note lit](#keeping-a-held-note-lit)
- shows every packet as it arrives until it has seen a push, so the first frame after it enters realtime mode can change in parts
- drops a packet whose sequence number is one of the four before the last push it showed, when "Skip out-of-sequence packets" is on (off by default). A frame that started two or more numbers further on, as one would after a failed frame, could lose its later packets and its push. This is why the sender gives back the numbers of a failed frame. `test_ddp` checks it against a model of that receiver, from every starting number with each packet of a frame failing in turn.

## Keeping a held note lit

WLED leaves realtime mode once no packet has come for its realtime timeout and goes back to its own effect. 2.5 s is WLED's default for that timeout (`realtimeTimeoutMs` in `wled.h` of v16.0.1, Timeout under Sync Interfaces, which the owner can set from 100 ms to 65 s). If a frame went out only when a note changed, a key held for longer would go dark on the wall while it was still down.

`DdpRefresher` in [`lib/ddp`](../lib/ddp) holds the last frame the render loop showed:

- A lit frame (any channel above 0) goes out again once a second while it is unchanged. With the loop ticking at least every 100 ms, each refresh lands within 1.1 s of the one before, so the next is still inside the 2.5 s if one is lost.
- A cleared frame goes out once and is then left, so the controller goes back to its own effect 2.5 s after the last note ends. The server's DDP sender follows the same two rules.
- A refresh is an ordinary frame to the sender. It takes the next sequence numbers, is split and pushed like any frame and gives its numbers back if a send fails. A failed refresh is tried again a second later, not on every pass.
- Nothing goes out while the sender is off. When it is turned on again, a held lit frame goes out at the next tick.
- The wrap of the millisecond counter at 2^32 (after about 49.7 days) does not change the timing.

`test_ddp` drives it with a test clock. The 2.5 s figure comes from the WLED source: neither the timeout nor the refresh has been tried on a controller.

Nothing calls the refresher yet. The render loop, once it is written, must:

1. Make one `DdpRefresher` for the `DdpSender`, as a static object, since it keeps a copy of up to 12 288 bytes.
2. Give each new frame to `show(frame, bytes, millis())`, never straight to `DdpSender::sendFrame`. A frame sent around the refresher would be followed a second later by the older frame it still holds.
3. Call `tick(millis())` on every pass, at least every 100 ms, from the same task as `show()`. Only `setEnabled()` may come from another task.
4. Give `show()` and `tick()` the same millisecond counter.

## Not tested: awaits a board and a controller

The UDP send, the setting and the main loop wiring (which notes make a frame, the calls to `show()` and `tick()`) are not written, so nothing here has reached a controller. Bring-up checklist:

1. Write the board's UDP send (`DatagramPort`) and the setting that gives the controller's address. Call `followRoomLights` at start-up, after a profile change and when the address changes. Check that nothing is sent while the profile does not ask for it or no address is set.
2. Send a 481 light frame to a WLED with at least 481 lights. Check in a packet capture that it goes out as two packets, offsets 0 and 1 440, with push only on the second. Check that the whole strip changes at once.
3. Play one note over JSON and then over DDP, with "Force max brightness" off and then on. Check that turning it on removes the second scaling.
4. Compare the six colours with a channel at 127 over both paths, with realtime gamma correction disabled and then enabled. Record which settings make the two paths match on the controller.
5. Note the controller's Timeout setting. Hold a note for 10 s with the refresh wired in and check that it stays lit for as long as the key is down. Release it and check that WLED goes back to its own effect about 2.5 s later. Record both on the controller.
6. Measure the time from a key press to the light changing. Issue #33 asks for under 50 ms over DDP. Nothing has been measured.
