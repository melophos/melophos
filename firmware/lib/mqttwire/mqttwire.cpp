#include "mqttwire.h"

#include <string.h>

namespace melophos {

namespace {

bool putString(uint8_t *out, size_t cap, size_t &at, const char *s) {
    size_t n = strlen(s);
    if (n > 65535 || at + 2 + n > cap) {
        return false;
    }
    out[at++] = (uint8_t)(n >> 8);
    out[at++] = (uint8_t)n;
    memcpy(out + at, s, n);
    at += n;
    return true;
}

// remaining length is a 1 to 4 byte variable integer
size_t putRemaining(uint8_t *out, size_t value) {
    size_t n = 0;
    do {
        uint8_t b = (uint8_t)(value % 128);
        value /= 128;
        if (value > 0) {
            b |= 0x80;
        }
        out[n++] = b;
    } while (value > 0);
    return n;
}

}  // namespace

size_t buildConnect(uint8_t *out, size_t cap, const MqttWireConfig &c) {
    uint8_t body[300];
    size_t at = 0;
    static const uint8_t head[] = {0, 4, 'M', 'Q', 'T', 'T', 4, 0xC2};  // 3.1.1, user, password, clean session
    memcpy(body, head, sizeof head);
    at = sizeof head;
    body[at++] = (uint8_t)(c.keepAliveS >> 8);
    body[at++] = (uint8_t)c.keepAliveS;
    if (!c.clientId || !c.user || !c.password || c.clientId[0] == '\0' ||  //
        !putString(body, sizeof body, at, c.clientId) || !putString(body, sizeof body, at, c.user) ||
        !putString(body, sizeof body, at, c.password)) {
        return 0;
    }
    uint8_t rl[4];
    size_t rn = putRemaining(rl, at);
    if (1 + rn + at > cap) {
        return 0;
    }
    out[0] = 0x10;
    memcpy(out + 1, rl, rn);
    memcpy(out + 1 + rn, body, at);
    return 1 + rn + at;
}

size_t buildPublish(uint8_t *out, size_t cap, const char *topic, const uint8_t *payload, size_t length, bool qos1,
                    uint16_t packetId, bool dup) {
    size_t tl = topic ? strlen(topic) : 0;
    if (tl == 0 || tl > 255 || (length > 0 && payload == nullptr) || (qos1 && packetId == 0)) {
        return 0;
    }
    size_t remaining = 2 + tl + (qos1 ? 2 : 0) + length;
    uint8_t rl[4];
    if (remaining > 268435455) {
        return 0;
    }
    size_t rn = putRemaining(rl, remaining);
    if (1 + rn + remaining > cap) {
        return 0;
    }
    size_t at = 0;
    out[at++] = (uint8_t)(0x30 | (qos1 ? 0x02 : 0) | (dup ? 0x08 : 0));
    memcpy(out + at, rl, rn);
    at += rn;
    out[at++] = (uint8_t)(tl >> 8);
    out[at++] = (uint8_t)tl;
    memcpy(out + at, topic, tl);
    at += tl;
    if (qos1) {
        out[at++] = (uint8_t)(packetId >> 8);
        out[at++] = (uint8_t)packetId;
    }
    if (length) {
        memcpy(out + at, payload, length);
    }
    return at + length;
}

namespace {

InboundPacket simple(Inbound type, uint8_t code, uint16_t id) {
    return InboundPacket{type, code, id, nullptr, 0, nullptr, 0};
}

}  // namespace

size_t buildSubscribe(uint8_t *out, size_t cap, const char *topic, uint16_t packetId) {
    size_t tl = topic ? strlen(topic) : 0;
    if (tl == 0 || tl > 255 || packetId == 0) {
        return 0;
    }
    size_t remaining = 2 + 2 + tl + 1;  // packet id, topic length, topic, requested QoS
    if (2 + remaining > cap) {          // remaining is under 128 so its length takes one byte
        return 0;
    }
    size_t at = 0;
    out[at++] = 0x82;  // SUBSCRIBE with the reserved flags 0010 the standard requires
    out[at++] = (uint8_t)remaining;
    out[at++] = (uint8_t)(packetId >> 8);
    out[at++] = (uint8_t)packetId;
    out[at++] = 0;
    out[at++] = (uint8_t)tl;
    memcpy(out + at, topic, tl);
    at += tl;
    out[at++] = 0;  // QoS 0: a command that is lost times out at the server and the person can send it again
    return at;
}

InboundPacket InboundParser::finish() {
    uint8_t type = buf_[0];
    const uint8_t *body = buf_ + 1 + lengthBytes_;
    size_t n = remaining_;
    count_ = 0;
    need_ = 0;
    lengthBytes_ = 0;
    remaining_ = 0;
    if (type == 0x20 && n == 2) {
        if (body[0] > 1) {
            return fault();
        }
        return simple(Inbound::ConnAck, body[1], 0);
    }
    if (type == 0x40 && n == 2) {
        return simple(Inbound::PubAck, 0, (uint16_t)((body[0] << 8) | body[1]));
    }
    if (type == 0xD0 && n == 0) {
        return simple(Inbound::PingResp, 0, 0);
    }
    if (type == 0x90 && n == 3) {
        if (body[2] != 0x00 && body[2] != 0x80) {
            return fault();  // the hub asked for QoS 0 so nothing else may be granted
        }
        return simple(Inbound::SubAck, body[2], (uint16_t)((body[0] << 8) | body[1]));
    }
    if (type == 0x30 && n >= 2) {
        size_t tl = ((size_t)body[0] << 8) | body[1];
        if (tl == 0 || 2 + tl > n) {
            return fault();
        }
        return InboundPacket{Inbound::Publish, 0, 0, body + 2, tl, body + 2 + tl, n - 2 - tl};
    }
    return fault();  // a wrong length for the type
}

InboundPacket InboundParser::feed(uint8_t b) {
    InboundPacket none = simple(Inbound::None, 0, 0);
    if (bad_) {
        return simple(Inbound::Bad, 0, 0);
    }
    if (count_ == 0) {
        // the packets a hub may receive. A PUBLISH must be QoS 0 with no dup or retain flag: the hub subscribed at
        // QoS 0 and only the server may publish to its topic, never retained
        switch (b) {
            case 0x20:
            case 0x40:
            case 0x90:
            case 0xD0:
            case 0x30:
                break;
            default:
                return fault();
        }
        buf_[count_++] = b;
        return none;
    }
    buf_[count_++] = b;
    if (need_ == 0) {
        // still reading the remaining length, 7 bits a byte, low group first
        remaining_ |= (size_t)(b & 0x7F) << (7 * lengthBytes_);
        lengthBytes_++;
        if (b & 0x80) {
            if (lengthBytes_ == 4) {
                return fault();
            }
            return none;
        }
        if (remaining_ > kInboundPublishMax) {
            return fault();  // larger than anything the hub takes
        }
        // every packet but a PUBLISH has one length so a wrong one is a fault at once, not a wait for bytes
        uint8_t type = buf_[0];
        if (((type == 0x20 || type == 0x40) && remaining_ != 2) || (type == 0x90 && remaining_ != 3) ||
            (type == 0xD0 && remaining_ != 0)) {
            return fault();
        }
        need_ = 1 + lengthBytes_ + remaining_;
    }
    if (count_ < need_) {
        return none;
    }
    return finish();
}

bool MqttWireClient::send(const uint8_t *data, size_t n) {
    if (!transport_.write(data, n)) {
        drop();
        return false;
    }
    lastSendMs_ = clock_.nowMs();
    return true;
}

void MqttWireClient::drop() {
    transport_.close();
    parser_.reset();
    up_ = false;
    subscribed_ = false;
    subscribeId_ = 0;
    topic_[0] = '\0';
    inboxFull_ = false;
    inboxLength_ = 0;
    pingOutstanding_ = false;
    ackCount_ = 0;
}

bool MqttWireClient::connected() {
    return up_ && transport_.isOpen();
}

void MqttWireClient::disconnect() {
    if (up_ && transport_.isOpen()) {
        static const uint8_t bye[] = {0xE0, 0x00};
        transport_.write(bye, sizeof bye);
    }
    drop();
}

bool MqttWireClient::connect() {
    drop();
    refusal_ = 0;
    parser_.reset();
    if (!transport_.open(config_.host, config_.port)) {
        return false;
    }
    size_t n = buildConnect(packet_, sizeof packet_, config_);
    if (n == 0 || !send(packet_, n)) {
        drop();
        return false;
    }
    uint32_t started = clock_.nowMs();
    while ((uint32_t)(clock_.nowMs() - started) < kConnackTimeoutMs) {
        uint8_t b;
        int r = transport_.read(&b, 1);
        if (r < 0) {
            drop();
            return false;
        }
        if (r == 0) {
            transport_.idle();
            continue;
        }
        InboundPacket p = parser_.feed(b);
        if (p.type == Inbound::ConnAck) {
            if (p.code != 0) {
                refusal_ = p.code;
                drop();  // refused: wrong or removed login
                return false;
            }
            up_ = true;
            lastSendMs_ = clock_.nowMs();
            return true;
        }
        if (p.type == Inbound::Bad) {
            drop();
            return false;
        }
    }
    drop();
    return false;
}

uint16_t MqttWireClient::takeId() {
    uint16_t id = nextId_++;
    if (nextId_ == 0) {
        nextId_ = 1;  // 0 is not a valid packet id
    }
    return id;
}

bool MqttWireClient::subscribe(const char *topic) {
    if (!connected() || topic == nullptr || strlen(topic) >= sizeof topic_) {
        return false;
    }
    uint16_t id = takeId();
    size_t n = buildSubscribe(packet_, sizeof packet_, topic, id);
    if (n == 0 || !send(packet_, n)) {
        return false;
    }
    strcpy(topic_, topic);
    subscribeId_ = id;
    subscribed_ = false;
    return true;
}

bool MqttWireClient::pollMessage(uint8_t *out, size_t cap, size_t &length) {
    if (!inboxFull_) {
        return false;
    }
    inboxFull_ = false;
    if (inboxLength_ > cap) {
        return false;  // too big for the caller: dropped, the server times it out
    }
    memcpy(out, inbox_, inboxLength_);
    length = inboxLength_;
    return true;
}

int MqttWireClient::publish(const char *topic, const uint8_t *payload, size_t length, bool qos1) {
    if (!connected()) {
        return -1;
    }
    uint16_t id = qos1 ? takeId() : 0;
    size_t n = buildPublish(packet_, sizeof packet_, topic, payload, length, qos1, id, false);
    if (n == 0) {
        return -1;
    }
    if (!send(packet_, n)) {
        return -1;
    }
    return qos1 ? (int)id : 0;
}

bool MqttWireClient::pollAck(int &id) {
    if (ackCount_ == 0) {
        return false;
    }
    id = acks_[0];
    memmove(acks_, acks_ + 1, sizeof(int) * (--ackCount_));
    return true;
}

void MqttWireClient::handle(const InboundPacket &p) {
    switch (p.type) {
        case Inbound::PubAck:
            if (ackCount_ < sizeof acks_ / sizeof acks_[0]) {
                acks_[ackCount_++] = p.id;
            }
            break;
        case Inbound::PingResp:
            pingOutstanding_ = false;
            break;
        case Inbound::SubAck:
            if (subscribeId_ == 0 || p.id != subscribeId_) {
                drop();  // a SUBACK for nothing the hub asked
                break;
            }
            // a refusal (0x80) leaves the hub publishing as before, only without commands
            subscribed_ = p.code == 0x00;
            subscribeId_ = 0;
            break;
        case Inbound::Publish:
            // only the topic the hub asked for. The broker sends nothing else so anything else is a fault
            if (!subscribed_ || p.topicLength != strlen(topic_) || memcmp(p.topic, topic_, p.topicLength) != 0) {
                drop();
                break;
            }
            if (!inboxFull_) {
                memcpy(inbox_, p.payload, p.payloadLength);
                inboxLength_ = p.payloadLength;
                inboxFull_ = true;
            }
            break;
        case Inbound::Bad:
        case Inbound::ConnAck:  // a second CONNACK is a fault too
            drop();
            break;
        default:
            break;
    }
}

void MqttWireClient::service() {
    if (!connected()) {
        return;
    }
    uint8_t buf[64];
    for (int guard = 0; guard < 8; guard++) {
        int r = transport_.read(buf, sizeof buf);
        if (r < 0) {
            drop();
            return;
        }
        if (r == 0) {
            break;
        }
        for (int i = 0; i < r && up_; i++) {
            handle(parser_.feed(buf[i]));
        }
        if (!up_) {
            return;
        }
    }
    uint32_t now = clock_.nowMs();
    uint32_t half = (uint32_t)config_.keepAliveS * 500u;
    if (pingOutstanding_ && (uint32_t)(now - pingSentMs_) >= kPingAnswerMs) {
        drop();  // the broker went quiet
        return;
    }
    if (!pingOutstanding_ && (uint32_t)(now - lastSendMs_) >= half) {
        static const uint8_t ping[] = {0xC0, 0x00};
        if (send(ping, sizeof ping)) {
            pingOutstanding_ = true;
            pingSentMs_ = now;
        }
    }
}

}  // namespace melophos
