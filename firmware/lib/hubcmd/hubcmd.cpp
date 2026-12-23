#include "hubcmd.h"

#include <string.h>

#include "profilecmd.h"
#include "textout.h"

namespace melophos {
namespace hubcmd {

namespace {

bool idChar(char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_';
}

bool refuse(const char *why, char *reply, size_t cap) {
    TextOut o(reply, cap);
    o.raw("{\"ok\":false,\"message\":");
    o.str(why);
    o.raw("}");
    return !o.overflowed();
}

}  // namespace

bool parse(const char *line, size_t length, Framed &out) {
    if (line == nullptr || length > kLineMax) {
        return false;
    }
    size_t at = 0;
    while (at < length && idChar(line[at])) {
        at++;
    }
    if (at < kIdMin || at > kIdMax || at >= length || line[at] != ' ') {
        return false;
    }
    memcpy(out.id, line, at);
    out.id[at] = '\0';
    at++;
    size_t digits = 0;
    int64_t expires = 0;
    while (at < length && line[at] >= '0' && line[at] <= '9') {
        if (++digits > 12) {
            return false;  // past the year 33000: not a real expiry
        }
        expires = expires * 10 + (line[at] - '0');
        at++;
    }
    if (digits == 0 || at >= length || line[at] != ' ') {
        return false;
    }
    at++;
    if (at >= length || memchr(line + at, '\0', length - at) != nullptr) {
        return false;
    }
    out.expires = expires;
    out.command = line + at;
    out.commandLength = length - at;
    return true;
}

Freshness freshness(int64_t expires, int64_t nowS) {
    if (nowS <= 0) {
        return Freshness::NoClock;
    }
    if (nowS > expires) {
        return Freshness::Expired;
    }
    if (expires - nowS > kMaxAheadS) {
        return Freshness::TooFarAhead;
    }
    return Freshness::Ok;
}

bool buildAck(const char *id, const char *reply, char *out, size_t cap) {
    TextOut o(out, cap);
    o.raw("{\"id\":");
    o.str(id);
    o.raw(",\"reply\":");
    o.raw(reply);
    o.raw("}");
    return !o.overflowed();
}

bool SeenIds::contains(const char *id) const {
    for (size_t i = 0; i < kRemembered; i++) {
        if (ids_[i][0] != '\0' && strcmp(ids_[i], id) == 0) {
            return true;
        }
    }
    return false;
}

void SeenIds::remember(const char *id) {
    strncpy(ids_[next_], id, kIdMax);
    ids_[next_][kIdMax] = '\0';
    next_ = (next_ + 1) % kRemembered;
}

bool Mailbox::offerCommand(const uint8_t *data, size_t length) {
    LockGuard g(*lock_);
    if (commandWaiting_ || length > sizeof command_) {
        return false;
    }
    memcpy(command_, data, length);
    commandLength_ = length;
    commandWaiting_ = true;
    return true;
}

bool Mailbox::takeCommand(char *out, size_t cap, size_t &length) {
    LockGuard g(*lock_);
    if (!commandWaiting_ || commandLength_ > cap) {
        return false;
    }
    memcpy(out, command_, commandLength_);
    length = commandLength_;
    commandWaiting_ = false;
    return true;
}

bool Mailbox::offerAck(const char *data, size_t length) {
    LockGuard g(*lock_);
    if (ackWaiting_ || length > sizeof ack_) {
        return false;
    }
    memcpy(ack_, data, length);
    ackLength_ = length;
    ackWaiting_ = true;
    return true;
}

bool Mailbox::takeAck(char *out, size_t cap, size_t &length) {
    LockGuard g(*lock_);
    if (!ackWaiting_ || ackLength_ > cap) {
        return false;
    }
    memcpy(out, ack_, ackLength_);
    length = ackLength_;
    ackWaiting_ = false;
    return true;
}

bool Runner::runOne(int64_t nowS, bool *activeChanged) {
    if (activeChanged) {
        *activeChanged = false;
    }
    size_t length = 0;
    if (!box_.takeCommand(line_, sizeof line_, length)) {
        return false;
    }
    Framed f;
    if (!parse(line_, length, f) || seen_.contains(f.id)) {
        dropped_++;
        return true;
    }
    seen_.remember(f.id);
    switch (freshness(f.expires, nowS)) {
        case Freshness::NoClock:
            refuse("the hub has no believed time yet so it cannot tell whether the command is still valid: try again "
                   "in a minute",
                   reply_, sizeof reply_);
            break;
        case Freshness::Expired:
            refuse("the command expired before the hub could run it: send it again", reply_, sizeof reply_);
            break;
        case Freshness::TooFarAhead:
            refuse("the command's expiry is too far ahead of the hub's clock: check the server's time", reply_,
                   sizeof reply_);
            break;
        case Freshness::Ok:
            handleProfileCommand(store_, f.command, f.commandLength, reply_, sizeof reply_, activeChanged);
            break;
    }
    if (!buildAck(f.id, reply_, ack_, sizeof ack_) || !box_.offerAck(ack_, strlen(ack_))) {
        dropped_++;  // the last ack has not gone out yet: the server times this one out
    }
    return true;
}

}  // namespace hubcmd
}  // namespace melophos
