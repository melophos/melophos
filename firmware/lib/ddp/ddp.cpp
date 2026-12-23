#include "ddp.h"

#include <string.h>

namespace melophos {

namespace {

// round((pc / 12) * 65535) turned into RGB by the server's six-sector hue wheel, with Python's rounding.
// Copied from server/app/integrations/wled.py's output, not recomputed, so a rounding difference between
// the two languages cannot creep in. test/make_wled_vectors.py rebuilds test/data/wled_vectors.txt from
// wled.py and test_ddp checks this table against it
const Rgb kPitchClass[12] = {
    {255, 0, 0},    // C
    {255, 127, 0},  // C sharp
    {255, 255, 0},  // D
    {127, 255, 0},  // D sharp
    {0, 255, 0},    // E
    {0, 255, 127},  // F
    {0, 255, 255},  // F sharp
    {0, 127, 255},  // G
    {0, 0, 255},    // G sharp
    {127, 0, 255},  // A
    {255, 0, 255},  // A sharp
    {255, 0, 127},  // B
};

}  // namespace

size_t ddpEncode(uint8_t *out, size_t cap, uint8_t sequence, uint32_t offset, const uint8_t *data, size_t length, bool push) {
    if (out == nullptr || sequence > 15 || length > ddp::kMaxData || cap < ddp::kHeaderBytes + length ||
        (length > 0 && data == nullptr) || (uint64_t)offset + length > 0x100000000ull) {
        return 0;
    }
    out[0] = (uint8_t)(ddp::kFlagVersion1 | (push ? ddp::kFlagPush : 0));
    out[1] = sequence;  // the upper four bits stay 0 (reserved)
    out[2] = ddp::kTypeRgb8;
    out[3] = ddp::kIdDefault;
    out[4] = (uint8_t)(offset >> 24);
    out[5] = (uint8_t)(offset >> 16);
    out[6] = (uint8_t)(offset >> 8);
    out[7] = (uint8_t)offset;
    out[8] = (uint8_t)(length >> 8);
    out[9] = (uint8_t)length;
    if (length > 0) {
        memcpy(out + ddp::kHeaderBytes, data, length);
    }
    return ddp::kHeaderBytes + length;
}

bool DdpSender::sendFrame(const uint8_t *rgb, size_t bytes) {
    if (!enabled_.load() || bytes > ddp::kMaxFrameBytes || bytes % 3 != 0 || (bytes > 0 && rgb == nullptr)) {
        return false;
    }
    const uint8_t pushed = sequence_;  // every frame that went out whole ended with a push
    size_t at = 0;
    do {
        size_t chunk = bytes - at;
        if (chunk > ddp::kMaxData) {
            chunk = ddp::kMaxData;  // a multiple of 3, so a pixel never straddles two packets
        }
        bool last = at + chunk == bytes;
        sequence_ = (uint8_t)(sequence_ % 15 + 1);
        size_t n = ddpEncode(packet_, sizeof packet_, sequence_, (uint32_t)at, rgb == nullptr ? nullptr : rgb + at, chunk, last);
        if (n == 0 || !port_.send(packet_, n)) {
            // the numbers go back, so the next frame follows the last push. A receiver that skips late packets
            // drops any of the four numbers before the last push it showed (WLED v16.0.1, handleDDPPacket in
            // e131.cpp) and a 9 packet frame that started further on would run into them. When only the first
            // packet went out, its number is kept: the next frame's first packet would otherwise follow it with
            // the same number and the same header, which a receiver may drop as a duplicate
            sequence_ = at == ddp::kMaxData ? (uint8_t)(pushed % 15 + 1) : pushed;
            return false;
        }
        packets_++;
        at += chunk;
    } while (at < bytes);
    return true;
}

bool DdpRefresher::show(const uint8_t *rgb, size_t bytes, uint32_t nowMs) {
    if (bytes > ddp::kMaxFrameBytes || bytes % 3 != 0 || (bytes > 0 && rgb == nullptr)) {
        bytes_ = 0;  // the frame on the wall is no longer the one the loop wants, so it is not sent again
        lit_ = false;
        return false;
    }
    if (bytes > 0) {
        memcpy(frame_, rgb, bytes);  // a copy, so the loop may reuse its buffer at once
    }
    bytes_ = bytes;
    lit_ = false;
    for (size_t i = 0; i < bytes && !lit_; i++) {
        lit_ = frame_[i] != 0;
    }
    sentMs_ = nowMs;
    return sender_.sendFrame(frame_, bytes_);
}

bool DdpRefresher::tick(uint32_t nowMs) {
    if (!lit_) {
        return false;  // a cleared frame went out once from show(): the controller's own timeout ends it
    }
    if (!sender_.enabled()) {
        sentMs_ = nowMs - kRefreshMs;  // due at the first tick after the sender is turned on again
        return false;
    }
    if ((uint32_t)(nowMs - sentMs_) < kRefreshMs) {  // the unsigned difference is right across the wrap
        return false;
    }
    sentMs_ = nowMs;  // a failed refresh is tried again a second later, not on every pass
    return sender_.sendFrame(frame_, bytes_);
}

Rgb pitchClassColour(uint8_t note) { return kPitchClass[note % 12]; }

uint8_t velocityBrightness(uint8_t velocity) {
    unsigned twice = (unsigned)velocity * 2u;
    if (twice > 255u) {
        twice = 255u;
    }
    return (uint8_t)(twice < 8u ? 8u : twice);
}

Rgb scaleColour(Rgb colour, uint8_t brightness) {
    // (c * b + 127) / 255 is c * b / 255 rounded half up, all in integers
    return Rgb{(uint8_t)((colour.r * brightness + 127) / 255), (uint8_t)((colour.g * brightness + 127) / 255),
               (uint8_t)((colour.b * brightness + 127) / 255)};
}

void fillNoteFrame(uint8_t *rgb, size_t lights, uint8_t note, uint8_t velocity) {
    Rgb c = velocity == 0 ? Rgb{0, 0, 0} : scaleColour(pitchClassColour(note), velocityBrightness(velocity));
    for (size_t i = 0; i < lights; i++) {
        rgb[i * 3] = c.r;
        rgb[i * 3 + 1] = c.g;
        rgb[i * 3 + 2] = c.b;
    }
}

bool followRoomLights(DdpSender &sender, bool profileAsks, bool controllerSet) {
    bool on = profileAsks && controllerSet;
    sender.setEnabled(on);
    return on;
}

}  // namespace melophos
