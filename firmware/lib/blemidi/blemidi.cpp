#include "blemidi.h"

#include <string.h>

namespace melophos {

bool BleMidiLink::acceptConnection(bool bonded, uint32_t nowMs) {
    return bonded || window_.allowed(nowMs);
}

bool AcceptedPeers::add(const PeerAddr &a) {
    if (a.isZero()) {
        return false;
    }
    if (contains(a)) {
        return true;
    }
    if (n_ == kMax) {
        for (size_t i = 1; i < kMax; i++) {
            list_[i - 1] = list_[i];
        }
        n_--;
    }
    list_[n_++] = a;
    return true;
}

void AcceptedPeers::toText(char *out, size_t cap) const {
    static const char *hex = "0123456789ABCDEF";
    size_t o = 0;
    for (size_t i = 0; i < n_ && o + 16 < cap; i++) {
        if (i > 0) {
            out[o++] = ' ';
        }
        for (int k = 0; k < 6; k++) {
            out[o++] = hex[list_[i].bytes[k] >> 4];
            out[o++] = hex[list_[i].bytes[k] & 15];
        }
        out[o++] = '/';
        out[o++] = (char)('0' + (list_[i].type & 1));
    }
    if (cap > 0) {
        out[o < cap ? o : cap - 1] = '\0';
    }
}

bool AcceptedPeers::fromText(const char *text) {
    n_ = 0;
    if (text == nullptr) {
        return false;
    }
    auto nib = [](char c) -> int {
        return c >= '0' && c <= '9' ? c - '0' : (c >= 'A' && c <= 'F' ? c - 'A' + 10 : (c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1));
    };
    const char *p = text;
    while (*p != '\0') {
        PeerAddr a;
        for (int k = 0; k < 6; k++) {
            int hi = nib(p[0]);
            int lo = hi < 0 ? -1 : nib(p[1]);
            if (hi < 0 || lo < 0) {
                n_ = 0;
                return false;
            }
            a.bytes[k] = (uint8_t)(hi * 16 + lo);
            p += 2;
        }
        if (p[0] != '/' || (p[1] != '0' && p[1] != '1')) {
            n_ = 0;
            return false;
        }
        a.type = (uint8_t)(p[1] - '0');
        p += 2;
        if (*p == ' ') {
            p++;
        } else if (*p != '\0') {
            n_ = 0;
            return false;
        }
        if (!add(a)) {
            n_ = 0;
            return false;
        }
    }
    return true;
}

void BleMidiLink::queueDelete(const PeerAddr &a) {
    if (a.isZero() || accepted_.contains(a)) {
        return;  // never delete the bond of an accepted device
    }
    for (size_t i = 0; i < deleteCount_; i++) {
        if (deleteQueue_[i] == a) {
            return;
        }
    }
    if (deleteCount_ < 4) {
        deleteQueue_[deleteCount_++] = a;
    }
}

bool BleMidiLink::takeBondToDelete(PeerAddr &out) {
    if (deleteCount_ == 0) {
        return false;
    }
    out = deleteQueue_[0];
    for (size_t i = 1; i < deleteCount_; i++) {
        deleteQueue_[i - 1] = deleteQueue_[i];
    }
    deleteCount_--;
    return true;
}

void BleMidiLink::auditBonds(const PeerAddr *bonds, size_t count) {
    for (size_t i = 0; i < count; i++) {
        queueDelete(bonds[i]);
    }
}

BleMidiLink::Peer BleMidiLink::onPeerConnect(uint16_t handle, const PeerAddr &addr, uint32_t nowMs) {
    if (handle > kMaxHandle) {
        return Peer::Refused;
    }
    advertising_ = false;  // the new connection has ended the advert
    Peer peer = admit(handle, addr, nowMs);
    updateAdvertising();
    return peer;
}

BleMidiLink::Peer BleMidiLink::admit(uint16_t handle, const PeerAddr &addr, uint32_t nowMs) {
    if (addr.isZero()) {
        return Peer::Refused;
    }
    // the stack only reuses a handle once its link has ended, so a connect on a handle still held here means
    // the disconnect was lost on the way (the event queue drops when full): the old link is dropped first
    if (handle == trusted_) {
        dropTrusted();
    } else if (handle == waiting_) {
        // the same device back again is still the one the owner is about to accept, so its bond stays
        dropWaiting(!(addr == waitingAddr_));
    }
    if (accepted_.contains(addr)) {
        endTrusted();  // one host at a time: the newest takes the place of the one connected before it
        trusted_ = handle;
        onConnect();
        return Peer::Trusted;
    }
    // not on the list: whatever bond the stack holds for it is not to be kept
    if (window_.allowed(nowMs) && waiting_ == kNoHandle) {
        waiting_ = handle;
        waitingAddr_ = addr;
        waitingEncrypted_ = false;
        waitingSubscribed_ = false;
        waitingSinceMs_ = nowMs;
        return Peer::Waiting;
    }
    queueDelete(addr);
    return Peer::Refused;
}

void BleMidiLink::onPeerEncrypted(uint16_t handle) {
    if (handle > kMaxHandle) {
        return;
    }
    if (handle == trusted_) {
        onEncrypted(true);
    } else if (handle == waiting_) {
        waitingEncrypted_ = true;  // bonded but not confirmed: still nothing is applied
    }
}

void BleMidiLink::onPeerIdentity(uint16_t handle, const PeerAddr &addr) {
    if (handle <= kMaxHandle && handle == waiting_ && !addr.isZero()) {
        waitingAddr_ = addr;
    }
}

void BleMidiLink::onPeerReceive(uint16_t handle, const uint8_t *data, size_t length, uint32_t nowMs) {
    if (handle > kMaxHandle || handle != trusted_) {
        return;  // from a waiting, refused or unknown device: dropped, not applied and not queued
    }
    onReceive(data, length, nowMs);
}

void BleMidiLink::onPeerDisconnect(uint16_t handle) {
    if (handle > kMaxHandle) {
        return;
    }
    if (handle == trusted_) {
        dropTrusted();
    } else if (handle == waiting_) {
        dropWaiting(true);  // it left without being accepted: its bond goes at once
    }
    // a refused one was already queued for deletion when it connected. The real host's link is untouched
    updateAdvertising();
}

void BleMidiLink::dropTrusted() {
    trusted_ = kNoHandle;
    linkDown();
}

void BleMidiLink::dropWaiting(bool forgetBond) {
    if (forgetBond) {
        queueDelete(waitingAddr_);
    }
    waiting_ = kNoHandle;
    waitingEncrypted_ = false;
    waitingSubscribed_ = false;
}

void BleMidiLink::onPeerSubscribe(uint16_t handle, bool enabled) {
    if (handle > kMaxHandle) {
        return;
    }
    if (handle == trusted_) {
        onSubscribe(enabled);
    } else if (handle == waiting_) {
        waitingSubscribed_ = enabled;  // kept for the accept: the link counts as subscribed only from then on
    }
}

bool BleMidiLink::acceptWaiting() {
    if (waiting_ == kNoHandle) {
        return false;
    }
    accepted_.add(waitingAddr_);
    acceptedChanged_ = true;
    endTrusted();  // one host at a time: the device the owner accepts replaces the one connected now
    trusted_ = waiting_;
    waiting_ = kNoHandle;
    onConnect();
    if (waitingEncrypted_) {
        onEncrypted(true);
    }
    // onConnect starts a link unsubscribed. The host subscribed while it waited and will not do so again
    subscribed_ = waitingSubscribed_;
    waitingEncrypted_ = false;
    waitingSubscribed_ = false;
    // the advert needs no change: it stopped when this device connected and a host is connected now
    window_.close();
    return true;
}

void BleMidiLink::forgetAccepted() {
    accepted_ = AcceptedPeers();
    acceptedChanged_ = false;  // the flash was erased with the rest: nothing to store
    if (trusted_ != kNoHandle) {
        port_.endLink(trusted_);
        dropTrusted();
    }
    if (waiting_ != kNoHandle) {
        port_.endLink(waiting_);
        dropWaiting(false);  // every bond goes with the reset
    }
    window_.close();
    updateAdvertising();
}

void BleMidiLink::checkLinks() {
    // a link the stack no longer holds had its disconnect event lost on the way: handle it as that event would
    if (trusted_ != kNoHandle && !port_.linkUp(trusted_)) {
        onPeerDisconnect(trusted_);
    }
    if (waiting_ != kNoHandle && !port_.linkUp(waiting_)) {
        onPeerDisconnect(waiting_);
    }
}

void BleMidiLink::endTrusted() {
    if (trusted_ != kNoHandle) {
        // the stack is asked to end the link. Its disconnect event comes later and then matches nothing
        port_.endLink(trusted_);
        trusted_ = kNoHandle;
    }
}

bool BleMidiLink::expireWaiting(uint32_t nowMs) {
    if (waiting_ != kNoHandle && !window_.allowed(nowMs)) {
        dropWaiting(true);
        window_.close();  // its time is up: closed now so the advert below does not count it as open
        updateAdvertising();
        return true;
    }
    return false;
}

void BleMidiLink::tick(uint32_t nowMs) {
    if (window_.isOpen() && !window_.allowed(nowMs)) {
        window_.close();
    }
    updateAdvertising();
}

void BleMidiLink::updateAdvertising() {
    bool want = waiting_ == kNoHandle && (trusted_ == kNoHandle || window_.isOpen());
    if (want == advertising_ && !advertRecheck_) {
        return;
    }
    if (want ? port_.startAdvertising() : port_.stopAdvertising()) {
        advertising_ = want;
        advertRecheck_ = false;
    }
}

bool BleMidiLink::reconcile() {
    if (!reconcileDue_) {
        return false;
    }
    reconcileDue_ = false;
    advertRecheck_ = true;  // a lost connect stopped the advert without the link hearing of it
    checkLinks();
    BleLinkInfo live[kMaxLinks];
    size_t n = port_.links(live, kMaxLinks);
    for (size_t i = 0; i < n && i < kMaxLinks; i++) {
        const BleLinkInfo &l = live[i];
        if (l.handle > kMaxHandle) {
            continue;
        }
        if (l.handle == trusted_) {
            if (!accepted_.contains(l.id)) {
                // the host left and a stranger took its handle, both events lost: the stranger is not the host
                dropTrusted();
                port_.endLink(l.handle);
                queueDelete(l.id);
            } else if (encrypted_ && !l.encrypted) {
                // encryption never ends on a live link, so this is a new one: another accepted device took the
                // host's handle in the same stall. It starts as a fresh link until its own pairing is reported
                onConnect();
            } else {
                onEncrypted(l.encrypted);
            }
        } else if (l.handle == waiting_) {
            // a link's identity changes only when it pairs. A different identity on a link the hub already knew
            // as paired or on one still unpaired is another device, which `ble accept` must never reach
            if (!(l.id == waitingAddr_) && (waitingEncrypted_ || !l.encrypted)) {
                dropWaiting(true);
                port_.endLink(l.handle);
                queueDelete(l.id);
            } else if (l.encrypted) {
                onPeerIdentity(waiting_, l.id);
                waitingEncrypted_ = true;
            }
        } else {
            port_.endLink(l.handle);
        }
    }
    updateAdvertising();
    return true;
}

void BleMidiLink::onConnect() {
    connected_ = true;
    encrypted_ = false;
    subscribed_ = false;
    guides_.clear();
    parser_.reset();
    outCount_ = 0;
}

void BleMidiLink::onDisconnect() {
    linkDown();
    updateAdvertising();  // so the next central can find the hub without a reset
}

void BleMidiLink::linkDown() {
    connected_ = false;
    encrypted_ = false;
    subscribed_ = false;
    guides_.clear();
    parser_.reset();
    outCount_ = 0;
}

void BleMidiLink::onReceive(const uint8_t *data, size_t length, uint32_t nowMs) {
    if (!connected_ || !encrypted_) {
        return;  // writes from a link that is not bonded and encrypted are ignored
    }
    parser_.feedPacket(data, length, nowMs, *this);
}

void BleMidiLink::queueOut(const NoteEvent &event) {
    if (!connected_ || !subscribed_ || !encrypted_) {
        return;
    }
    if (outCount_ == kOutQueue) {
        memmove(&out_[0], &out_[1], sizeof(NoteEvent) * (kOutQueue - 1));
        outCount_--;
        outDropped_++;
    }
    out_[outCount_++] = event;
}

void BleMidiLink::pump() {
    // to the trusted handle only: no handle is "every connection" to NimBLE, a waiting device's among them
    if (trusted_ == kNoHandle || !connected_ || !subscribed_ || outCount_ == 0) {
        return;
    }
    // one header, then a timestamp and three bytes per note. The header and
    // timestamps carry the low 13 bits of the clock
    uint8_t packet[1 + 4 * kMaxPacketNotes];
    size_t used = 0;
    size_t taken = 0;
    for (; taken < outCount_ && taken < kMaxPacketNotes; taken++) {
        uint8_t one[5];
        if (encodeBleNote(out_[taken], one) == 0) {
            continue;
        }
        if (used == 0) {
            packet[used++] = one[0];
        }
        memcpy(packet + used, one + 1, 4);
        used += 4;
    }
    if (used == 0) {
        outCount_ = 0;
        return;
    }
    if (port_.notify(trusted_, packet, used)) {
        memmove(&out_[0], &out_[taken], sizeof(NoteEvent) * (outCount_ - taken));
        outCount_ -= taken;
    }  // else keep them: the stack is busy and the next pump retries
}

}  // namespace melophos
