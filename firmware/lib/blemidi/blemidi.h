#pragma once

#include <string.h>

#include <stddef.h>
#include <stdint.h>

#include "midi.h"
#include "notebus.h"

namespace melophos {

// a legacy advert and its scan response hold 31 bytes each (Bluetooth Core, Vol 3 Part C, 11) and every field
// costs a length and a type byte. The flags (1 byte) and the 128 bit MIDI service UUID fill 21 bytes of the
// advert, so the name rides in the scan response: beside them it would need 35 and the stack would drop it
const size_t kBleAdvertMax = 31;
constexpr size_t bleFieldBytes(size_t payload) { return 2 + payload; }
const char kBleName[] = "MELOPHOS Hub";
constexpr size_t kBleAdvertBytes = bleFieldBytes(1) + bleFieldBytes(16);
constexpr size_t kBleScanResponseBytes = bleFieldBytes(sizeof kBleName - 1);
static_assert(kBleAdvertBytes <= kBleAdvertMax, "the advert must fit one legacy packet");
static_assert(kBleScanResponseBytes <= kBleAdvertMax, "the scan response must fit one legacy packet");

// an identity address: 6 bytes and a type (0 public, 1 random)
struct PeerAddr {
    uint8_t bytes[6] = {0, 0, 0, 0, 0, 0};
    uint8_t type = 0;
    bool operator==(const PeerAddr &o) const { return type == o.type && memcmp(bytes, o.bytes, 6) == 0; }
    bool isZero() const {
        for (uint8_t b : bytes) {
            if (b != 0) {
                return false;
            }
        }
        return true;
    }
};

// one connection as the stack holds it, read back after radio events were lost (BlePort::links)
struct BleLinkInfo {
    uint16_t handle = 0;
    bool encrypted = false;  // encrypted on a stored bond: what the lost Encrypted event would have said
    PeerAddr id;             // the identity address the stack resolved
};

// the radio side of Bluetooth MIDI. The real one is NimBLE: the standard
// service 03B80E5A-EDE8-4B33-A751-6CE34EC4C700 and its characteristic
// 7772E5DB-3868-4112-A1A9-F2669D106BF3.
class BlePort {
   public:
    virtual ~BlePort() {}
    // true once the stack advertises (or already did). False when it refused: the link asks again at its next tick
    virtual bool startAdvertising() = 0;
    // true once the stack has stopped advertising (or was not). False when it refused: asked again the same way
    virtual bool stopAdvertising() = 0;
    // one packet to the connection on this handle and to no other. False when the stack could not take it (no
    // buffer free, link gone)
    virtual bool notify(uint16_t handle, const uint8_t *data, size_t length) = 0;
    // true while the stack still holds a connection on this handle (ble_gap_conn_find on the board). The glue
    // hands radio events over through a queue that drops them when it is full, so a lost disconnect is found
    // by asking rather than by waiting for an event that will never come
    virtual bool linkUp(uint16_t handle) = 0;
    // ends a connection the hub no longer wants (ble_gap_terminate on the board): the trusted host that a
    // newly accepted or reconnecting device replaces
    virtual void endLink(uint16_t handle) = 0;
    // the connections the stack holds now, at most cap of them, written to out. Returns how many. Read only
    // after radio events were lost, to learn what those events would have said
    virtual size_t links(BleLinkInfo *out, size_t cap) = 0;
};

// the devices the owner has accepted, at most 4 (the oldest goes when a fifth is added). Stored as text
// "AABBCCDDEEFF/0 AABBCCDDEEFF/1": hex of the six bytes, a slash and the type.
class AcceptedPeers {
   public:
    static const size_t kMax = 4;
    static const size_t kTextMax = kMax * 16 + 1;
    bool contains(const PeerAddr &a) const {
        for (size_t i = 0; i < n_; i++) {
            if (list_[i] == a) {
                return true;
            }
        }
        return false;
    }
    bool add(const PeerAddr &a);
    size_t count() const { return n_; }
    void toText(char *out, size_t cap) const;
    // false when the text is not a list: the list is then left empty
    bool fromText(const char *text);

   private:
    PeerAddr list_[kMax];
    size_t n_ = 0;
};

// who may talk to the hub over Bluetooth. A guide light written by a stranger's phone would be a
// way to flash the bar, so writes are accepted only on an encrypted, bonded link and a new
// device can bond only while pairing has been opened on purpose (serial command `ble pair` now,
// the button once the board has one) for a short window.
class PairingWindow {
   public:
    static const uint32_t kOpenMs = 120000;
    void open(uint32_t nowMs) {
        until_ = nowMs + kOpenMs;
        isOpen_ = true;
    }
    bool allowed(uint32_t nowMs) const { return isOpen_ && (int32_t)(until_ - nowMs) > 0; }
    // open until close() is called, even once its time is up: BleMidiLink::tick closes it then
    bool isOpen() const { return isOpen_; }
    // what is left of the window, 0 once it has closed. Counted from open(), on the same clock as allowed()
    uint32_t msLeft(uint32_t nowMs) const { return allowed(nowMs) ? until_ - nowMs : 0; }
    void close() { isOpen_ = false; }

   private:
    uint32_t until_ = 0;
    bool isOpen_ = false;
};

// connection state and both directions of the data:
//   in   the host's note-on and note-off drive GuideSet (guide lights, never
//        counted as played notes). All notes off, a disconnect and a new
//        connection clear it so a lost note-off cannot leave a light stuck.
//   out  played notes go back to the host as MIDI input, at most 8 queued
//        (oldest dropped and counted), one packet per notification.
class BleMidiLink : public MidiSink {
   public:
    static const size_t kOutQueue = 8;
    static const size_t kMaxPacketNotes = 3;  // 3 x 5 bytes fits a 20 byte payload at the default MTU of 23

    BleMidiLink(BlePort &port, GuideSet &guides) : port_(port), guides_(guides) {}

    // ---- advertising. The hub can be found while it can take a device: with nothing connected and while the
    // pairing window is open with nobody waiting, so one new device can join beside the host. Never otherwise
    // while a host is connected. A connection ends a legacy advert by itself (Bluetooth Core, Vol 4 Part E,
    // 7.8.9), so every connect counts as a stop and the stack is asked only for the changes that remain
    void begin() { updateAdvertising(); }
    // call once per loop: closes the pairing window once its time is up and asks the stack again for an
    // advert change it refused
    void tick(uint32_t nowMs);
    // what the stack last agreed to
    bool advertising() const { return advertising_; }
    bool pairingOpen() const { return window_.isOpen(); }
    // whole seconds left in the pairing window, rounded down: what the hub prints when a device starts waiting.
    // The two minutes count from `ble pair`, so a device that connects late has less
    uint32_t pairingSecondsLeft(uint32_t nowMs) const { return window_.msLeft(nowMs) / 1000; }
    // a central connected. False means refuse it: it is not bonded and pairing is not open
    bool acceptConnection(bool bonded, uint32_t nowMs);
    void openPairing(uint32_t nowMs) {
        window_.open(nowMs);
        updateAdvertising();
    }
    // the link became encrypted (bonded). Until then nothing a peer writes counts
    void onEncrypted(bool encrypted) { encrypted_ = encrypted; }
    bool encrypted() const { return encrypted_; }
    // ---- peers. The Bluetooth stack stores a bond as soon as a device pairs, before the owner has said yes and
    // keeps it across restarts. So "the stack says it is bonded" proves nothing here. The hub keeps its OWN
    // list of accepted devices by identity address (the address the bond resolves to, which is the same for a
    // phone that changes its random address). A device not on the list is never trusted, on any connection:
    //   Trusted   on the list
    //   Waiting   not on the list, the pairing window is open and nobody else is waiting. None of its writes
    //             is applied or queued until the owner confirms it (`ble accept` on serial, the button later)
    //   Refused   anything else
    // The disconnect of a waiting or refused device never touches the trusted host's link or lights and its
    // bond is deleted at once (takeBondToDelete), as is any bond found at start-up that is not on the list.
    // One host is trusted at a time. A device the owner accepts takes the place of the host connected before
    // it, as does an accepted device that connects. The old link is ended (BlePort::endLink) so it does not
    // linger unheard. Its later disconnect matches nothing and changes nothing
    enum class Peer : uint8_t { Refused, Waiting, Trusted };
    // connection handles run from 0x0000 to 0x0EFF (Bluetooth Core, Vol 4 Part E, 7.7.65.1, LE Connection
    // Complete), so 0 is a valid handle and "none" needs a value outside the range
    static constexpr uint16_t kMaxHandle = 0x0EFF;
    static constexpr uint16_t kNoHandle = 0xFFFF;
    Peer onPeerConnect(uint16_t handle, const PeerAddr &addr, uint32_t nowMs);
    void onPeerEncrypted(uint16_t handle);
    // once pairing finishes the stack knows the device's identity address, which can differ from the address it
    // connected with (a phone's random address). The waiting device is then known by that one
    void onPeerIdentity(uint16_t handle, const PeerAddr &addr);
    void onPeerReceive(uint16_t handle, const uint8_t *data, size_t length, uint32_t nowMs);
    void onPeerDisconnect(uint16_t handle);
    // the owner confirms the device that is waiting. False when none is
    bool acceptWaiting();
    uint16_t waitingHandle() const { return waiting_; }
    uint16_t trustedHandle() const { return trusted_; }
    // drops a waiting device whose window has closed. True when one was dropped
    bool expireWaiting(uint32_t nowMs);
    // call once per loop, after the radio events: a trusted or waiting link the stack no longer holds is
    // treated as disconnected. Without it a lost disconnect leaves the link counted as up (and ble_midi in the
    // status) and the hub never advertises again
    void checkLinks();
    // the glue's event queue was full and count radio events were lost. The next reconcile compares the link
    // with the stack
    void onEventsDropped(uint32_t count) {
        droppedEvents_ += count;
        reconcileDue_ = true;
    }
    uint32_t droppedEvents() const { return droppedEvents_; }
    // once after lost events: a trusted or waiting link the stack no longer holds counts as disconnected, a
    // connection the link never heard of is ended (its connect was lost, so it was never checked against the
    // list), a stranger found on the trusted handle or with another identity on the waiting handle is ended
    // (both events of a swap can be lost in one stall), a pairing whose event was lost is read back and the
    // advert is set again. A lost subscribe cannot be read back (NimBLE keeps it per connection behind its own
    // lock), so that host has to subscribe again.
    // True when it ran
    bool reconcile();
    static const size_t kMaxLinks = 8;  // more than the stack holds at once (three in NimBLE-Arduino 2.5.2)
    // at start-up: every bond the stack holds that is not on the list is queued for deletion
    void auditBonds(const PeerAddr *bonds, size_t count);
    // the next bond the glue must delete, false when none
    bool takeBondToDelete(PeerAddr &out);
    // a factory reset: the list in memory is emptied, the trusted and waiting links are ended and pairing
    // closes. The glue deletes every bond. Without it a later accept would store the wiped list back
    void forgetAccepted();
    // the list, as text for storage. loadAccepted replaces the list from that text (false if it does not parse)
    AcceptedPeers &accepted() { return accepted_; }
    // true once after the list changed: the glue stores it
    bool takeAcceptedChanged() {
        bool c = acceptedChanged_;
        acceptedChanged_ = false;
        return c;
    }

    void onConnect();
    void onDisconnect();
    void onSubscribe(bool enabled) { subscribed_ = enabled; }
    // a host subscribes to notifications as soon as it connects, often while it is still waiting for the
    // owner. That choice is kept and applied when the owner accepts it, so played notes flow without a reconnect
    void onPeerSubscribe(uint16_t handle, bool enabled);
    // an input the status reports: a trusted host on an encrypted link
    bool active() const { return connected_ && encrypted_; }
    void onReceive(const uint8_t *data, size_t length, uint32_t nowMs);
    // a note the player pressed
    void queueOut(const NoteEvent &event);
    // call once per loop: sends at most one packet, to the trusted host's connection only
    void pump();

    bool connected() const { return connected_; }
    bool subscribed() const { return subscribed_; }
    uint32_t outDropped() const { return outDropped_; }
    const MidiStats &inStats() const { return parser_.stats(); }
    uint32_t badPackets() const { return parser_.badPackets(); }

    void note(const NoteEvent &event) override { guides_.set(event.note, event.velocity > 0); }
    void allNotesOff(uint8_t) override { guides_.clear(); }

   private:
    BlePort &port_;
    GuideSet &guides_;
    BleMidiParser parser_;
    bool connected_ = false;
    bool encrypted_ = false;
    AcceptedPeers accepted_;
    bool acceptedChanged_ = false;
    PeerAddr deleteQueue_[4];
    size_t deleteCount_ = 0;
    PeerAddr waitingAddr_;
    void queueDelete(const PeerAddr &a);
    // ends the trusted host's link through the port and forgets it, before another device takes its place
    void endTrusted();
    // onPeerConnect without the advert: a connect on a held handle must not advertise in between
    Peer admit(uint16_t handle, const PeerAddr &addr, uint32_t nowMs);
    // the trusted link is gone: its state, lights and queued notes with it
    void linkDown();
    void dropTrusted();
    // the waiting device is gone. Its bond goes too unless it is the same device back again
    void dropWaiting(bool forgetBond);
    // starts or stops the advert so it matches the rule above. A refusal leaves advertising_ as it was, so
    // the next call (each tick) asks again
    void updateAdvertising();
    bool advertising_ = false;
    bool advertRecheck_ = false;  // ask the stack even if advertising_ matches: lost events may have hidden a change
    bool reconcileDue_ = false;
    uint32_t droppedEvents_ = 0;
    uint16_t trusted_ = kNoHandle;
    uint16_t waiting_ = kNoHandle;
    bool waitingEncrypted_ = false;
    bool waitingSubscribed_ = false;
    uint32_t waitingSinceMs_ = 0;
    PairingWindow window_;
    bool subscribed_ = false;
    NoteEvent out_[kOutQueue];
    size_t outCount_ = 0;
    uint32_t outDropped_ = 0;
};

}  // namespace melophos
