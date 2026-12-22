#include <unity.h>

#include "../support/fakes.h"
#include "blemidi.h"
#include "hub.h"

using namespace melophos;

void setUp() {}
void tearDown() {}

static const uint8_t kOn60[] = {0x80, 0x80, 0x90, 60, 100};
static const uint8_t kOff60[] = {0x80, 0x80, 0x80, 60, 0};

static PeerAddr addr(uint8_t last, uint8_t type = 0) {
    PeerAddr a;
    a.bytes[0] = 0xC0;
    a.bytes[5] = last;
    a.type = type;
    return a;
}

// brings the host 1 to the accepted state the way the owner would: pairing open, connect, accept
static void acceptHost(BleMidiLink &link, uint16_t handle, const PeerAddr &a, uint32_t at) {
    link.openPairing(at);
    TEST_ASSERT_TRUE(link.onPeerConnect(handle, a, at + 1) == BleMidiLink::Peer::Waiting);
    link.onPeerEncrypted(handle);
    TEST_ASSERT_TRUE(link.acceptWaiting());
}

void test_synthesia_notes_light_and_clear_the_guides() {
    FakeBlePort port;
    GuideSet guides;
    BleMidiLink link(port, guides);
    link.begin();
    TEST_ASSERT_EQUAL(1, port.starts);
    link.onConnect();
    link.onEncrypted(true);
    link.onReceive(kOn60, sizeof kOn60, 0);
    TEST_ASSERT_TRUE(guides.test(60));
    link.onReceive(kOff60, sizeof kOff60, 1);
    TEST_ASSERT_FALSE(guides.test(60));
}

void test_a_lost_note_off_cannot_leave_a_light_stuck() {
    FakeBlePort port;
    GuideSet guides;
    BleMidiLink link(port, guides);
    link.onConnect();
    link.onEncrypted(true);
    link.onReceive(kOn60, sizeof kOn60, 0);
    uint8_t allOff[] = {0x80, 0x80, 0xB0, 123, 0};
    link.onReceive(allOff, sizeof allOff, 1);
    TEST_ASSERT_FALSE(guides.test(60));
    link.onReceive(kOn60, sizeof kOn60, 2);
    link.onDisconnect();
    TEST_ASSERT_FALSE(guides.test(60));
    TEST_ASSERT_EQUAL(1, port.starts);  // advertising again so the next host can connect
    link.onReceive(kOn60, sizeof kOn60, 3);  // data after the link is gone is ignored
    TEST_ASSERT_FALSE(guides.test(60));
}

void test_guides_reach_the_engine_as_guide_cues_in_every_mode() {
    GuideSet guides;
    guides.set(64, true);
    PracticeEngine engine;
    engine.setExternalGuides(&guides);
    CueList list;
    engine.collect(0, list);  // mode Off: free play
    TEST_ASSERT_EQUAL(1, (int)list.count);
    TEST_ASSERT_TRUE(list.cue[0].role == LightRole::Guide);
    TEST_ASSERT_EQUAL(64, list.cue[0].note);
    guides.set(200, true);  // out of range is ignored by the set
    TEST_ASSERT_FALSE(guides.test(200));
}

void test_played_notes_go_back_as_midi_input() {
    FakeBlePort port;
    GuideSet guides;
    BleMidiLink link(port, guides);
    acceptHost(link, 1, addr(1), 0);
    link.queueOut(NoteEvent{1000, 60, 90, 0, NoteSource::UsbMidi});
    link.pump();
    TEST_ASSERT_EQUAL(0, (int)port.sent.size());  // not subscribed yet: nothing is sent
    link.onPeerSubscribe(1, true);
    link.queueOut(NoteEvent{1000, 60, 90, 0, NoteSource::UsbMidi});
    link.queueOut(NoteEvent{1010, 60, 0, 0, NoteSource::UsbMidi});
    link.pump();
    TEST_ASSERT_EQUAL(1, (int)port.sent.size());
    TEST_ASSERT_EQUAL(1, port.sentTo[0]);  // on the host's own connection
    TEST_ASSERT_EQUAL(9, (int)port.sent[0].size());  // header and two 4 byte messages
    // what the host receives parses back to the same notes
    BleMidiParser p;
    CollectSink s;
    p.feedPacket(port.sent[0].data(), port.sent[0].size(), 0, s);
    TEST_ASSERT_EQUAL(2, (int)s.notes.size());
    TEST_ASSERT_EQUAL(60, s.notes[0].note);
    TEST_ASSERT_EQUAL(0, s.notes[1].velocity);
}

void test_out_queue_is_bounded_and_a_busy_stack_is_retried() {
    FakeBlePort port;
    GuideSet guides;
    BleMidiLink link(port, guides);
    acceptHost(link, 2, addr(2), 0);
    link.onPeerSubscribe(2, true);
    port.accept = false;
    for (int i = 0; i < 50; i++) {
        link.queueOut(NoteEvent{(uint32_t)i, (uint8_t)(40 + i % 40), 80, 0, NoteSource::UsbMidi});
        link.pump();
    }
    TEST_ASSERT_EQUAL(50 - 8, (int)link.outDropped());
    port.accept = true;
    int guard = 0;
    while (port.sent.size() < 3 && guard++ < 10) {
        link.pump();
    }
    TEST_ASSERT_EQUAL(3, (int)port.sent.size());  // 8 queued, 3 per packet: 3 + 3 + 2
    size_t total = 0;
    for (auto &p : port.sent) {
        TEST_ASSERT_TRUE(p.size() <= 13);  // within a 20 byte payload
        total += (p.size() - 1) / 4;
    }
    TEST_ASSERT_EQUAL(8, (int)total);
    for (uint16_t h : port.sentTo) {
        TEST_ASSERT_EQUAL(2, h);
    }
}

void test_a_stranger_cannot_write_guide_lights_and_pairing_is_a_short_deliberate_window() {
    FakeBlePort port;
    GuideSet guides;
    BleMidiLink link(port, guides);
    TEST_ASSERT_FALSE(link.acceptConnection(false, 1000));   // not bonded and pairing is closed
    TEST_ASSERT_TRUE(link.acceptConnection(true, 1000));     // a bonded phone is fine
    link.openPairing(5000);                                  // the owner asked for it
    TEST_ASSERT_TRUE(link.acceptConnection(false, 5000 + PairingWindow::kOpenMs - 1));
    TEST_ASSERT_FALSE(link.acceptConnection(false, 5000 + PairingWindow::kOpenMs));  // it closes by itself
    // an unencrypted link can connect (to pair) but its writes light nothing
    link.onConnect();
    link.onReceive(kOn60, sizeof kOn60, 0);
    TEST_ASSERT_FALSE(guides.test(60));
    link.onEncrypted(true);
    link.onReceive(kOn60, sizeof kOn60, 1);
    TEST_ASSERT_TRUE(guides.test(60));
    link.onDisconnect();
    TEST_ASSERT_FALSE(link.encrypted());
}

void test_a_newly_bonded_device_waits_for_the_owner_and_cannot_disturb_the_real_host() {
    FakeBlePort port;
    GuideSet guides;
    BleMidiLink link(port, guides);
    acceptHost(link, 1, addr(1), 1000);
    link.onPeerReceive(1, kOn60, sizeof kOn60, 1001);
    TEST_ASSERT_TRUE(guides.test(60));
    // a stranger bonds inside a window the owner opened
    link.openPairing(2000);
    TEST_ASSERT_TRUE(link.onPeerConnect(2, addr(2), 2001) == BleMidiLink::Peer::Waiting);
    link.onPeerEncrypted(2);  // Just Works pairing completed: still only waiting
    uint8_t strangerNote[] = {0x80, 0x80, 0x90, 70, 100};
    link.onPeerReceive(2, strangerNote, sizeof strangerNote, 2002);
    TEST_ASSERT_FALSE(guides.test(70));
    link.queueOut(NoteEvent{2003, 61, 90, 0, NoteSource::UsbMidi});
    TEST_ASSERT_EQUAL(0, (int)link.outDropped());
    // its disconnect does not touch the real host's link or lights and its bond is deleted at once
    link.onPeerDisconnect(2);
    TEST_ASSERT_TRUE(guides.test(60));
    TEST_ASSERT_TRUE(link.encrypted());
    PeerAddr gone;
    TEST_ASSERT_TRUE(link.takeBondToDelete(gone));
    TEST_ASSERT_TRUE(gone == addr(2));
    TEST_ASSERT_FALSE(link.takeBondToDelete(gone));
    // a second stranger while one waits and one with the window closed, are refused (and their bonds deleted)
    link.openPairing(3000);
    TEST_ASSERT_TRUE(link.onPeerConnect(3, addr(3), 3001) == BleMidiLink::Peer::Waiting);
    TEST_ASSERT_TRUE(link.onPeerConnect(4, addr(4), 3002) == BleMidiLink::Peer::Refused);
    TEST_ASSERT_TRUE(link.takeBondToDelete(gone));
    TEST_ASSERT_TRUE(gone == addr(4));
    // the owner does not confirm: when the window closes the waiting device is dropped and its bond deleted
    TEST_ASSERT_FALSE(link.expireWaiting(3000 + PairingWindow::kOpenMs - 1));
    TEST_ASSERT_TRUE(link.expireWaiting(3000 + PairingWindow::kOpenMs));
    TEST_ASSERT_EQUAL(BleMidiLink::kNoHandle, link.waitingHandle());
    TEST_ASSERT_TRUE(link.takeBondToDelete(gone));
    TEST_ASSERT_TRUE(gone == addr(3));
    TEST_ASSERT_TRUE(guides.test(60));
}

void test_the_owner_confirms_a_waiting_device_and_only_then_its_writes_count() {
    FakeBlePort port;
    GuideSet guides;
    BleMidiLink link(port, guides);
    link.openPairing(0);
    TEST_ASSERT_TRUE(link.onPeerConnect(7, addr(7), 10) == BleMidiLink::Peer::Waiting);
    link.onPeerEncrypted(7);
    link.onPeerReceive(7, kOn60, sizeof kOn60, 15);
    TEST_ASSERT_FALSE(guides.test(60));  // not before the owner says yes
    TEST_ASSERT_TRUE(link.acceptWaiting());
    TEST_ASSERT_EQUAL(7, link.trustedHandle());
    TEST_ASSERT_TRUE(link.takeAcceptedChanged());
    link.onPeerReceive(7, kOn60, sizeof kOn60, 20);
    TEST_ASSERT_TRUE(guides.test(60));
    TEST_ASSERT_FALSE(link.acceptWaiting());
    uint8_t other[] = {0x80, 0x80, 0x90, 71, 100};
    link.onPeerReceive(99, other, sizeof other, 30);
    TEST_ASSERT_FALSE(guides.test(71));
}

// a gap: the stack stores a bond before `ble accept`, so after a restart (or for a phone that uses a
// random address) a bond the owner never accepted comes back. Only the hub's own list counts
void test_a_bond_the_owner_never_accepted_is_not_trusted_after_a_restart_or_with_a_random_address() {
    FakeBlePort port;
    GuideSet guides;
    {
        BleMidiLink first(port, guides);
        first.openPairing(0);
        TEST_ASSERT_TRUE(first.onPeerConnect(5, addr(9, 1), 10) == BleMidiLink::Peer::Waiting);  // a random-address phone
        first.onPeerEncrypted(5);  // the stack now holds its bond. The hub restarts before `ble accept`
    }
    BleMidiLink second(port, guides);  // a restart: no list entry
    PeerAddr bonds[2] = {addr(9, 1), addr(1)};
    second.auditBonds(bonds, 2);
    PeerAddr gone;
    int deleted = 0;
    while (second.takeBondToDelete(gone)) {
        deleted++;
    }
    TEST_ASSERT_EQUAL(2, deleted);  // every bond not on the list is deleted at start-up
    // and if the bond survived anyway the device reconnecting is not trusted
    TEST_ASSERT_FALSE(second.onPeerConnect(6, addr(9, 1), 1000) == BleMidiLink::Peer::Trusted);
    second.onPeerEncrypted(6);
    second.onPeerReceive(6, kOn60, sizeof kOn60, 1001);
    TEST_ASSERT_FALSE(guides.test(60));
    // the same six bytes with the other address type are another identity
    acceptHost(second, 8, addr(1, 0), 2000);
    second.onPeerDisconnect(8);
    TEST_ASSERT_FALSE(second.onPeerConnect(9, addr(1, 1), 5000) == BleMidiLink::Peer::Trusted);
    // an accepted device keeps its bond: it is never queued for deletion
    PeerAddr keep[1] = {addr(1, 0)};
    second.auditBonds(keep, 1);
    TEST_ASSERT_FALSE(second.takeBondToDelete(gone) && gone == addr(1, 0));
}

void test_the_accepted_list_survives_a_restart_as_text_and_rejects_bad_text() {
    AcceptedPeers a;
    TEST_ASSERT_TRUE(a.add(addr(1)));
    TEST_ASSERT_TRUE(a.add(addr(2, 1)));
    TEST_ASSERT_FALSE(a.add(PeerAddr()));  // an all zero address is no identity
    char text[AcceptedPeers::kTextMax];
    a.toText(text, sizeof text);
    AcceptedPeers b;
    TEST_ASSERT_TRUE(b.fromText(text));
    TEST_ASSERT_TRUE(b.contains(addr(1)) && b.contains(addr(2, 1)) && !b.contains(addr(2, 0)));
    // a restarted link trusts it
    FakeBlePort port;
    GuideSet guides;
    BleMidiLink link(port, guides);
    TEST_ASSERT_TRUE(link.accepted().fromText(text));
    TEST_ASSERT_TRUE(link.onPeerConnect(3, addr(2, 1), 0) == BleMidiLink::Peer::Trusted);
    // hostile text empties the list instead of half loading it
    for (const char *bad : {"zz", "C00000000001/2", "C00000000001/0X", "C0000000000", "C00000000001/0 C0"}) {
        AcceptedPeers c;
        TEST_ASSERT_FALSE(c.fromText(bad));
        TEST_ASSERT_EQUAL(0, (int)c.count());
    }
    // a fifth device pushes the oldest out
    AcceptedPeers d;
    for (uint8_t i = 1; i <= 5; i++) {
        d.add(addr(i));
    }
    TEST_ASSERT_EQUAL(4, (int)d.count());
    TEST_ASSERT_FALSE(d.contains(addr(1)));
    TEST_ASSERT_TRUE(d.contains(addr(5)));
}

void test_hostile_bluetooth_input_is_counted_and_harmless() {
    FakeBlePort port;
    GuideSet guides;
    BleMidiLink link(port, guides);
    link.onConnect();
    link.onEncrypted(true);
    uint32_t seed = 99;
    for (int i = 0; i < 20000; i++) {
        uint8_t pkt[20];
        size_t n = (seed >> 8) % 21;
        for (size_t k = 0; k < n; k++) {
            seed = seed * 1664525u + 1013904223u;
            pkt[k] = (uint8_t)(seed >> 24);
        }
        link.onReceive(pkt, n, (uint32_t)i);
    }
    TEST_ASSERT_TRUE(link.badPackets() > 0);
    // whatever the noise lit, a lost link leaves nothing lit
    link.onDisconnect();
    for (int n = 0; n < 128; n++) {
        TEST_ASSERT_FALSE(guides.test((uint8_t)n));
    }
}

// a host subscribes to notifications as soon as it connects, which is while it is still waiting for the owner.
// That subscribe must not be lost. Without it the accepted host gets no played notes until it reconnects
void test_a_subscribe_made_while_waiting_carries_over_when_the_owner_accepts() {
    FakeBlePort port;
    GuideSet guides;
    BleMidiLink link(port, guides);
    link.openPairing(0);
    TEST_ASSERT_TRUE(link.onPeerConnect(4, addr(4), 1) == BleMidiLink::Peer::Waiting);
    link.onPeerEncrypted(4);
    link.onPeerSubscribe(4, true);
    TEST_ASSERT_FALSE(link.subscribed());  // nothing goes to a device the owner has not accepted
    link.queueOut(NoteEvent{2, 60, 90, 0, NoteSource::UsbMidi});
    link.pump();
    TEST_ASSERT_EQUAL(0, (int)port.sent.size());
    TEST_ASSERT_TRUE(link.acceptWaiting());
    TEST_ASSERT_TRUE(link.subscribed());
    link.queueOut(NoteEvent{3, 60, 90, 0, NoteSource::UsbMidi});
    link.pump();
    TEST_ASSERT_EQUAL(1, (int)port.sent.size());
    // an unsubscribe while waiting is carried over too. One from a stranger changes nothing
    FakeBlePort port2;
    BleMidiLink other(port2, guides);
    other.openPairing(0);
    TEST_ASSERT_TRUE(other.onPeerConnect(5, addr(5), 1) == BleMidiLink::Peer::Waiting);
    other.onPeerSubscribe(5, true);
    other.onPeerSubscribe(5, false);
    other.onPeerSubscribe(9, true);
    TEST_ASSERT_TRUE(other.acceptWaiting());
    TEST_ASSERT_FALSE(other.subscribed());
    // the trusted host subscribes directly; a stranger's subscribe does not touch it
    other.onPeerSubscribe(9, true);
    TEST_ASSERT_FALSE(other.subscribed());
    other.onPeerSubscribe(5, true);
    TEST_ASSERT_TRUE(other.subscribed());
    // a waiting device that leaves takes its subscribe with it
    FakeBlePort port3;
    BleMidiLink third(port3, guides);
    third.openPairing(0);
    TEST_ASSERT_TRUE(third.onPeerConnect(6, addr(6), 1) == BleMidiLink::Peer::Waiting);
    third.onPeerSubscribe(6, true);
    third.onPeerDisconnect(6);
    TEST_ASSERT_TRUE(third.onPeerConnect(7, addr(7), 2) == BleMidiLink::Peer::Waiting);
    TEST_ASSERT_TRUE(third.acceptWaiting());
    TEST_ASSERT_FALSE(third.subscribed());
}

// connection handles run from 0x0000 to 0x0EFF (Bluetooth Core, Vol 4 Part E, 7.7.65.1, LE Connection
// Complete), so 0 is a valid handle and a link on it must be tracked like any other
void test_connection_handle_zero_is_a_real_connection() {
    FakeBlePort port;
    GuideSet guides;
    BleMidiLink link(port, guides);
    TEST_ASSERT_EQUAL(BleMidiLink::kNoHandle, link.trustedHandle());
    TEST_ASSERT_EQUAL(BleMidiLink::kNoHandle, link.waitingHandle());
    acceptHost(link, 0, addr(1), 0);
    TEST_ASSERT_EQUAL(0, link.trustedHandle());
    link.onPeerSubscribe(0, true);
    TEST_ASSERT_TRUE(link.subscribed());
    link.onPeerReceive(0, kOn60, sizeof kOn60, 10);
    TEST_ASSERT_TRUE(guides.test(60));
    TEST_ASSERT_TRUE(link.active());
    link.onPeerDisconnect(0);
    TEST_ASSERT_FALSE(link.connected());
    TEST_ASSERT_FALSE(guides.test(60));
    TEST_ASSERT_EQUAL(BleMidiLink::kNoHandle, link.trustedHandle());
    // a waiting device on handle 0 is tracked, dropped on disconnect and its bond queued for deletion
    link.openPairing(100);
    TEST_ASSERT_TRUE(link.onPeerConnect(0, addr(2), 101) == BleMidiLink::Peer::Waiting);
    TEST_ASSERT_EQUAL(0, link.waitingHandle());
    link.onPeerIdentity(0, addr(3));
    link.onPeerDisconnect(0);
    TEST_ASSERT_EQUAL(BleMidiLink::kNoHandle, link.waitingHandle());
    PeerAddr gone;
    TEST_ASSERT_TRUE(link.takeBondToDelete(gone));
    TEST_ASSERT_TRUE(gone == addr(3));
    // a connect on a handle still held means its disconnect was lost: the old link ends first
    acceptHost(link, 0, addr(5), 150);
    link.onPeerReceive(0, kOn60, sizeof kOn60, 151);
    TEST_ASSERT_TRUE(guides.test(60));
    link.openPairing(160);
    TEST_ASSERT_TRUE(link.onPeerConnect(0, addr(4), 161) == BleMidiLink::Peer::Waiting);
    TEST_ASSERT_EQUAL(BleMidiLink::kNoHandle, link.trustedHandle());
    TEST_ASSERT_FALSE(guides.test(60));
    TEST_ASSERT_FALSE(link.connected());
    TEST_ASSERT_EQUAL(0, (int)port.ended.size());  // handle 0 is the new device's link now: it must not be ended
    link.onPeerDisconnect(0);
    // the sentinel and anything past the valid range is never a connection
    TEST_ASSERT_TRUE(link.onPeerConnect(BleMidiLink::kNoHandle, addr(1), 200) == BleMidiLink::Peer::Refused);
    TEST_ASSERT_TRUE(link.onPeerConnect(0x0F00, addr(1), 200) == BleMidiLink::Peer::Refused);
    link.onPeerReceive(BleMidiLink::kNoHandle, kOn60, sizeof kOn60, 201);
    TEST_ASSERT_FALSE(guides.test(60));
}

// the link is an active input only once a trusted host is connected and the link is encrypted
void test_active_means_a_trusted_encrypted_host() {
    FakeBlePort port;
    GuideSet guides;
    BleMidiLink link(port, guides);
    TEST_ASSERT_FALSE(link.active());
    link.openPairing(0);
    TEST_ASSERT_TRUE(link.onPeerConnect(1, addr(1), 1) == BleMidiLink::Peer::Waiting);
    link.onPeerEncrypted(1);
    TEST_ASSERT_FALSE(link.active());  // waiting for the owner
    TEST_ASSERT_TRUE(link.acceptWaiting());
    TEST_ASSERT_TRUE(link.active());
    link.onPeerDisconnect(1);
    TEST_ASSERT_FALSE(link.active());
    TEST_ASSERT_TRUE(link.onPeerConnect(2, addr(1), 5) == BleMidiLink::Peer::Trusted);
    TEST_ASSERT_FALSE(link.active());  // connected but not encrypted yet
    link.onPeerEncrypted(2);
    TEST_ASSERT_TRUE(link.active());
}

// a legacy advert or scan response holds 31 bytes (Bluetooth Core, Vol 3 Part C, 11). The flags and the 128 bit
// MIDI service UUID take 21 of them, so the 12 character name does not fit beside them and goes in the scan
// response. Put in the advert the stack drops it and hosts list the hub without a name
void test_the_advert_and_the_scan_response_each_fit_31_bytes() {
    TEST_ASSERT_EQUAL(12, (int)(sizeof kBleName - 1));
    TEST_ASSERT_EQUAL(21, (int)kBleAdvertBytes);
    TEST_ASSERT_TRUE(kBleAdvertBytes <= kBleAdvertMax);
    TEST_ASSERT_TRUE(kBleScanResponseBytes <= kBleAdvertMax);
    TEST_ASSERT_TRUE(kBleAdvertBytes + bleFieldBytes(sizeof kBleName - 1) > kBleAdvertMax);
}

// the glue hands radio events over through a queue that drops them when it is full, so a host's disconnect
// can be lost. Once per loop the link asks the stack: a trusted link that is gone counts as disconnected. Its
// lights go out, ble_midi leaves the status and the hub advertises again so the host can come back
void test_a_lost_disconnect_is_found_by_asking_the_stack() {
    FakeBlePort port;
    GuideSet guides;
    BleMidiLink link(port, guides);
    acceptHost(link, 3, addr(1), 0);
    link.onPeerSubscribe(3, true);
    link.onPeerReceive(3, kOn60, sizeof kOn60, 10);
    TEST_ASSERT_TRUE(link.active());
    int starts = port.starts;
    link.checkLinks();  // the stack still holds the link: nothing changes
    TEST_ASSERT_TRUE(link.active());
    TEST_ASSERT_TRUE(guides.test(60));
    TEST_ASSERT_EQUAL(starts, port.starts);
    port.gone.push_back(3);  // the host walked away and its disconnect event was dropped
    TEST_ASSERT_TRUE(link.active());  // nothing has told the link yet
    link.checkLinks();
    TEST_ASSERT_FALSE(link.active());
    TEST_ASSERT_FALSE(link.connected());
    TEST_ASSERT_FALSE(link.subscribed());
    TEST_ASSERT_FALSE(guides.test(60));
    TEST_ASSERT_EQUAL(BleMidiLink::kNoHandle, link.trustedHandle());
    TEST_ASSERT_EQUAL(starts + 1, port.starts);
    TEST_ASSERT_EQUAL(0, (int)port.ended.size());  // nothing to end: the link is already gone
    link.checkLinks();  // a second pass has nothing left to do
    TEST_ASSERT_EQUAL(starts + 1, port.starts);
    // the host comes back on the same handle and is trusted again
    port.gone.clear();
    TEST_ASSERT_TRUE(link.onPeerConnect(3, addr(1), 20) == BleMidiLink::Peer::Trusted);
    link.onPeerEncrypted(3);
    TEST_ASSERT_TRUE(link.active());
    // a waiting device whose disconnect was lost is dropped and its bond queued for deletion
    link.openPairing(30);
    TEST_ASSERT_TRUE(link.onPeerConnect(4, addr(2), 31) == BleMidiLink::Peer::Waiting);
    port.gone.push_back(4);
    link.checkLinks();
    TEST_ASSERT_EQUAL(BleMidiLink::kNoHandle, link.waitingHandle());
    PeerAddr gone;
    TEST_ASSERT_TRUE(link.takeBondToDelete(gone));
    TEST_ASSERT_TRUE(gone == addr(2));
    TEST_ASSERT_FALSE(link.acceptWaiting());
    TEST_ASSERT_TRUE(link.active());  // the trusted host is untouched
}

// one host at a time: when the owner accepts a new device while a host is connected, the new one takes its
// place and the old link is ended through the port. The old host's later disconnect then changes nothing
void test_accepting_a_new_device_ends_the_old_hosts_link() {
    FakeBlePort port;
    GuideSet guides;
    BleMidiLink link(port, guides);
    acceptHost(link, 1, addr(1), 0);
    link.onPeerSubscribe(1, true);
    link.onPeerReceive(1, kOn60, sizeof kOn60, 10);
    link.queueOut(NoteEvent{11, 61, 90, 0, NoteSource::UsbMidi});  // queued for the old host
    TEST_ASSERT_TRUE(guides.test(60));
    // a second device pairs inside a window the owner opened, subscribes and is accepted
    link.openPairing(100);
    TEST_ASSERT_TRUE(link.onPeerConnect(2, addr(2), 101) == BleMidiLink::Peer::Waiting);
    link.onPeerEncrypted(2);
    link.onPeerSubscribe(2, true);
    TEST_ASSERT_EQUAL(0, (int)port.ended.size());  // a device waiting changes nothing for the host
    TEST_ASSERT_TRUE(link.acceptWaiting());
    TEST_ASSERT_EQUAL(1, (int)port.ended.size());
    TEST_ASSERT_EQUAL(1, port.ended[0]);
    TEST_ASSERT_EQUAL(2, link.trustedHandle());
    TEST_ASSERT_EQUAL(BleMidiLink::kNoHandle, link.waitingHandle());
    TEST_ASSERT_TRUE(link.active());
    TEST_ASSERT_TRUE(link.subscribed());
    TEST_ASSERT_FALSE(guides.test(60));  // the old host's lights went with it
    link.pump();
    TEST_ASSERT_EQUAL(0, (int)port.sent.size());  // and so did the note queued for it
    TEST_ASSERT_TRUE(link.accepted().contains(addr(1)));
    TEST_ASSERT_TRUE(link.accepted().contains(addr(2)));
    // the old host's writes are dropped. Its disconnect, when it comes, leaves the new host alone
    uint8_t oldNote[] = {0x80, 0x80, 0x90, 70, 100};
    link.onPeerReceive(1, oldNote, sizeof oldNote, 120);
    TEST_ASSERT_FALSE(guides.test(70));
    link.onPeerReceive(2, kOn60, sizeof kOn60, 121);
    TEST_ASSERT_TRUE(guides.test(60));
    int starts = port.starts;
    link.onPeerDisconnect(1);
    TEST_ASSERT_TRUE(link.active());
    TEST_ASSERT_TRUE(guides.test(60));
    TEST_ASSERT_EQUAL(starts, port.starts);
    TEST_ASSERT_EQUAL(1, (int)port.ended.size());
    // with no host connected an accept ends nothing
    FakeBlePort port2;
    GuideSet guides2;
    BleMidiLink fresh(port2, guides2);
    acceptHost(fresh, 5, addr(5), 0);
    TEST_ASSERT_EQUAL(0, (int)port2.ended.size());
}

// the same rule when an accepted device connects while another host is connected: the newest takes the place
// and the link before it is ended
void test_an_accepted_device_that_connects_replaces_the_host_before_it() {
    FakeBlePort port;
    GuideSet guides;
    BleMidiLink link(port, guides);
    acceptHost(link, 1, addr(1), 0);
    link.onPeerDisconnect(1);
    acceptHost(link, 2, addr(2), 100);  // two accepted devices, the second connected now
    link.onPeerReceive(2, kOn60, sizeof kOn60, 110);
    TEST_ASSERT_EQUAL(0, (int)port.ended.size());
    TEST_ASSERT_TRUE(link.onPeerConnect(3, addr(1), 200) == BleMidiLink::Peer::Trusted);
    TEST_ASSERT_EQUAL(1, (int)port.ended.size());
    TEST_ASSERT_EQUAL(2, port.ended[0]);
    TEST_ASSERT_EQUAL(3, link.trustedHandle());
    TEST_ASSERT_FALSE(guides.test(60));
    TEST_ASSERT_FALSE(link.active());  // the new link is not encrypted yet
    link.onPeerEncrypted(3);
    TEST_ASSERT_TRUE(link.active());
    link.onPeerDisconnect(2);  // the old link's disconnect arrives: the new host is untouched
    TEST_ASSERT_TRUE(link.active());
    TEST_ASSERT_EQUAL(3, link.trustedHandle());
}

// the stack hands a handle out again only once its link has ended. A connect on the handle a device waits on
// means that device's disconnect was lost: it is dropped (it was never accepted, so its bond goes) and the new
// device is judged on its own. Nothing of the first device's pairing or subscribe passes to the second
void test_a_connect_on_the_waiting_handle_drops_the_device_whose_disconnect_was_lost() {
    FakeBlePort port;
    GuideSet guides;
    BleMidiLink link(port, guides);
    link.openPairing(0);
    TEST_ASSERT_TRUE(link.onPeerConnect(4, addr(1), 1) == BleMidiLink::Peer::Waiting);
    link.onPeerEncrypted(4);
    link.onPeerSubscribe(4, true);
    TEST_ASSERT_TRUE(link.onPeerConnect(4, addr(2), 2) == BleMidiLink::Peer::Waiting);
    TEST_ASSERT_EQUAL(4, link.waitingHandle());
    PeerAddr gone;
    TEST_ASSERT_TRUE(link.takeBondToDelete(gone));
    TEST_ASSERT_TRUE(gone == addr(1));
    TEST_ASSERT_FALSE(link.takeBondToDelete(gone));
    TEST_ASSERT_TRUE(link.acceptWaiting());
    TEST_ASSERT_TRUE(link.accepted().contains(addr(2)));
    TEST_ASSERT_FALSE(link.accepted().contains(addr(1)));
    TEST_ASSERT_FALSE(link.active());
    TEST_ASSERT_FALSE(link.subscribed());
    TEST_ASSERT_EQUAL(0, (int)port.ended.size());  // handle 4 is the new device's link: it is not ended
}

// the same device back on the handle it waits on (its disconnect lost on the way) is still the device the owner
// is about to accept. It waits again and keeps its bond: deleting the bond would end the link it has just made
void test_a_waiting_device_back_on_its_own_handle_keeps_its_bond() {
    FakeBlePort port;
    GuideSet guides;
    BleMidiLink link(port, guides);
    link.openPairing(0);
    TEST_ASSERT_TRUE(link.onPeerConnect(4, addr(9, 1), 1) == BleMidiLink::Peer::Waiting);  // a phone's random address
    link.onPeerIdentity(4, addr(10));  // pairing gives its identity address, which it reconnects with
    link.onPeerEncrypted(4);
    link.onPeerSubscribe(4, true);
    int starts = port.starts;
    TEST_ASSERT_TRUE(link.onPeerConnect(4, addr(10), 2) == BleMidiLink::Peer::Waiting);
    TEST_ASSERT_EQUAL(4, link.waitingHandle());
    PeerAddr gone;
    TEST_ASSERT_FALSE(link.takeBondToDelete(gone));
    TEST_ASSERT_EQUAL(starts, port.starts);  // a device still waits: the hub stays hidden
    TEST_ASSERT_FALSE(link.advertising());
    // a new connection starts afresh: not encrypted or subscribed until the stack says so again
    TEST_ASSERT_TRUE(link.acceptWaiting());
    TEST_ASSERT_TRUE(link.accepted().contains(addr(10)));
    TEST_ASSERT_FALSE(link.active());
    TEST_ASSERT_FALSE(link.subscribed());
    link.onPeerEncrypted(4);
    TEST_ASSERT_TRUE(link.active());
}

// 0xFFFF (kNoHandle) is how the link says "no connection". With nobody trusted the trusted handle holds that
// value, so an event carrying it has to be stopped by the range check before it can match
void test_the_no_handle_value_never_matches_an_empty_link() {
    FakeBlePort port;
    GuideSet guides;
    BleMidiLink link(port, guides);
    link.onPeerSubscribe(BleMidiLink::kNoHandle, true);
    TEST_ASSERT_FALSE(link.subscribed());
    link.onPeerEncrypted(BleMidiLink::kNoHandle);
    TEST_ASSERT_FALSE(link.encrypted());
    TEST_ASSERT_TRUE(link.onPeerConnect(BleMidiLink::kNoHandle, addr(1), 0) == BleMidiLink::Peer::Refused);
    TEST_ASSERT_FALSE(link.connected());
    link.onPeerReceive(BleMidiLink::kNoHandle, kOn60, sizeof kOn60, 1);
    TEST_ASSERT_FALSE(guides.test(60));
    // the same with a device waiting and nobody trusted yet: the waiting device's own state is untouched
    link.openPairing(10);
    TEST_ASSERT_TRUE(link.onPeerConnect(2, addr(2), 11) == BleMidiLink::Peer::Waiting);
    link.onPeerSubscribe(BleMidiLink::kNoHandle, true);
    link.onPeerEncrypted(BleMidiLink::kNoHandle);
    TEST_ASSERT_FALSE(link.subscribed());
    TEST_ASSERT_FALSE(link.encrypted());
    TEST_ASSERT_TRUE(link.acceptWaiting());
    TEST_ASSERT_FALSE(link.subscribed());
    TEST_ASSERT_FALSE(link.active());
    link.onPeerDisconnect(BleMidiLink::kNoHandle);
    TEST_ASSERT_TRUE(link.connected());
}

// the hub can be found while it can take a device: with nothing connected and while the pairing window is open
// with nobody waiting, so one new device can join beside the host. A connection stops a legacy advert by itself,
// so the link counts every connect as a stop and asks the stack only for the changes it needs
void test_the_hub_advertises_only_while_a_device_can_join() {
    FakeBlePort port;
    GuideSet guides;
    BleMidiLink link(port, guides);
    link.begin();  // boot
    TEST_ASSERT_EQUAL(1, port.starts);
    TEST_ASSERT_TRUE(link.advertising());
    // a stranger while pairing is closed: refused. Its connection stopped the advert so it starts again
    TEST_ASSERT_TRUE(link.onPeerConnect(5, addr(5), 10) == BleMidiLink::Peer::Refused);
    TEST_ASSERT_EQUAL(2, port.starts);
    TEST_ASSERT_TRUE(link.advertising());
    link.onPeerDisconnect(5);  // the glue's disconnect lands: nothing more to do
    TEST_ASSERT_EQUAL(2, port.starts);
    // a device waits and leaves
    link.openPairing(20);  // already found: no call
    TEST_ASSERT_EQUAL(2, port.starts);
    TEST_ASSERT_TRUE(link.onPeerConnect(6, addr(6), 21) == BleMidiLink::Peer::Waiting);
    TEST_ASSERT_FALSE(link.advertising());  // one device waits at a time
    link.onPeerDisconnect(6);
    TEST_ASSERT_EQUAL(3, port.starts);
    TEST_ASSERT_TRUE(link.advertising());
    // a device waits until the window's time is up
    TEST_ASSERT_TRUE(link.onPeerConnect(7, addr(7), 22) == BleMidiLink::Peer::Waiting);
    TEST_ASSERT_TRUE(link.expireWaiting(20 + PairingWindow::kOpenMs));
    TEST_ASSERT_EQUAL(4, port.starts);
    TEST_ASSERT_FALSE(link.pairingOpen());
    link.onPeerDisconnect(7);
    TEST_ASSERT_EQUAL(4, port.starts);
    // a device is accepted: the hub stays hidden while its host is connected
    link.openPairing(400000);
    TEST_ASSERT_TRUE(link.onPeerConnect(8, addr(8), 400001) == BleMidiLink::Peer::Waiting);
    TEST_ASSERT_TRUE(link.acceptWaiting());
    TEST_ASSERT_FALSE(link.advertising());
    TEST_ASSERT_EQUAL(4, port.starts);
    TEST_ASSERT_EQUAL(0, port.stops);  // every connect had stopped it already
    // the owner opens the window beside the host: found until the window closes
    link.openPairing(500000);
    TEST_ASSERT_EQUAL(5, port.starts);
    TEST_ASSERT_TRUE(link.advertising());
    link.tick(500000 + PairingWindow::kOpenMs - 1);
    TEST_ASSERT_TRUE(link.advertising());
    TEST_ASSERT_EQUAL(0, port.stops);
    link.tick(500000 + PairingWindow::kOpenMs);
    TEST_ASSERT_FALSE(link.advertising());
    TEST_ASSERT_FALSE(link.pairingOpen());
    TEST_ASSERT_EQUAL(1, port.stops);
    // a device joins beside the host and the owner accepts it in the host's place
    link.openPairing(700000);
    TEST_ASSERT_EQUAL(6, port.starts);
    TEST_ASSERT_TRUE(link.onPeerConnect(9, addr(9), 700001) == BleMidiLink::Peer::Waiting);
    TEST_ASSERT_FALSE(link.advertising());
    TEST_ASSERT_TRUE(link.acceptWaiting());
    TEST_ASSERT_EQUAL(1, (int)port.ended.size());
    link.onPeerDisconnect(8);  // the old host's disconnect: a host is still connected
    TEST_ASSERT_FALSE(link.advertising());
    // the host comes back on a handle still held (its disconnect lost): no advert in between
    TEST_ASSERT_TRUE(link.onPeerConnect(9, addr(9), 700100) == BleMidiLink::Peer::Trusted);
    TEST_ASSERT_EQUAL(6, port.starts);
    TEST_ASSERT_EQUAL(1, port.stops);
    // the host leaves: found again
    link.onPeerDisconnect(9);
    TEST_ASSERT_EQUAL(7, port.starts);
    TEST_ASSERT_TRUE(link.advertising());
    TEST_ASSERT_EQUAL(1, port.stops);
}

// the stack can refuse to start or stop an advert (no memory free, busy). The link keeps what it wants and asks
// again at each tick until the stack agrees
void test_a_refused_advert_change_is_tried_again_at_the_next_tick() {
    FakeBlePort port;
    GuideSet guides;
    BleMidiLink link(port, guides);
    port.advertOk = false;
    link.begin();
    TEST_ASSERT_EQUAL(1, port.starts);
    TEST_ASSERT_FALSE(link.advertising());
    link.tick(1);
    TEST_ASSERT_EQUAL(2, port.starts);
    port.advertOk = true;
    link.tick(2);
    TEST_ASSERT_EQUAL(3, port.starts);
    TEST_ASSERT_TRUE(link.advertising());
    link.tick(3);
    TEST_ASSERT_EQUAL(3, port.starts);  // nothing left to ask for
    // the same for a stop: the window beside a host closes while the stack refuses
    acceptHost(link, 1, addr(1), 10);
    link.openPairing(1000);
    TEST_ASSERT_TRUE(link.advertising());
    port.advertOk = false;
    link.tick(1000 + PairingWindow::kOpenMs);
    TEST_ASSERT_EQUAL(1, port.stops);
    TEST_ASSERT_TRUE(link.advertising());  // still on: the stack said no
    link.tick(1001 + PairingWindow::kOpenMs);
    TEST_ASSERT_EQUAL(2, port.stops);
    port.advertOk = true;
    link.tick(1002 + PairingWindow::kOpenMs);
    TEST_ASSERT_EQUAL(3, port.stops);
    TEST_ASSERT_FALSE(link.advertising());
    link.tick(1003 + PairingWindow::kOpenMs);
    TEST_ASSERT_EQUAL(3, port.stops);
}

// played notes go to the trusted host's own connection and to no other. A device waiting beside it (or a
// stranger about to be refused) is connected too but it is not the owner's host
void test_played_notes_go_only_to_the_trusted_host() {
    FakeBlePort port;
    GuideSet guides;
    BleMidiLink link(port, guides);
    acceptHost(link, 1, addr(1), 0);
    link.onPeerSubscribe(1, true);
    link.openPairing(100);
    TEST_ASSERT_TRUE(link.onPeerConnect(2, addr(2), 101) == BleMidiLink::Peer::Waiting);
    link.onPeerEncrypted(2);
    link.onPeerSubscribe(2, true);
    link.queueOut(NoteEvent{102, 60, 90, 0, NoteSource::UsbMidi});
    link.pump();
    TEST_ASSERT_EQUAL(1, (int)port.sent.size());
    TEST_ASSERT_EQUAL(1, port.sentTo[0]);
    // once the owner accepts it the new host gets them on its own connection
    TEST_ASSERT_TRUE(link.acceptWaiting());
    link.queueOut(NoteEvent{103, 62, 90, 0, NoteSource::UsbMidi});
    link.pump();
    TEST_ASSERT_EQUAL(2, (int)port.sent.size());
    TEST_ASSERT_EQUAL(2, port.sentTo[1]);
    // a link with no trusted connection sends nothing: there is nobody it may go to
    FakeBlePort port2;
    BleMidiLink bare(port2, guides);
    bare.onConnect();
    bare.onEncrypted(true);
    bare.onSubscribe(true);
    bare.queueOut(NoteEvent{104, 64, 90, 0, NoteSource::UsbMidi});
    bare.pump();
    TEST_ASSERT_EQUAL(0, (int)port2.sent.size());
}

// the glue's queue drops radio events when it is full. Each drop is counted and the next pass compares the link
// with what the stack holds: a link that has gone counts as its lost disconnect, a connection the hub never
// heard of is ended (its connect was lost, so it was never checked against the list) and a pairing whose event
// was lost is read back. The advert is set again whatever the link believed
void test_after_lost_events_the_link_is_checked_against_the_stack() {
    FakeBlePort port;
    GuideSet guides;
    BleMidiLink link(port, guides);
    link.begin();
    TEST_ASSERT_FALSE(link.reconcile());  // nothing was lost: nothing to do
    TEST_ASSERT_EQUAL(0, (int)link.droppedEvents());
    // a stranger connects while nothing else is and its connect event is lost: the stack stopped the advert
    port.live = {BleLinkInfo{5, false, addr(5)}};
    link.onEventsDropped(1);
    TEST_ASSERT_EQUAL(1, (int)link.droppedEvents());
    int starts = port.starts;
    TEST_ASSERT_TRUE(link.reconcile());
    TEST_ASSERT_EQUAL(1, (int)port.ended.size());
    TEST_ASSERT_EQUAL(5, port.ended[0]);
    TEST_ASSERT_EQUAL(starts + 1, port.starts);
    TEST_ASSERT_FALSE(link.reconcile());  // once for each drop
    // a phone waits and its pairing event (with its identity address) is lost
    port.live.clear();
    link.openPairing(100);
    TEST_ASSERT_TRUE(link.onPeerConnect(1, addr(1, 1), 101) == BleMidiLink::Peer::Waiting);
    port.live = {BleLinkInfo{1, true, addr(7)}};
    link.onEventsDropped(2);
    TEST_ASSERT_TRUE(link.reconcile());
    TEST_ASSERT_EQUAL(1, (int)port.ended.size());  // the waiting device is known: it is not ended
    TEST_ASSERT_TRUE(link.acceptWaiting());
    TEST_ASSERT_TRUE(link.accepted().contains(addr(7)));  // the identity read back from the stack
    TEST_ASSERT_FALSE(link.accepted().contains(addr(1, 1)));
    TEST_ASSERT_TRUE(link.active());  // with the pairing it made while it waited
    // the host comes back and the event for its encryption is lost: active once the stack is asked
    link.onPeerDisconnect(1);
    TEST_ASSERT_TRUE(link.onPeerConnect(3, addr(7), 200) == BleMidiLink::Peer::Trusted);
    TEST_ASSERT_FALSE(link.active());
    port.live = {BleLinkInfo{3, true, addr(7)}};
    link.onEventsDropped(1);
    int stops = port.stops;
    TEST_ASSERT_TRUE(link.reconcile());
    TEST_ASSERT_TRUE(link.active());
    TEST_ASSERT_EQUAL(1, (int)port.ended.size());  // the trusted host is known too
    TEST_ASSERT_EQUAL(stops + 1, port.stops);  // hidden while the host is connected, set again all the same
    TEST_ASSERT_EQUAL(4, (int)link.droppedEvents());
    // the stack holds the host on a link it does not report as encrypted: reading back never makes it active
    link.onPeerDisconnect(3);
    TEST_ASSERT_TRUE(link.onPeerConnect(3, addr(7), 300) == BleMidiLink::Peer::Trusted);
    port.live = {BleLinkInfo{3, false, addr(7)}};
    link.onEventsDropped(1);
    TEST_ASSERT_TRUE(link.reconcile());
    TEST_ASSERT_TRUE(link.connected());
    TEST_ASSERT_FALSE(link.active());
    port.live = {BleLinkInfo{3, true, addr(7)}};
    link.onEventsDropped(1);
    TEST_ASSERT_TRUE(link.reconcile());
    TEST_ASSERT_TRUE(link.active());
    // the host has gone with its disconnect lost: the same pass drops it
    port.gone.push_back(3);
    port.live.clear();
    link.onEventsDropped(1);
    TEST_ASSERT_TRUE(link.reconcile());
    TEST_ASSERT_FALSE(link.connected());
    TEST_ASSERT_TRUE(link.advertising());
}

// the line printed when a device starts waiting gives the whole seconds left in the window the owner opened
// with `ble pair`. The window counts from then, not from the connect, so less than two minutes can be left
void test_the_seconds_left_in_the_pairing_window_count_from_ble_pair() {
    FakeBlePort port;
    GuideSet guides;
    BleMidiLink link(port, guides);
    TEST_ASSERT_EQUAL(0, (int)link.pairingSecondsLeft(0));  // never opened
    link.openPairing(5000);
    TEST_ASSERT_EQUAL(120, (int)link.pairingSecondsLeft(5000));
    TEST_ASSERT_TRUE(link.onPeerConnect(1, addr(1), 5000 + 30500) == BleMidiLink::Peer::Waiting);
    TEST_ASSERT_EQUAL(89, (int)link.pairingSecondsLeft(5000 + 30500));  // 89.5 s left, rounded down
    TEST_ASSERT_EQUAL(0, (int)link.pairingSecondsLeft(5000 + PairingWindow::kOpenMs - 1));  // under a second
    TEST_ASSERT_EQUAL(0, (int)link.pairingSecondsLeft(5000 + PairingWindow::kOpenMs));
    TEST_ASSERT_EQUAL(0, (int)link.pairingSecondsLeft(5000 + PairingWindow::kOpenMs + 60000));
    // the clock wraps after about 49 days: the window still counts down across it
    link.openPairing(0xFFFFFFFFu - 9999);
    TEST_ASSERT_EQUAL(110, (int)link.pairingSecondsLeft(0));
    // accepting a device closes the window, so nothing is left
    TEST_ASSERT_TRUE(link.acceptWaiting());
    TEST_ASSERT_EQUAL(0, (int)link.pairingSecondsLeft(1));
}

// a stall can lose a host's disconnect and the connect of a stranger who then gets the same handle. The pass
// after the loss must not leave that stranger in the trusted place: its identity is not on the accepted list,
// so its link is ended and its bond goes. Its later encryption makes nothing active
void test_after_lost_events_a_stranger_on_the_trusted_handle_is_ended() {
    FakeBlePort port;
    GuideSet guides;
    BleMidiLink link(port, guides);
    link.begin();
    acceptHost(link, 1, addr(7), 100);
    TEST_ASSERT_TRUE(link.active());
    // the host stays when the stack still holds it under its own identity
    port.live = {BleLinkInfo{1, true, addr(7)}};
    link.onEventsDropped(1);
    TEST_ASSERT_TRUE(link.reconcile());
    TEST_ASSERT_TRUE(link.active());
    TEST_ASSERT_EQUAL(0, (int)port.ended.size());
    // the host leaves and a stranger connects on handle 1. Both events are lost
    port.live = {BleLinkInfo{1, false, addr(9)}};
    link.onEventsDropped(2);
    TEST_ASSERT_TRUE(link.reconcile());
    TEST_ASSERT_EQUAL(BleMidiLink::kNoHandle, link.trustedHandle());
    TEST_ASSERT_FALSE(link.connected());
    TEST_ASSERT_EQUAL(1, (int)port.ended.size());
    TEST_ASSERT_EQUAL(1, port.ended[0]);
    PeerAddr gone;
    TEST_ASSERT_TRUE(link.takeBondToDelete(gone));
    TEST_ASSERT_TRUE(gone == addr(9));
    TEST_ASSERT_FALSE(link.takeBondToDelete(gone));
    link.onPeerEncrypted(1);
    TEST_ASSERT_FALSE(link.active());
    TEST_ASSERT_TRUE(link.advertising());  // nothing is connected that the hub knows: it can take a device
    TEST_ASSERT_TRUE(link.accepted().contains(addr(7)));
}

// the same stall on the waiting handle: the device the owner saw leaves and a stranger takes its handle. The
// owner's `ble accept` must never reach the stranger. A waiting device that had paired already cannot change
// its identity and an unencrypted link cannot have gained one, so either way a different identity is ended
void test_after_lost_events_a_stranger_on_the_waiting_handle_is_ended() {
    FakeBlePort port;
    GuideSet guides;
    BleMidiLink link(port, guides);
    link.begin();
    link.openPairing(100);
    TEST_ASSERT_TRUE(link.onPeerConnect(2, addr(4), 101) == BleMidiLink::Peer::Waiting);
    link.onPeerIdentity(2, addr(4));
    link.onPeerEncrypted(2);
    port.live = {BleLinkInfo{2, true, addr(9)}};
    link.onEventsDropped(2);
    TEST_ASSERT_TRUE(link.reconcile());
    TEST_ASSERT_EQUAL(BleMidiLink::kNoHandle, link.waitingHandle());
    TEST_ASSERT_EQUAL(1, (int)port.ended.size());
    TEST_ASSERT_EQUAL(2, port.ended[0]);
    TEST_ASSERT_FALSE(link.acceptWaiting());
    TEST_ASSERT_FALSE(link.accepted().contains(addr(9)));
    PeerAddr gone;
    bool sawOld = false;
    bool sawStranger = false;
    while (link.takeBondToDelete(gone)) {
        sawOld = sawOld || gone == addr(4);
        sawStranger = sawStranger || gone == addr(9);
    }
    TEST_ASSERT_TRUE(sawOld);  // it left without an accept
    TEST_ASSERT_TRUE(sawStranger);
    TEST_ASSERT_TRUE(link.advertising());  // the window is still open and nobody waits
    // before any pairing: a stranger on the handle of a device that never encrypted is ended too
    TEST_ASSERT_TRUE(link.onPeerConnect(3, addr(5), 102) == BleMidiLink::Peer::Waiting);
    port.live = {BleLinkInfo{3, false, addr(9)}};
    link.onEventsDropped(2);
    TEST_ASSERT_TRUE(link.reconcile());
    TEST_ASSERT_EQUAL(BleMidiLink::kNoHandle, link.waitingHandle());
    TEST_ASSERT_EQUAL(2, (int)port.ended.size());
    TEST_ASSERT_EQUAL(3, port.ended[1]);
    TEST_ASSERT_FALSE(link.acceptWaiting());
    // the same device still waiting under its own identity stays
    TEST_ASSERT_TRUE(link.onPeerConnect(4, addr(6), 103) == BleMidiLink::Peer::Waiting);
    link.onPeerEncrypted(4);
    port.live = {BleLinkInfo{4, true, addr(6)}};
    link.onEventsDropped(1);
    TEST_ASSERT_TRUE(link.reconcile());
    TEST_ASSERT_EQUAL(4, link.waitingHandle());
    TEST_ASSERT_EQUAL(2, (int)port.ended.size());
}

// the bond of an accepted device is never queued for deletion, whichever path asks: the audit at start-up or
// a waiting device that resolves to an accepted identity and then leaves or runs out of time
void test_no_path_queues_the_bond_of_an_accepted_device() {
    FakeBlePort port;
    GuideSet guides;
    BleMidiLink link(port, guides);
    link.begin();
    TEST_ASSERT_TRUE(link.accepted().add(addr(7)));
    PeerAddr bonds[] = {addr(7), addr(8)};
    link.auditBonds(bonds, 2);
    PeerAddr gone;
    TEST_ASSERT_TRUE(link.takeBondToDelete(gone));
    TEST_ASSERT_TRUE(gone == addr(8));
    TEST_ASSERT_FALSE(link.takeBondToDelete(gone));
    // connects with a random address while the window is open, then resolves to the accepted identity
    link.openPairing(100);
    TEST_ASSERT_TRUE(link.onPeerConnect(2, addr(1, 1), 101) == BleMidiLink::Peer::Waiting);
    link.onPeerIdentity(2, addr(7));
    link.onPeerDisconnect(2);
    TEST_ASSERT_FALSE(link.takeBondToDelete(gone));
    TEST_ASSERT_TRUE(link.onPeerConnect(3, addr(1, 1), 102) == BleMidiLink::Peer::Waiting);
    link.onPeerIdentity(3, addr(7));
    TEST_ASSERT_TRUE(link.expireWaiting(100 + PairingWindow::kOpenMs));
    TEST_ASSERT_FALSE(link.takeBondToDelete(gone));
}

// a factory reset erases the stored list. The list in memory must go with it or the next `ble accept` writes
// the wiped hosts back. The links of the host and of a waiting device end and pairing closes
void test_a_factory_reset_forgets_the_accepted_hosts_at_once() {
    FakeBlePort port;
    GuideSet guides;
    BleMidiLink link(port, guides);
    link.begin();
    acceptHost(link, 1, addr(7), 100);
    TEST_ASSERT_TRUE(link.takeAcceptedChanged());
    link.openPairing(200);
    TEST_ASSERT_TRUE(link.onPeerConnect(2, addr(8), 201) == BleMidiLink::Peer::Waiting);
    link.forgetAccepted();
    TEST_ASSERT_EQUAL(0, (int)link.accepted().count());
    TEST_ASSERT_FALSE(link.takeAcceptedChanged());
    TEST_ASSERT_EQUAL(BleMidiLink::kNoHandle, link.trustedHandle());
    TEST_ASSERT_EQUAL(BleMidiLink::kNoHandle, link.waitingHandle());
    TEST_ASSERT_FALSE(link.connected());
    TEST_ASSERT_FALSE(link.pairingOpen());
    TEST_ASSERT_EQUAL(2, (int)port.ended.size());
    TEST_ASSERT_TRUE(link.advertising());
    // the wiped host is a stranger now
    TEST_ASSERT_TRUE(link.onPeerConnect(3, addr(7), 300) == BleMidiLink::Peer::Refused);
    // a new pairing stores only the device accepted after the reset
    link.openPairing(400);
    TEST_ASSERT_TRUE(link.onPeerConnect(4, addr(9), 401) == BleMidiLink::Peer::Waiting);
    TEST_ASSERT_TRUE(link.acceptWaiting());
    char text[AcceptedPeers::kTextMax];
    link.accepted().toText(text, sizeof text);
    TEST_ASSERT_EQUAL(1, (int)link.accepted().count());
    TEST_ASSERT_FALSE(link.accepted().contains(addr(7)));
}

// another accepted device takes the host's handle while both events are lost. Its own link is not encrypted
// yet, so it must not inherit the host's encryption: nothing it writes counts, ble_midi leaves the status, the
// host's lights clear and no played note goes to it until the stack reports its link encrypted
void test_after_lost_events_an_accepted_device_on_the_hosts_handle_starts_unencrypted() {
    FakeBlePort port;
    GuideSet guides;
    BleMidiLink link(port, guides);
    link.begin();
    TEST_ASSERT_TRUE(link.accepted().add(addr(8)));
    acceptHost(link, 1, addr(7), 100);
    link.onPeerSubscribe(1, true);
    link.onPeerReceive(1, kOn60, sizeof kOn60, 200);
    TEST_ASSERT_TRUE(guides.test(60));
    TEST_ASSERT_TRUE(link.active());
    port.live = {BleLinkInfo{1, false, addr(8)}};
    link.onEventsDropped(2);
    TEST_ASSERT_TRUE(link.reconcile());
    TEST_ASSERT_EQUAL(1, link.trustedHandle());  // accepted, so it stays
    TEST_ASSERT_EQUAL(0, (int)port.ended.size());
    TEST_ASSERT_TRUE(link.connected());
    TEST_ASSERT_FALSE(link.active());
    TEST_ASSERT_FALSE(guides.test(60));
    TEST_ASSERT_FALSE(link.subscribed());
    link.onPeerReceive(1, kOn60, sizeof kOn60, 300);
    TEST_ASSERT_FALSE(guides.test(60));
    link.queueOut(NoteEvent{1000, 60, 90, 0, NoteSource::UsbMidi});
    link.pump();
    TEST_ASSERT_EQUAL(0, (int)port.sent.size());
    // its own pairing finishes and that event is lost too: read back from the stack
    port.live = {BleLinkInfo{1, true, addr(8)}};
    link.onEventsDropped(1);
    TEST_ASSERT_TRUE(link.reconcile());
    TEST_ASSERT_TRUE(link.active());
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_synthesia_notes_light_and_clear_the_guides);
    RUN_TEST(test_a_lost_note_off_cannot_leave_a_light_stuck);
    RUN_TEST(test_guides_reach_the_engine_as_guide_cues_in_every_mode);
    RUN_TEST(test_played_notes_go_back_as_midi_input);
    RUN_TEST(test_out_queue_is_bounded_and_a_busy_stack_is_retried);
    RUN_TEST(test_a_stranger_cannot_write_guide_lights_and_pairing_is_a_short_deliberate_window);
    RUN_TEST(test_a_newly_bonded_device_waits_for_the_owner_and_cannot_disturb_the_real_host);
    RUN_TEST(test_the_owner_confirms_a_waiting_device_and_only_then_its_writes_count);
    RUN_TEST(test_a_bond_the_owner_never_accepted_is_not_trusted_after_a_restart_or_with_a_random_address);
    RUN_TEST(test_the_accepted_list_survives_a_restart_as_text_and_rejects_bad_text);
    RUN_TEST(test_hostile_bluetooth_input_is_counted_and_harmless);
    RUN_TEST(test_a_subscribe_made_while_waiting_carries_over_when_the_owner_accepts);
    RUN_TEST(test_connection_handle_zero_is_a_real_connection);
    RUN_TEST(test_active_means_a_trusted_encrypted_host);
    RUN_TEST(test_the_advert_and_the_scan_response_each_fit_31_bytes);
    RUN_TEST(test_a_lost_disconnect_is_found_by_asking_the_stack);
    RUN_TEST(test_accepting_a_new_device_ends_the_old_hosts_link);
    RUN_TEST(test_an_accepted_device_that_connects_replaces_the_host_before_it);
    RUN_TEST(test_a_connect_on_the_waiting_handle_drops_the_device_whose_disconnect_was_lost);
    RUN_TEST(test_a_waiting_device_back_on_its_own_handle_keeps_its_bond);
    RUN_TEST(test_the_no_handle_value_never_matches_an_empty_link);
    RUN_TEST(test_the_hub_advertises_only_while_a_device_can_join);
    RUN_TEST(test_a_refused_advert_change_is_tried_again_at_the_next_tick);
    RUN_TEST(test_played_notes_go_only_to_the_trusted_host);
    RUN_TEST(test_after_lost_events_the_link_is_checked_against_the_stack);
    RUN_TEST(test_the_seconds_left_in_the_pairing_window_count_from_ble_pair);
    RUN_TEST(test_after_lost_events_a_stranger_on_the_trusted_handle_is_ended);
    RUN_TEST(test_after_lost_events_a_stranger_on_the_waiting_handle_is_ended);
    RUN_TEST(test_no_path_queues_the_bond_of_an_accepted_device);
    RUN_TEST(test_a_factory_reset_forgets_the_accepted_hosts_at_once);
    RUN_TEST(test_after_lost_events_an_accepted_device_on_the_hosts_handle_starts_unencrypted);
    return UNITY_END();
}
