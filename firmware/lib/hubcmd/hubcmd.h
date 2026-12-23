#pragma once

#include <stddef.h>
#include <stdint.h>

#include "hal.h"
#include "mqttlink.h"
#include "profilestore.h"

namespace melophos {

// profile commands that come from the household server over MQTT (ADR 13 in docs/decisions.md and the command
// section of docs/protocol.md). The server publishes one line to melophos/<device id>/cmd/profile:
//   <id> <expires> <command>
// id is 16 to 32 of A-Z, a-z, 0-9, - and _. expires is whole seconds since the epoch. command is what the serial
// port takes after `profile ` (list, switch <id>, put <json>, remove <id>). The hub answers on
// melophos/<device id>/ack with {"id":"<id>","reply":<the reply the serial port would print>}.
//   a line that does not parse     dropped without a reply: there is no id to answer
//   an id seen before              dropped without a reply: a copy never runs twice
//   no believed time yet           refused, since an expiry cannot be checked against nothing
//   expired                        refused
//   more than 120 s ahead          refused: the server gives 30 s so the clocks disagree
namespace hubcmd {

static const size_t kIdMin = 16;
static const size_t kIdMax = 32;
static const int64_t kMaxAheadS = 120;
// the id, the expiry, the spaces and `put ` with the largest profile the store takes
static const size_t kLineMax = kIdMax + 1 + 12 + 1 + 4 + limits::kProfileJsonBytes + 4;
static const size_t kReplyMax = 1200;  // the serial port's own reply buffer: eight profiles with long names fit
static const size_t kAckMax = kReplyMax + kIdMax + 24;
static const size_t kRemembered = 16;

struct Framed {
    char id[kIdMax + 1];
    int64_t expires;
    const char *command;  // points into the line it was parsed from
    size_t commandLength;
};

// false for anything that is not exactly `<id> <expires> <command>` with a non-empty command
bool parse(const char *line, size_t length, Framed &out);

enum class Freshness : uint8_t { Ok, NoClock, Expired, TooFarAhead };
// nowS is the hub's believed time, 0 while it has none
Freshness freshness(int64_t expires, int64_t nowS);

// the ack the server stores: the reply is already JSON from the profile command handler. False when it cannot fit
bool buildAck(const char *id, const char *reply, char *out, size_t cap);

// the ids answered lately, oldest forgotten first. Kept in memory only: the 30 s expiry covers a restart, which
// takes longer than any copy of a command stays valid
class SeenIds {
   public:
    bool contains(const char *id) const;
    void remember(const char *id);

   private:
    char ids_[kRemembered][kIdMax + 1] = {};
    size_t next_ = 0;
};

// hands commands from the network task to the main loop and acks back. One of each waits at a time: a command
// that comes while one waits is dropped so the server times it out and the person can send it again
class Mailbox : public CommandChannel {
   public:
    explicit Mailbox(Lock *lock = nullptr) : lock_(lock ? lock : &nullLock_) {}
    bool offerCommand(const uint8_t *data, size_t length) override;
    bool takeCommand(char *out, size_t cap, size_t &length);
    bool offerAck(const char *data, size_t length);
    bool takeAck(char *out, size_t cap, size_t &length) override;

   private:
    Lock nullLock_;
    Lock *lock_;
    char command_[kLineMax];
    size_t commandLength_ = 0;
    bool commandWaiting_ = false;
    char ack_[kAckMax];
    size_t ackLength_ = 0;
    bool ackWaiting_ = false;
};

// runs on the main loop, which owns the profile store, the same as the serial console
class Runner {
   public:
    Runner(ProfileStore &store, Mailbox &box) : store_(store), box_(box) {}
    // takes one waiting command, runs it and leaves its ack in the mailbox. Returns true when a command was taken.
    // activeChanged is set when the active profile changed so the caller reloads the light mapping
    bool runOne(int64_t nowS, bool *activeChanged);
    uint32_t dropped() const { return dropped_; }

   private:
    ProfileStore &store_;
    Mailbox &box_;
    SeenIds seen_;
    uint32_t dropped_ = 0;
    char line_[kLineMax];
    char reply_[kReplyMax];
    char ack_[kAckMax];
};

}  // namespace hubcmd
}  // namespace melophos
