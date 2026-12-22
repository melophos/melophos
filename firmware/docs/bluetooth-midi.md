# Bluetooth MIDI

The hub appears as a Bluetooth MIDI device through NimBLE, so a host such as Synthesia can light the guide LEDs and the Studio can talk to it. Status: builds for the board, framing and connection logic tested on the host, awaits a board.

## Directions

| Direction | What happens |
| --- | --- |
| In | A host's note on and note off set guide lights. They are guides and never count as played notes, so they do not enter the session. All notes off, a disconnect and a new connection clear them, so a lost note off cannot leave a light stuck |
| Out | The notes the player presses go back to the host as MIDI input, on the trusted host's own connection and never to a device waiting beside it. Up to 8 wait in a queue and the oldest is dropped and counted when it is full. A packet holds at most 3 notes (13 bytes) so it fits the default 23 byte payload |

The standard service is `03B80E5A-EDE8-4B33-A751-6CE34EC4C700` with the characteristic `7772E5DB-3868-4112-A1A9-F2669D106BF3`.

## Tested on the host

Packet framing with timestamps and running status (with and without a timestamp byte), a sysex that spans packets, packets with no header or no timestamp, null and short packets, 20 000 random packets, the connection state machine (connection handle 0 and the no-handle value included), a subscribe made while a device waits, a lost disconnect, a connect on a handle still held, a new device taking the trusted host's place, when the hub advertises on every path (with a refused start or stop asked for again), played notes going to the trusted connection only, the check after lost events, random connection events, a retry when the stack is busy, the round trip of an encoded note and the size of the advert and scan response. `test_status_inputs` encodes the status at every step of a host's life and checks `ble_midi` against the golden status line.

Inside one packet a running-status message may leave out its timestamp byte and then shares the timestamp of the message before it, as the BLE-MIDI 1.0 specification allows. The first message after the header must still carry a timestamp and running status ends with the packet. A system common message keeps running status in force, but the running-status message after it needs its own timestamp. A running-status message may also leave out its timestamp after a real-time message and after a sysex that opened and closed in the same packet: Android's own encoder writes it that way and BlueZ and Windows read it the same way. A real-time byte may sit inside a sysex, never inside another message. Any other status byte inside a sysex ends it, as in MIDI 1.0. The cut sysex counts as malformed and the status byte is read as itself. A packet that breaks one of these rules counts once as a bad packet: the message that broke it is not played and reading picks up again at the packet's next timestamp byte. The parser is checked against a reference reading of these rules on every packet of up to six bytes over two small alphabets and up to five bytes over a third, from five starting points (3 183 175 packets), plus 105 279 random packets and 100 000 packets a conforming sender could build.

## Advertising and status

A legacy advert holds 31 bytes. The flags and the 128 bit service UUID take 21 of them, so the name "MELOPHOS Hub" (14 bytes with its field header) goes in the scan response. At start-up the glue builds both packets itself and checks every step, down to each packet having the size the host tests expect. If a step fails it prints `ble: the advert could not be set up` on serial.

The hub advertises only while it can take a device:

| State | Advertising |
| --- | --- |
| Nothing connected | Yes |
| A host connected, pairing closed | No, so strangers cannot even try to connect |
| A host connected, pairing open, nobody waiting | Yes, so one new device can join beside the host |
| A device waiting for `ble accept` | No: one device waits at a time |

A connection stops a legacy advert by itself (Bluetooth Core, Vol 4 Part E, 7.8.9), so the link counts each connect as a stop and asks the stack only for what is left to change. A start or stop the stack refuses is asked for again on the next pass. The pairing window closes on the first pass after its two minutes.

Two links at once (the host and one waiting device) fit the configured limits. NimBLE-Arduino 2.5.2 allows three connections (`CONFIG_BT_NIMBLE_MAX_CONNECTIONS`). At start-up it sizes the ESP32-S3 controller for those three plus one advert and one scan (`ble_max_act`) and gives the classic ESP32 controller the same three connections. That is read from the library source and has not been seen on a board.

The status topic lists `ble_midi` among the inputs while a trusted host is connected on an encrypted link. The main loop hands the link's state to the inputs on every pass (`setBleMidiActive(ble.active())` in `src/main.cpp`, which runs only on the board). The status goes out on connect and every 60 seconds ([protocol](../../docs/protocol.md)), so `ble_midi` appears or goes up to a minute after the host does.

## Who may write

Pairing is Just Works, so any device nearby could bond inside the pairing window. The Bluetooth stack also stores a bond the moment a device pairs and keeps it across restarts, whatever the owner decides. So the stack's "bonded" is not trusted. The hub keeps its own list of accepted devices (at most four) by identity address, the address a bond resolves to, so a phone that changes its random address is still the same device. The list is stored in flash. A factory reset clears it at once: the list in memory goes too, the hub ends the link of any device it trusted or had waiting and the stack deletes every bond it holds. So a later `ble pair` and `ble accept` cannot write a wiped host back.

- A device not on the list is never trusted, on any connection. While pairing is open and nobody else is waiting it is WAITING: none of its writes is applied or queued until the owner sends `ble accept` on serial (the button once the board exists). The hub prints its address and the whole seconds left before the pairing window closes. The window's two minutes count from `ble pair`, not from the connect, so `ble accept` must come before that time runs out. A host usually subscribes to notifications while it waits: that choice is kept and applied when the owner accepts it, so played notes flow without a reconnect.
- Writes from a waiting or refused link are dropped. Its disconnect never touches the accepted host's link or lights.
- A refused device has its bond queued for deletion as it connects. A waiting device's bond is deleted by its identity address when it disconnects or when the window closes without an accept. At start-up every bond the stack holds for a device not on the list is deleted. No path deletes the bond of an accepted device. A waiting device that comes back on the handle it held (its disconnect lost on the way) keeps its bond and waits again, but only if its connect is handled before the next pass asks the stack about that handle. If the check comes first the device counts as disconnected and its bond is deleted, so it has to pair again.
- One host is trusted at a time. A device the owner accepts takes the place of the host connected before it, as does another accepted device that connects. The hub ends the old link so it does not linger unheard. Its disconnect arrives later and changes nothing.
- The radio events reach the main loop through a queue of 16 that drops them when it is full. So on every pass the hub also asks the stack whether the trusted and waiting links are still there. A link that has gone is handled as its lost disconnect would have been: the lights clear, `ble_midi` leaves the status and the hub advertises again unless a device is waiting.
- Each event the full queue turns away is counted. The next pass prints `ble: N radio events were lost` on serial and compares the link with every connection the stack holds. The writes still in the queue on that pass are dropped as well: they could come from a stranger who took a known handle, so none is applied before the comparison. A trusted link the stack reports as not encrypted starts again as a new link (lights cleared, not subscribed) until its own pairing is reported, since another accepted device can take the host's handle in the same stall. A connection the hub never heard of is ended, since its connect was lost and it was never checked against the list. The same pass ends a connection on the trusted handle whose identity is not on the list (the host left and a stranger took its handle while both events were lost) and its bond goes. It also ends a connection on the waiting handle whose identity is not the waiting device's, unless the stack reports a pairing the hub had not heard of yet. In that one case the identity is read back as that device's own: a device that waited unpaired, left and was replaced by a stranger who paired inside the same stall is taken for the first device. The owner sees no new line for it. A device that connects in the moment between the hub reading its queue and that comparison is ended the same way and has to connect again. A pairing whose event was lost is read back with the identity address the stack resolved. The advert is set again. A lost subscribe cannot be read back, so that host has to subscribe again (a reconnect does it). A lost unsubscribe cannot be read back either, so played notes keep going to that host: NimBLE-Arduino 2.5.2 sends a notification to one connection without checking its subscription and has no call that reads it back. A lost write from the host is not replayed either, so a lost note off can leave a light lit until the host's next all notes off or a reconnect. A lost write that ended a sysex no longer costs the host's later notes: the MIDI parser ends a sysex at any status byte that is not real-time, so the next note ends it, counts it as malformed and is played.
- `ble pair` and `ble accept` come from the main loop and act on the link at once, so a full queue cannot lose them.

The rules are host tested (`test_blemidi`, with the status in `test_status_inputs`). The NimBLE glue (`src/ble_midi_esp.cpp`) is compile-only. It reads the connection handles and identity addresses, asks the stack whether a link is still up (`ble_gap_conn_find`), ends a replaced link (`ble_gap_terminate`), deletes bonds, starts and stops the advert and sends each packet to one connection handle. After lost events it lists the connections by asking `ble_gap_conn_find` about every handle, because NimBLE-Arduino 2.5.2 has no locked call that lists them.

## Not tested: needs a board

Pairing, range, timing and the real stack. Bring-up checklist:

1. Pair with macOS in Audio MIDI Setup, with Windows 11 and with iOS (from an app that lists Bluetooth MIDI devices). Check that all three list the hub by name and that `ble: the advert could not be set up` does not appear on serial at start-up.
2. Check that every host bonds with Just Works (no pairing code) and that reads and writes work only once the link is encrypted, since the characteristic requires it.
3. Send notes from Synthesia and check that the right guide LEDs light.
4. Check that played notes arrive in Synthesia as MIDI input.
5. On each of the three hosts: after `ble accept`, check that played notes arrive without reconnecting. Then send a chord from the host (hosts pack the notes of a chord with running status) and check that every key of the chord lights.
6. Walk away until the link drops and confirm that the lights clear and the hub advertises again.
7. Check that `ble_midi` appears in the status inputs once the host is accepted and encrypted. Check that it goes once the host disconnects. The status goes out every 60 seconds, so allow up to a minute either way.
8. Connect a device while pairing is closed and check that the hub refuses it and can still be found afterwards.
9. With a host connected and pairing closed, scan from a phone and check that the hub is not listed. Disconnect the host and check that it is listed again.
10. With a host connected, send `ble pair` and check that a second device can find the hub and connect while the host stays connected. Check that the hub drops out of the scan list once that device waits. Accept it and check that the first host's link ends and that played notes go only to the new host.
11. Send `ble pair`, wait a minute, then connect a new device. Check that the line it prints gives the seconds left in the window (under 60) rather than two minutes.
12. Flood the hub with writes from a host (a dense MIDI file at full speed) and watch serial for `ble: N radio events were lost`. If it appears, check that the host stays connected and that `ble_midi` stays in the status.
13. Measure the latency with a logic analyser and compare with the Bluetooth budget (under 23 ms) in [practice-modes.md](practice-modes.md).
14. Check that the radio and Wi-Fi share the antenna without dropping notes.
15. Check a write longer than 64 bytes: the glue cuts it and the parser counts the damage.
16. Accept five hosts one after another, then check that the first is still refused and the other four still connect without pairing again (the stack is built to keep five bonds: four accepted hosts and one waiting device).
17. With an accepted host connected, send `factory-reset`. Check that the host is disconnected at once and that it cannot connect again until it pairs through `ble pair` and `ble accept`, without a restart in between.
