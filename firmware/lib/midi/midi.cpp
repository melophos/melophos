#include "midi.h"

namespace melophos {

namespace {

// data bytes a channel status needs: one for program change and channel pressure, two for the rest
uint8_t dataBytes(uint8_t status) {
    uint8_t type = status & 0xF0;
    return (type == 0xC0 || type == 0xD0) ? 1 : 2;
}

// data bytes after a system common status: two for song position, one for a
// quarter frame or song select, none for the rest
uint8_t commonDataBytes(uint8_t status) {
    return status == 0xF2 ? 2 : (status == 0xF1 || status == 0xF3) ? 1 : 0;
}

}  // namespace

void MidiParser::reset() {
    status_ = 0;
    count_ = 0;
    sysex_ = false;
}

void MidiParser::expire(uint32_t nowMs) {
    // a half-finished message or an open sysex that goes quiet is abandoned,
    // otherwise a cable pulled mid-message would swallow the next notes
    if (seen_ && (int32_t)(nowMs - lastMs_) > (int32_t)kStallMs && (count_ > 0 || sysex_)) {
        stats_.malformed++;
        count_ = 0;
        sysex_ = false;
    }
}

void MidiParser::endRunningStatus() {
    // an open sysex already has none of these set, so it carries on untouched
    status_ = 0;
    count_ = 0;
}

void MidiParser::endSysex() {
    if (sysex_) {
        stats_.malformed++;  // cut short, as feed() counts one ended by the next status
        sysex_ = false;
    }
}

bool MidiParser::feed(uint8_t byte, uint32_t nowMs, MidiSink &sink) {
    expire(nowMs);
    seen_ = true;
    lastMs_ = nowMs;

    if (byte >= 0xF8) {
        return true;  // clock, active sensing and the like: no effect on any state
    }
    if (byte & 0x80) {
        if (count_ > 0 || sysex_ ) {
            if (!(sysex_ && byte == 0xF7)) {
                stats_.malformed++;  // cut short by the next status
            }
        }
        count_ = 0;
        if (byte == 0xF0) {
            sysex_ = true;
            status_ = 0;
            return false;
        }
        sysex_ = false;
        if (byte >= 0xF0) {
            status_ = 0;  // system common cancels running status
            return true;  // F7 alone, F1 to F6: nothing the hub uses
        }
        status_ = byte;
        return false;
    }
    // data byte
    if (sysex_) {
        stats_.sysexBytes++;
        return false;
    }
    if (status_ == 0) {
        stats_.malformed++;
        return false;
    }
    data_[count_++] = byte;
    if (count_ < dataBytes(status_)) {
        return false;
    }
    count_ = 0;
    uint8_t type = status_ & 0xF0;
    uint8_t channel = status_ & 0x0F;
    if (type == 0x80 || type == 0x90) {
        uint8_t velocity = type == 0x80 ? 0 : data_[1];
        stats_.notes++;
        sink.note(NoteEvent{nowMs, data_[0], velocity, channel, source_});
    } else if (type == 0xB0 && (data_[0] == 123 || data_[0] == 120)) {
        sink.allNotesOff(channel);
    }
    return true;
}

void UsbMidiParser::feedTransfer(const uint8_t *data, size_t length, uint32_t nowMs, MidiSink &sink) {
    if (data == nullptr) {
        return;
    }
    size_t whole = length & ~(size_t)3;
    if (whole != length) {
        stats_.malformed++;
    }
    for (size_t i = 0; i < whole; i += 4) {
        uint8_t cin = data[i] & 0x0F;
        const uint8_t *m = data + i + 1;
        if (cin != 0x8 && cin != 0x9 && cin != 0xB) {
            continue;  // padding, sysex, program change and the rest carry no notes
        }
        if ((m[0] & 0x80) == 0 || (m[1] & 0x80) || (m[2] & 0x80)) {
            stats_.malformed++;  // a status byte must lead and the data bytes must be 7 bit
            continue;
        }
        uint8_t type = m[0] & 0xF0;
        if (type != (uint8_t)(cin << 4)) {
            stats_.malformed++;  // the code index disagrees with the status byte
            continue;
        }
        uint8_t channel = m[0] & 0x0F;
        if (type == 0xB0) {
            if (m[1] == 123 || m[1] == 120) {
                sink.allNotesOff(channel);
            }
            continue;
        }
        stats_.notes++;
        sink.note(NoteEvent{nowMs, m[1], type == 0x80 ? (uint8_t)0 : m[2], channel, NoteSource::UsbMidi});
    }
}

void BleMidiParser::feedPacket(const uint8_t *data, size_t length, uint32_t nowMs, MidiSink &sink) {
    if (data == nullptr || length < 2 || (data[0] & 0xC0) != 0x80) {
        badPackets_++;  // the header has bit 7 set and bit 6 clear and something must follow it
        return;
    }
    // BLE-MIDI 1.0 running status rule 4: the end of a packet ends running status. Only a sysex runs on into the
    // next packet. One that went quiet is dropped first, so what looks like its continuation is read as messages
    inner_.expire(nowMs);
    inner_.endRunningStatus();
    // what the next byte may be. Every status byte has a timestamp byte in front of it (rule 2)
    enum class Next : uint8_t {
        Timestamp,        // a timestamp byte and nothing else
        TimestampOrData,  // straight after a channel message data may run on without a timestamp (rules 1 and 2)
        Status,           // after a timestamp: a status byte or data that runs on while running status is in force
        Data,             // the rest of a channel message
        CommonData,       // the data bytes of a system common message
        Sysex,            // sysex data or the timestamp of a status byte inside the sysex
        SysexStatus,      // after a timestamp inside a sysex
    };
    Next next = inner_.inSysex() ? Next::Sysex : Next::Timestamp;
    uint8_t commonLeft = 0;
    uint8_t held = 0;  // the running status a sysex opened in this packet set aside
    bool broken = false;
    // a broken rule: the half-read message and running status go, so nothing after it can run on a guessed status.
    // Reading picks up at the next byte with bit 7 set, taken as a timestamp
    auto refuse = [&](uint8_t b) {
        broken = true;
        inner_.endRunningStatus();
        next = (b & 0x80) ? Next::Status : Next::Timestamp;
    };
    for (size_t i = 1; i < length; i++) {
        const uint8_t b = data[i];
        const bool high = (b & 0x80) != 0;
        switch (next) {
            case Next::Timestamp:
                if (high) {
                    next = Next::Status;
                } else {
                    refuse(b);  // first in the packet or after a system common, real-time or sysex message
                }
                break;
            case Next::TimestampOrData:
                if (high) {
                    next = Next::Status;
                } else {
                    next = inner_.feed(b, nowMs, sink) ? Next::TimestampOrData : Next::Data;
                }
                break;
            case Next::Status:
                if (!high) {
                    if (!inner_.hasRunningStatus()) {
                        refuse(b);  // no channel message yet in this packet to run on from (rules 1 and 4)
                    } else {
                        next = inner_.feed(b, nowMs, sink) ? Next::TimestampOrData : Next::Data;
                    }
                } else if (b >= 0xF8) {
                    // rule 3 keeps running status. Android's encoder writes the next running-status message with no
                    // timestamp when it falls in the same millisecond, as BlueZ and Windows accept, so data may run on
                    inner_.feed(b, nowMs, sink);
                    next = inner_.hasRunningStatus() ? Next::TimestampOrData : Next::Timestamp;
                } else if (b == 0xF0) {
                    held = inner_.runningStatus();
                    inner_.feed(b, nowMs, sink);
                    next = Next::Sysex;
                } else if (b > 0xF0) {
                    // system common, a lone end of exclusive included. The byte parser never sees it: it would
                    // end running status as the jack must, where rule 3 keeps it
                    commonLeft = commonDataBytes(b);
                    next = commonLeft > 0 ? Next::CommonData : Next::Timestamp;
                } else {
                    inner_.feed(b, nowMs, sink);
                    next = Next::Data;
                }
                break;
            case Next::Data:
                if (high) {
                    refuse(b);  // cut short, by a real-time byte too: real-time may sit inside a sysex, not here
                } else if (inner_.feed(b, nowMs, sink)) {
                    next = Next::TimestampOrData;
                }
                break;
            case Next::CommonData:
                if (high) {
                    refuse(b);
                } else if (--commonLeft == 0) {
                    next = Next::Timestamp;
                }
                break;
            case Next::Sysex:
                if (high) {
                    next = Next::SysexStatus;
                } else {
                    inner_.feed(b, nowMs, sink);
                }
                break;
            case Next::SysexStatus:
                if (high && b != 0xF7 && b < 0xF8) {
                    // the specification is silent on any other status here. As in MIDI 1.0 it ends the sysex, which
                    // counts as malformed, then it is read as itself. Passing it over would lose every note after a
                    // sysex whose end never came for as long as the sender kept writing
                    inner_.endSysex();
                    i--;
                    next = Next::Status;
                    break;
                }
                inner_.feed(b, nowMs, sink);  // the end of the sysex, a real-time message inside it or its data
                if (b == 0xF7) {
                    // a sysex opened and closed in this packet gives back the running status from before it, as
                    // Android's encoder assumes: it never lets a sysex touch running status. The specification does
                    // not settle it. One opened in an earlier packet has none to give back (rule 4)
                    inner_.restoreRunningStatus(held);
                    next = inner_.hasRunningStatus() ? Next::TimestampOrData : Next::Timestamp;
                } else {
                    next = Next::Sysex;
                }
                break;
        }
    }
    if (next == Next::Status || next == Next::Data || next == Next::CommonData || next == Next::SysexStatus) {
        broken = true;  // the packet ended on a timestamp byte or inside a message
        inner_.endRunningStatus();
    }
    if (broken) {
        badPackets_++;
    }
}

size_t encodeBleNote(const NoteEvent &event, uint8_t out[5]) {
    if (event.note > 127 || event.velocity > 127 || event.channel > 15) {
        return 0;
    }
    uint16_t ts = (uint16_t)(event.timeMs & 0x1FFF);
    out[0] = (uint8_t)(0x80 | (ts >> 7));
    out[1] = (uint8_t)(0x80 | (ts & 0x7F));
    out[2] = (uint8_t)((event.velocity ? 0x90 : 0x80) | event.channel);
    out[3] = event.note;
    out[4] = event.velocity ? event.velocity : 64;  // a release velocity of 64 is the neutral value
    return 5;
}

}  // namespace melophos
