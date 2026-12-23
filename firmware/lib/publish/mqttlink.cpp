#include "mqttlink.h"

#include <stdio.h>

namespace melophos {

namespace {

class BufferSink : public ChunkSink {
   public:
    BufferSink(uint8_t *buf, size_t cap) : buf_(buf), cap_(cap) {}
    size_t length = 0;
    bool write(const char *d, size_t n) override {
        if (length + n > cap_) {
            return false;  // too big to send
        }
        memcpy(buf_ + length, d, n);
        length += n;
        return true;
    }

   private:
    uint8_t *buf_;
    size_t cap_;
};

size_t ownTopic(char *out, size_t cap, const char *deviceId, const char *rest) {
    if (!validDeviceId(deviceId)) {
        return 0;
    }
    int n = snprintf(out, cap, "melophos/%s/%s", deviceId, rest);
    return (n > 0 && (size_t)n < cap) ? (size_t)n : 0;
}

}  // namespace

size_t commandTopicFor(char *out, size_t cap, const char *deviceId) {
    return ownTopic(out, cap, deviceId, "cmd/profile");
}

size_t ackTopicFor(char *out, size_t cap, const char *deviceId) {
    return ownTopic(out, cap, deviceId, "ack");
}

bool MqttLink::subscribeCommands() {
    char topic[96];
    return commandTopicFor(topic, sizeof topic, deviceId_) != 0 && client_.subscribe(topic);
}

void MqttLink::passCommands() {
    size_t length = 0;
    // the payload buffer is free here: nothing is being encoded between pumps
    while (client_.pollMessage(payload_, sizeof payload_, length)) {
        commands_->offerCommand(payload_, length);
    }
}

int MqttLink::sendAck() {
    size_t length = 0;
    if (!commands_->takeAck((char *)payload_, sizeof payload_, length)) {
        return 0;
    }
    char topic[96];
    if (ackTopicFor(topic, sizeof topic, deviceId_) == 0) {
        return 0;  // cannot be addressed: dropped and the server times the command out
    }
    // QoS 0 keeps the one-in-flight rule for sessions untouched. A lost reply shows as a time-out
    return client_.publish(topic, payload_, length, false) >= 0 ? 1 : -1;
}

void MqttLink::failed() {
    failures_++;
    client_.disconnect();
    dropInFlight();
    backingOff_ = true;
    nextAttemptMs_ = clock_.nowMs() + backoffMs_;
    backoffMs_ = backoffMs_ * 2 > kBackoffMaxMs ? kBackoffMaxMs : backoffMs_ * 2;
}

void MqttLink::dropInFlight() {
    if (inflight_ != 0) {
        queue_.settleInFlight(false);  // no PUBACK: if the queue dropped it meanwhile, that is a loss
    }
    inflight_ = 0;
}

bool MqttLink::sendStatus() {
    char topic[96];
    if (topicFor(topic, sizeof topic, deviceId_, Kind::Status) == 0) {
        return false;
    }
    StatusInfo info;
    {
        LockGuard g(*statusLock_);
        info = status_;
    }
    BufferSink out(payload_, sizeof payload_);
    if (!encodeStatus(boot_, seq_[(int)Kind::Status] + 1, info, out)) {
        return false;
    }
    if (client_.publish(topic, payload_, out.length, false) < 0) {
        return false;
    }
    seq_[(int)Kind::Status]++;  // status is live data: the next one replaces a lost one
    return true;
}

bool MqttLink::isStale(const QueueEntry &e) const {
    int64_t nowWall = wall_.datingSeconds();
    return nowWall != 0 && e.startWall != 0 && (e.startWall < nowWall - kMaxPastS || e.startWall > nowWall + kMaxFutureS);
}

uint32_t MqttLink::clearStale() {
    uint32_t n = 0;
    QueueEntry e;
    while (queue_.front(e) && isStale(e)) {
        if (!queue_.popFrontIf(e.id)) {
            break;
        }
        n++;
    }
    holdingStale_ = false;
    return n;
}

bool MqttLink::sendFront() {
    QueueEntry e;
    if (!queue_.front(e)) {
        return true;
    }
    char topic[96];
    size_t t = topicFor(topic, sizeof topic, deviceId_, e.kind);
    if (t == 0) {
        if (queue_.popFrontIf(e.id)) {  // only the message that was looked at, not whatever is first now
            refused_++;
        }
        return true;
    }
    if (wall_.holding()) {
        return true;  // the server's own clock is not set yet: every session waits, dated or not
    }
    if (e.startWall == 0) {
        return true;  // no real time yet: it waits and a made-up date is never sent
    }
    holdingStale_ = isStale(e);
    if (holdingStale_) {
        // the server skips a start time more than 366 days back or a day ahead. The hub does not throw the
        // session away for that: the clock may be what is wrong. It waits here until the time is believed
        // differently or a person clears it
        return true;
    }
    if (e.seq == 0) {
        // the first time this message is sent: its stamp is fixed here and never changes again
        uint32_t next = seq_[(int)e.kind] + 1;
        if (!queue_.stampFrontIf(e.id, boot_, next)) {
            return true;  // the front changed under us: look again on the next pass, nothing is stamped
        }
        seq_[(int)e.kind] = next;
    } else {
        resends_++;
    }
    BufferSink out(payload_, sizeof payload_);
    StoredEvent events[kBatchMax];
    const uint32_t entryId = e.id;
    // copied and marked in flight under one lock: a drop of it from here on waits for its fate (settleInFlight)
    if (!queue_.frontForSend(entryId, e, events, kBatchMax)) {
        return true;  // the queue changed under us: nothing is sent or removed, the next pass looks again
    }
    if (e.seq == 0 || !encodeEntry(e, events, 0, 0, out)) {
        if (e.seq != 0 && queue_.popFrontIf(e.id)) {  // cannot be encoded or is too large: it must not block the rest
            refused_++;
        }
        queue_.settleInFlight(false);  // not sent: a drop of it meanwhile is a loss
        return true;
    }
    int id = client_.publish(topic, payload_, out.length, true);
    if (id <= 0) {
        queue_.settleInFlight(false);
        return false;
    }
    inflight_ = id;
    inflightId_ = e.id;
    inflightSinceMs_ = clock_.nowMs();
    paced(inflightSinceMs_);
    return true;
}

void MqttLink::pump() {
    uint32_t now = clock_.nowMs();
    if (inflight_ == 0) {
        queue_.expire(now);
    }
    queue_.resolveTimes(wall_.datingSeconds(), now);
    if (!client_.connected()) {
        if (backingOff_ && (int32_t)(now - nextAttemptMs_) < 0) {
            return;
        }
        attempts_++;
        dropInFlight();
        if (!client_.connect()) {
            int why = client_.refusal();
            loginRefusals_ = (why == 4 || why == 5) ? loginRefusals_ + 1 : 0;
            failed();
            if (why == 4 || why == 5) {
                // a refused login is not a network hiccup: no retry for a minute whatever the back-off was
                nextAttemptMs_ = clock_.nowMs() + kRefusedRetryMs;
            }
            return;
        }
        loginRefusals_ = 0;
        if (commit_ != nullptr && !committed_) {
            // the boot number is stored before the first message of this run goes out, so a crash cannot reuse it
            if (!commit_->commit(boot_)) {
                failed();  // the back-off grows as for any other failure, so a flash that refuses is not asked every second
                return;
            }
            committed_ = true;
        }
        backoffMs_ = kBackoffStartMs;
        backingOff_ = false;  // a drop from now on reconnects at once, however long the link stays up
        everConnected_ = true;
        statusDue_ = true;  // status goes out on every connect
        // the broker forgets a clean session's subscription on every drop so it is asked for again each time
        if (commands_ != nullptr && !subscribeCommands()) {
            failed();
            return;
        }
    }
    client_.service();
    if (!client_.connected()) {
        failed();
        return;
    }
    int acked;
    while (client_.pollAck(acked)) {
        // the queue may have dropped the oldest message meanwhile: only pop the one that was acknowledged
        if (inflight_ != 0 && acked == inflight_) {
            queue_.popFrontIf(inflightId_);  // only now and only that message: the broker has it
            queue_.settleInFlight(true);     // so a drop of it meanwhile was no loss
            inflight_ = 0;
        }
    }
    if (commands_ != nullptr) {
        passCommands();
    }
    if (inflight_ != 0 && (uint32_t)(now - inflightSinceMs_) >= kAckTimeoutMs) {
        failed();  // no PUBACK: reconnect and send the same message again
        return;
    }
    // every publish waits its turn in the pace, the status as much as the queue (see kSendEveryMs)
    if ((statusDue_ || (uint32_t)(now - lastStatusMs_) >= kStatusEveryMs) && paceOpen(clock_.nowMs())) {
        if (!sendStatus()) {
            failed();
            return;
        }
        statusDue_ = false;
        lastStatusMs_ = now;
        paced(clock_.nowMs());
    }
    if (commands_ != nullptr && paceOpen(clock_.nowMs())) {
        int sent = sendAck();
        if (sent < 0) {
            failed();
            return;
        }
        if (sent > 0) {
            paced(clock_.nowMs());
        }
    }
    if (inflight_ == 0 && paceOpen(clock_.nowMs()) && !sendFront()) {
        failed();
    }
}

}  // namespace melophos
