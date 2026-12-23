#pragma once

#include <stddef.h>
#include <stdint.h>

#include <atomic>

namespace melophos {

// DDP (Distributed Display Protocol, version 1, http://www.3waylabs.com/ddp/) for room lights such as WLED.
// The hub sends RGB frames over UDP to a controller on the home network. Off by default: nothing is sent
// until the owner turns it on and the board glue gives a destination.
//
// Header, 10 bytes (no timecode), every multi-byte field most significant byte first:
//   byte 0     flags  V V x T S R Q P   version 1 is 01 in the top two bits (0x40), P (0x01) is push
//   byte 1     x x x x n n n n          sequence 1 to 15, 0 means not used. Upper bits reserved as 0
//   byte 2     data type C R T T T S S S  C 0 standard, R 0 reserved, TTT 001 RGB, SSS 011 8 bits per element
//   byte 3     id                       1 is the default output device
//   bytes 4-7  data offset in bytes
//   bytes 8-9  data length in bytes
namespace ddp {
const uint16_t kPort = 4048;  // displays always receive on UDP port 4048
const size_t kHeaderBytes = 10;
const uint8_t kFlagVersion1 = 0x40;
const uint8_t kFlagPush = 0x01;
const uint8_t kTypeRgb8 = 0x0B;  // 00 001 011
const uint8_t kIdDefault = 1;
// 480 pixels of RGB, the specification's own maximum per packet. With the header that is 1 450 bytes of UDP
// payload, under the 1 472 a 1 500 byte Ethernet or Wi-Fi frame carries after the IP and UDP headers, so a
// packet is never fragmented
const uint16_t kMaxData = 480 * 3;
const size_t kMaxPacket = kHeaderBytes + kMaxData;
// the longest frame the sender splits: 4 096 lights, well past any room strip. Its 12 288 bytes are 9 packets
const size_t kMaxFrameBytes = 4096 * 3;
}  // namespace ddp

// writes one packet into out. Returns its length or 0 when the arguments are out of range: a sequence above 15,
// more than kMaxData bytes, data running past byte 2^32 - 1 (offset plus length above 2^32) or an out buffer
// that is too small. A refusal writes nothing
size_t ddpEncode(uint8_t *out, size_t cap, uint8_t sequence, uint32_t offset, const uint8_t *data, size_t length, bool push);

// the board glue sends one datagram to the controller. The fake in the tests records them
class DatagramPort {
   public:
    virtual ~DatagramPort() {}
    virtual bool send(const uint8_t *data, size_t length) = 0;
};

// splits a frame over packets of whole pixels and marks the last one push, which the specification uses to
// tell a display to show the frame it has gathered. The sequence runs 1 to 15 and wraps, skipping 0. When a
// send fails the rest of that frame is dropped and its sequence numbers are given back, so the next frame
// follows the last pushed one: a receiver that skips late packets (WLED's "Skip out-of-sequence packets")
// drops the four numbers before the last push it showed and a frame that started further on could run into them.
// A first packet that went out before the second failed keeps its number, so no two packets in a row share one
class DdpSender {
   public:
    explicit DdpSender(DatagramPort &port) : port_(port) {}
    // atomic because the board's network task turns the sender on and off while the render loop sends
    void setEnabled(bool on) { enabled_.store(on); }
    bool enabled() const { return enabled_.load(); }
    // rgb holds three bytes a light. False when off, when the frame is too long or not whole pixels or when a
    // send fails (the rest of that frame is not sent)
    bool sendFrame(const uint8_t *rgb, size_t bytes);
    // the sequence number of the last packet sent with push, which the next frame follows. 0 before the first
    uint8_t lastSequence() const { return sequence_; }
    uint32_t packetsSent() const { return packets_; }

   private:
    DatagramPort &port_;
    std::atomic<bool> enabled_{false};
    uint8_t sequence_ = 0;
    uint32_t packets_ = 0;
    uint8_t packet_[ddp::kMaxPacket];
};

// the room light stream runs only while the active profile asks for it (room_lights.ddp, see lib/profile) and the
// owner has given the hub a controller address. A profile copied from another home therefore never sends to an
// address on its own. The board glue calls this at start-up, after every profile change and when the address is set
// or cleared. Returns whether the sender is now on
bool followRoomLights(DdpSender &sender, bool profileAsks, bool controllerSet);

// keeps a held note lit. A controller leaves realtime mode once no packet has come for its realtime timeout
// (2.5 s by default in WLED) and goes back to its own effect, so a frame sent only when a note changes goes dark
// on the wall while the key is still down. The render loop gives each new frame to show() and calls tick() on
// every pass: a lit frame (any byte above 0) goes out again once kRefreshMs have passed since it last went out,
// a cleared frame goes out once and is then left, so the controller returns to its own effect when its timeout
// runs out. Every send goes through DdpSender::sendFrame, so a refresh takes new sequence numbers exactly as a
// fresh frame does and nothing goes out while the sender is off. Times are a millisecond counter that wraps at
// 2^32, such as the board's millis(). show() and tick() belong to one task, the render loop. It holds a copy of
// the frame (up to kMaxFrameBytes), so on the board it is a static object, not a stack variable
class DdpRefresher {
   public:
    // a second: with ticks 100 ms apart and one refresh lost, the next still lands within 2.2 s of the last one
    // that arrived, inside the 2.5 s
    static constexpr uint32_t kRefreshMs = 1000;
    explicit DdpRefresher(DdpSender &sender) : sender_(sender) {}
    // a new frame: copied, held and sent at once. False when it did not go out whole. A frame the sender can
    // never take (too long or not whole lights) ends the hold, so nothing older goes out again
    bool show(const uint8_t *rgb, size_t bytes, uint32_t nowMs);
    // call it on every pass of the render loop, at least every 100 ms. True when it sent the held frame again
    bool tick(uint32_t nowMs);

   private:
    DdpSender &sender_;
    uint8_t frame_[ddp::kMaxFrameBytes] = {};
    size_t bytes_ = 0;
    bool lit_ = false;
    uint32_t sentMs_ = 0;
};

struct Rgb {
    uint8_t r, g, b;
};

// the room light colour of a note: its pitch class around the hue circle, C red. The same table as the
// server's WLED integration (server/app/integrations/wled.py), checked against test/data/wled_vectors.txt
// on both sides
Rgb pitchClassColour(uint8_t note);
// the WLED brightness of a velocity, as the server sends it: twice the velocity, at least 8
uint8_t velocityBrightness(uint8_t velocity);
// a colour at a brightness, rounded to the nearest step. DDP carries no brightness, so the hub scales the
// frame itself. A stock WLED scales it again by its own master brightness unless "Force max brightness" is on
// and leaves out the colour gamma its JSON API applies: firmware/docs/room-lights.md has the settings that make
// the two paths match
Rgb scaleColour(Rgb colour, uint8_t brightness);
// fills a frame of lights with a note's colour at its velocity's brightness. A velocity of 0 (note off)
// clears the frame
void fillNoteFrame(uint8_t *rgb, size_t lights, uint8_t note, uint8_t velocity);

}  // namespace melophos
