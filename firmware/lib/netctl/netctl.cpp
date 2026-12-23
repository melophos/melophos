#include "netctl.h"

#include <stdio.h>

namespace melophos {

void NetworkController::begin() {
    BootStart b = peekBoot(counter_);
    boot_ = b.boot;
    bootLost_ = b.kind == BootStart::Lost;
    if (bootLost_) {
        platform_.say("boot: the boot counter is lost: nothing will be published until the hub pairs again as a new device or its secret is rotated");
    }
}

bool NetworkController::commit(uint32_t boot) {
    commitRefused_ = !commitBoot(counter_, boot);
    return !commitRefused_;
}

bool NetworkController::restartCounter() {
    uint32_t now = clock_.nowMs();
    if (restartTried_ && (uint32_t)(now - lastRestartMs_) < 60000) {
        return false;  // each try erases a sector: a flash that refuses is not worn out by a try on every pass
    }
    restartTried_ = true;
    lastRestartMs_ = now;
    if (!counter_.restartForNewDevice()) {
        return false;
    }
    BootStart b = peekBoot(counter_);
    if (b.kind == BootStart::Lost) {
        return false;
    }
    boot_ = b.boot;
    bootLost_ = false;
    platform_.say("boot: the boot counter was started again for a new device");
    return true;
}

void NetworkController::closeLink() {
    if (link_ != nullptr) {
        platform_.closeLink(link_);
        link_ = nullptr;
    }
}

void NetworkController::showCode() {
    if (pairing_.code()[0] == '\0') {
        return;
    }
    uint32_t now = clock_.nowMs();
    if (!codeShown_ || now - lastCodeMs_ > 15000) {
        codeShown_ = true;
        lastCodeMs_ = now;
        char line[120];
        snprintf(line, sizeof line, "pairing: type %s into the Studio. Anyone who reads this code can claim the hub", pairing_.code());
        platform_.say(line);
    }
}

void NetworkController::warn(const char *text) {
    uint32_t now = clock_.nowMs();
    if (!warned_ || now - lastWarnMs_ > 60000) {
        warned_ = true;
        lastWarnMs_ = now;
        platform_.say(text);
    }
}

void NetworkController::step(bool wifiUp) {
    uint32_t now = clock_.nowMs();
    // storage is read once a second, not on every 20 ms pass
    if (!readyKnown_ || now - readyAtMs_ >= 1000) {
        ready_ = identity_.readyForTls() || identity_.readyInsecure();
        readyKnown_ = true;
        readyAtMs_ = now;
    }
    if (!wifiUp) {
        return;
    }
    char id[70], secret[70];
    bool haveIdentity = identity_.device(id, sizeof id, secret, sizeof secret);
    if (unclaim_) {
        unclaim_ = false;
        platform_.say(pairing_.unclaim() ? "unclaim: the claim was removed, the hub pairs again as a new device"
                                         : "unclaim: the server did not remove the claim (it can only be undone within 15 minutes)");
        closeLink();
        claimShown_ = false;
        haveIdentity = identity_.device(id, sizeof id, secret, sizeof secret);
    }
    if (!started_) {
        pairing_.begin();  // a restart: carry on from what storage says and load the hour's request count
        started_ = true;
    }
    if (!haveIdentity) {
        if (pairing_.state() == PairingFsm::State::Paired) {
            pairing_.begin();
        }
        closeLink();
        claimShown_ = false;
        // a new identity is a new device: the server remembers nothing of it and lets it start anywhere up to
        // 1 000 000, so a damaged counter or one past that starts again here (after 'provision clear device', a
        // factory reset or an unclaim). Until it works no identity is asked for: one taken now could not be used
        if (needsNewStart() && !restartCounter()) {
            warn("boot: the boot counter could not be started again (the flash refused it), so the hub does not pair yet. It tries again every minute");
            return;
        }
        pairing_.tick();
        showCode();
        return;
    }
    pairing_.tick();
    if (pairing_.lastReplyUnreadable()) {
        // pairing cannot finish and the broker is not tried until a reply is read in full, so the owner is told why
        warn("pairing: the server's reply could not be read in full, so the hub keeps asking. If this lasts more than a few minutes, check that the hub and the server run the same release");
    }
    if (pairing_.state() != PairingFsm::State::Paired) {
        showCode();  // no broker login exists until the server says paired, so the hub does not even try
        return;
    }
    if (!pairing_.refreshed()) {
        return;  // still asking the server who claimed it and which boot it saw last
    }
    if (!claimShown_) {
        claimShown_ = true;
        if (pairing_.claimedBy()[0] == '\0') {
            // the reply paired the hub without naming who claimed it, so the owner is sent to the Studio to check
            platform_.say("pairing: the server did not say who claimed this hub. Check its owner in the Studio within 15 minutes");
        } else {
            // the longest name and time the pairing state can hold both fit, so the warning is never cut short
            char line[256];
            snprintf(line, sizeof line, "pairing: this hub was claimed by %s. If that is not you, send 'unclaim' within 15 minutes (until %s)",
                     pairing_.claimedBy(), pairing_.undoUntil());
            platform_.say(line);
        }
    }
    if (pairing_.lastBoot() == 0 && needsNewStart()) {
        // the server remembers no boot of this hub (a rotated secret clears what it knew): as for a new device, the
        // counter starts again from the highest number it can still read. While the server remembers one it stays
        // lost: any number it guessed could be refused for ever
        restartCounter();
    }
    if (bootLost_) {
        warn("boot: this hub's boot counter was lost, so it publishes nothing. To pair it again send 'provision clear device' "
             "or rotate its secret in the Studio and enter the new one with 'provision device'. Use 'factory-reset' only to hand the hub on");
        return;
    }
    outOfRange_ = !bootInRange(boot_, pairing_.lastBoot());
    if (outOfRange_) {
        char line[300];
        snprintf(line, sizeof line,
                 "boot: this hub's boot number %lu is out of the server's range (it last saw %lld), so nothing is published. To pair it again "
                 "send 'provision clear device' or rotate its secret in the Studio and enter the new one with 'provision device'",
                 (unsigned long)boot_, (long long)pairing_.lastBoot());
        warn(line);
        return;
    }
    if (!ready_) {
        return;
    }
    if (link_ == nullptr) {
        char host[70];
        uint16_t port;
        if (!identity_.broker(host, sizeof host, port)) {
            return;
        }
        link_ = platform_.openLink(host, port, id, secret, boot_, this);
        if (link_ == nullptr) {
            return;
        }
    }
    if (clearStale_) {
        clearStale_ = false;
        char line[96];
        snprintf(line, sizeof line, "queue: %lu held session(s) with a date the server would skip were dropped", (unsigned long)link_->clearStale());
        platform_.say(line);
    }
    link_->setStatus(platform_.status());
    link_->pump();
    if (commitRefused_) {
        // the link backs off as for any failure and asks again at each connect
        warn("boot: the boot number could not be stored (the flash refused it), so nothing is published. The hub tries again at each connect");
    }
    bool up = link_->connected();
    if (up && !wasUp_) {
        pairing_.requestTimeCheck();  // every reconnect asks the server for the time
    }
    wasUp_ = up;
    everConnected_ = link_->everConnected();
    if (link_->loginRefusals() >= 2) {
        // the login is wrong, removed or the hub was un-claimed: treat it like a 401
        platform_.say("mqtt: the broker refused this hub's login (not authorised), so pairing starts again");
        pairing_.onUnauthorised();
        closeLink();
    }
}

}  // namespace melophos
