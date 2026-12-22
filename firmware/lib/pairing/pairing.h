#pragma once

#include <stddef.h>
#include <stdint.h>

#include "hal.h"
#include "identity.h"
#include "publish.h"

namespace melophos {

struct HttpReply {
    int status;             // 0 when the request itself failed (no network, time-out, bad certificate)
    uint32_t retryAfterS;   // from a 429 answer
    char body[512];
    size_t length;
};

// HTTPS to the server with the certificate verified the same way as the broker's.
// The real one is src/tls_transport. Every call is bounded: 5 s for the TCP connection, 10 s for the TLS handshake,
// 10 s without a header line and 5 s without a byte or 10 s in all for the body. The name lookup has the network
// library's own limit and HTTPClient reads a header line with no total limit.
class HttpsPort {
   public:
    virtual ~HttpsPort() {}
    // POST /api/v1/pairing with no body
    virtual bool requestIdentity(HttpReply &out) = 0;
    // GET /api/v1/device with Authorization: Device <id>:<secret>
    virtual bool checkDevice(const char *id, const char *secret, HttpReply &out) = 0;
    // DELETE /api/v1/device/claim: undo a claim within 15 minutes. It removes the identity and its login
    virtual bool removeClaim(const char *id, const char *secret, HttpReply &out) = 0;
};

// the whole seconds in a server_time value. False when the hub cannot use it as a time: then the reply is read
// as if server_time were absent and the rest of it still counts. Anything below 1 is refused because an absent field
// reads as 0 and a value under a second truncates to 0 too. The ceiling is 2^53, the largest whole number a double
// holds exactly, so every value accepted converts to int64_t exactly and the cast is always defined. The JSON reader
// refuses a whole part above 2^53 and any exponent today, so a reply reaches the ceiling at most: the bound keeps the
// cast defined if that limit is ever raised. NaN and both infinities are refused
bool serverTimeSeconds(double value, int64_t &seconds);

// the pairing flow from docs/protocol.md, as a state machine.
//   1  ask for an identity and write it to storage at once
//   2  show the code (the serial port today) for the owner to type into the Studio
//   3  poll every 3 s until paired
//   4  after expires_in seconds without it, forget the identity and start again
//      (at most 20 requests an hour and a 429 is obeyed)
//   5  a 401 later on means the hub was removed: forget the identity and pair again
// The hub connects to the broker only once the server has said paired: true, because the broker
// login is made at that answer. After a restart a hub that was not yet paired carries on polling and
// a hub that was paired goes straight to the broker. The answer names who claimed the hub
// (claimed_by, with most of the address hidden). The hub has no screen, so it reports that over
// serial and the Studio's device view. Anyone who reads the code off the hub can claim it, so the
// owner must check and unclaim() undoes a wrong claim within 15 minutes.
class PairingFsm {
   public:
    enum class State : uint8_t { NeedsPairing, Waiting, Paired, Backoff };
    static const uint32_t kPollMs = 3000;
    static const uint32_t kMaxRequestsPerHour = 20;
    // while paired the time is asked again every 15 minutes (one small request: a TLS handshake and about 1 KB,
    // under 100 a day) and at every reconnect. A failed check is retried after a minute
    static const uint32_t kTimeEveryMs = 15 * 60 * 1000;

    PairingFsm(Clock &clock, HttpsPort &http, IdentityStore &store, const WallClock &wall) : clock_(clock), http_(http), store_(store), wall_(wall) {}
    // decides the starting state from what storage holds
    void begin();
    void tick();
    void setTimeSink(ServerTimeSink *sink) { timeSink_ = sink; }
    // ask for the time at the next tick (a reconnect)
    void requestTimeCheck() { timeDue_ = true; }
    // the server said 401 on a later call
    void onUnauthorised();
    // undo a claim by someone else. True when the server accepted and the identity is gone
    bool unclaim();
    State state() const { return state_; }
    // the highest boot the server has seen from this hub (last_boot), -1 until it says
    int64_t lastBoot() const { return lastBoot_; }
    // true once the server has confirmed paired: true in this run, so claimed_by and last_boot are known
    bool refreshed() const { return refreshed_; }
    // who claimed this hub, empty until the server has said
    const char *claimedBy() const { return claimedBy_; }
    // true when the last answer to a poll or to the check after a restart was a 200 the hub could not read in full.
    // Any other answer or a failed request clears it. The hub keeps asking and NetworkController says so on serial
    // once a minute, since pairing does not finish and the broker is not tried until a reply is read in full
    bool lastReplyUnreadable() const { return lastReplyUnreadable_; }
    const char *undoUntil() const { return undoUntil_; }
    const char *code() const { return code_; }
    uint32_t requests() const { return requestsInHour_; }

   private:
    Clock &clock_;
    HttpsPort &http_;
    IdentityStore &store_;
    State state_ = State::NeedsPairing;
    char code_[16] = "";
    const WallClock &wall_;
    int64_t lastBoot_ = -1;
    ServerTimeSink *timeSink_ = nullptr;
    bool timeDue_ = false;
    uint32_t nextTimeMs_ = 0;
    void timeCheck();
    bool refreshed_ = false;
    bool lastReplyUnreadable_ = false;
    bool windowLoaded_ = false;
    int64_t windowStart_ = 0;
    char claimedBy_[96] = "";
    char undoUntil_[40] = "";
    uint32_t expiresAtMs_ = 0;
    uint32_t nextActionMs_ = 0;
    uint32_t requestsInHour_ = 0;
    void request();
    void poll();
    void restart(uint32_t waitMs);
};

}  // namespace melophos
