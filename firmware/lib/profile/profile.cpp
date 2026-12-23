#include "profile.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "jsonlite.h"

namespace melophos {

static_assert(limits::kMaxStrings == kFretMaxStrings, "a profile and the fret mapper hold the same strings");

namespace {

enum Field : uint32_t {
    kId = 1u << 0,
    kName = 1u << 1,
    kType = 1u << 2,
    kLowest = 1u << 3,
    kHighest = 1u << 4,
    kWhiteKey = 1u << 5,
    kStrings = 1u << 6,
    kFrets = 1u << 7,
    kLayout = 1u << 8,
    kDensity = 1u << 9,
    kOffset = 1u << 10,
    kReversed = 1u << 11,
    kSerpentine = 1u << 12,
    kSchemaRef = 1u << 13,
    kNotes = 1u << 14,
    kGeometry = 1u << 15,
    kLeds = 1u << 16,
    kRoomLights = 1u << 17,
    kRoomLightsDdp = 1u << 18,
};

// what a field holds, for the sentence that names a value of the wrong kind
enum class Want : uint8_t { Text, Number, Bool, Object, Notes };

struct FieldRule {
    const char *path;
    uint32_t bit;
    Want want;
};

// every field the schema has. A path that is not here is an unknown field
const FieldRule kFields[] = {
    {"$schema", kSchemaRef, Want::Text},
    {"id", kId, Want::Text},
    {"name", kName, Want::Text},
    {"type", kType, Want::Text},
    {"notes", kNotes, Want::Object},
    {"notes.lowest", kLowest, Want::Number},
    {"notes.highest", kHighest, Want::Number},
    {"geometry", kGeometry, Want::Object},
    {"geometry.white_key_mm", kWhiteKey, Want::Number},
    {"strings", kStrings, Want::Notes},
    {"frets", kFrets, Want::Number},
    {"leds", kLeds, Want::Object},
    {"leds.layout", kLayout, Want::Text},
    {"leds.density_per_m", kDensity, Want::Number},
    {"leds.offset", kOffset, Want::Number},
    {"leds.reversed", kReversed, Want::Bool},
    {"leds.serpentine", kSerpentine, Want::Bool},
    {"room_lights", kRoomLights, Want::Object},
    {"room_lights.ddp", kRoomLightsDdp, Want::Bool},
};

const char *words(Want w) {
    switch (w) {
        case Want::Text:
            return "text";
        case Want::Number:
            return "a number";
        case Want::Bool:
            return "true or false";
        case Want::Object:
            return "an object";
        case Want::Notes:
        default:
            return "a list of notes";
    }
}

bool isWhole(double v) {
    return v == floor(v);
}

// printable ASCII without " or \, 1 to max characters. The reader takes no JSON escapes, so a quote or a backslash
// could never be written back out the same and one byte a character keeps the bytes and the schema's characters equal
bool printable(const char *s, size_t max) {
    size_t n = strlen(s);
    if (n == 0 || n > max) {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x20 || c > 0x7E || c == '"' || c == '\\') {
            return false;
        }
    }
    return true;
}

bool validName(const char *s) {
    return printable(s, limits::kNameMax);
}

bool validId(const char *s) {
    size_t n = strlen(s);
    if (n == 0 || n > limits::kIdMax) {
        return false;
    }
    bool dashBefore = true;  // also rejects a leading dash
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        bool alnum = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
        if (alnum) {
            dashBefore = false;
        } else if (c == '-' && !dashBefore) {
            dashBefore = true;
        } else {
            return false;
        }
    }
    return !dashBefore;
}

const size_t kSchemaRefMax = 80;

class ProfileSink : public JsonSink {
   public:
    Profile p{};
    uint32_t seen = 0;
    char error[96] = "";

    // an object or a list is marked as seen even when empty, as the schema sees it: "strings":[] is a strings field
    bool container(const char *path, bool list, bool /*empty*/) override {
        if (!path[0]) {
            return !list || fail("a profile must be a JSON object");
        }
        if (!strncmp(path, "strings[", 8)) {
            return fail("strings must be a list of notes");  // a list or an object inside strings is not a note
        }
        const FieldRule *r = rule(path);
        if (r == nullptr) {
            return unknown(path);
        }
        if (!mark(r->bit, path)) {
            return false;
        }
        if (r->want != (list ? Want::Notes : Want::Object)) {
            return typeError(path, words(r->want));
        }
        return true;
    }

    bool leaf(const char *path, JsonKind kind, const char *text, double num, bool flag) override {
        if (!path[0]) {
            return fail("a profile must be a JSON object");
        }
        if (!strncmp(path, "strings[", 8)) {
            return note(path, kind, num);
        }
        const FieldRule *r = rule(path);
        if (r == nullptr) {
            return unknown(path);
        }
        if (!mark(r->bit, path)) {
            return false;
        }
        JsonKind want = r->want == Want::Text ? JsonKind::String : r->want == Want::Bool ? JsonKind::Bool : JsonKind::Number;
        if (kind != want || r->want == Want::Object || r->want == Want::Notes) {
            return typeError(path, words(r->want));
        }
        switch (r->bit) {
            case kSchemaRef:
                // not stored: held to the schema's rule so a file the schema refuses is refused here too
                return printable(text, kSchemaRefMax) ||
                       fail("$schema must be 1 to 80 printable ASCII characters other than \" and \\");
            case kId:
                if (!validId(text)) {
                    return fail("id must be 1 to 32 lowercase letters or digits joined by single dashes");
                }
                strcpy(p.id, text);
                return true;
            case kName:
                if (!validName(text)) {
                    return fail("name must be 1 to 64 printable ASCII characters other than \" and \\");
                }
                strcpy(p.name, text);
                return true;
            case kType:
                if (!strcmp(text, "keyboard")) {
                    p.type = ProfileType::Keyboard;
                } else if (!strcmp(text, "fretboard")) {
                    p.type = ProfileType::Fretboard;
                } else {
                    return fail("type must be keyboard or fretboard");
                }
                return true;
            case kLowest:
                return midi(path, num, p.lowest);
            case kHighest:
                return midi(path, num, p.highest);
            case kWhiteKey:
                if (num < limits::kWhiteKeyMmMin || num > limits::kWhiteKeyMmMax) {
                    return fail("geometry.white_key_mm must be between 5 and 50");
                }
                p.whiteKeyCentiMm = (uint16_t)lround(num * 100.0);
                return true;
            case kFrets:
                if (num < 1 || num > limits::kMaxFrets || !isWhole(num)) {
                    return fail("frets must be a whole number from 1 to 36");
                }
                p.frets = (uint8_t)num;
                return true;
            case kLayout:
                if (!strcmp(text, "per-key")) {
                    p.layout = ProfileLayout::PerKey;
                } else if (!strcmp(text, "strip")) {
                    p.layout = ProfileLayout::Strip;
                } else if (!strcmp(text, "grid")) {
                    p.layout = ProfileLayout::Grid;
                } else {
                    return fail("leds.layout must be per-key, strip or grid");
                }
                return true;
            case kDensity:
                if (num < limits::kDensityMin || num > limits::kDensityMax) {
                    return fail("leds.density_per_m must be between 10 and 300");
                }
                p.densityDeciPerM = (uint16_t)lround(num * 10.0);
                return true;
            case kOffset:
                if (num < 0 || num > limits::kOffsetMax || !isWhole(num)) {
                    return fail("leds.offset must be a whole number from 0 to 32");
                }
                p.offset = (uint8_t)num;
                return true;
            case kReversed:
                p.reversed = flag;
                return true;
            case kSerpentine:
                p.serpentine = flag;
                return true;
            case kRoomLightsDdp:
                p.roomLightsDdp = flag;
                return true;
            default:
                return unknown(path);
        }
    }

   private:
    const FieldRule *rule(const char *path) const {
        for (const FieldRule &r : kFields) {
            if (!strcmp(r.path, path)) {
                return &r;
            }
        }
        return nullptr;
    }
    // one note of strings. The reader gives strings[n] after the list itself, with n counting up from 0 and a
    // list or an object in the list already refused, so each note lands at the next free index. The checks below
    // hold that even for a path the reader never writes, so no index can fall outside the 8 notes held
    bool note(const char *path, JsonKind kind, double num) {
        const char *d = path + 8;
        int index = 0;
        while (*d >= '0' && *d <= '9' && index <= limits::kMaxStrings) {
            index = index * 10 + (*d++ - '0');
        }
        if (d == path + 8 || d[0] != ']' || d[1] != '\0' || !(seen & kStrings) || index < 0 ||
            index != p.stringCount) {
            return fail("strings must be a list of notes");
        }
        if (index >= limits::kMaxStrings) {
            return fail("strings may hold at most 8 notes");
        }
        if (kind != JsonKind::Number || num < 0 || num > 127 || !isWhole(num)) {
            return fail("strings must be whole MIDI notes from 0 to 127");
        }
        p.strings[index] = (uint8_t)num;
        p.stringCount = (uint8_t)(index + 1);
        return true;
    }
    bool unknown(const char *path) {
        snprintf(error, sizeof error, "unknown field %.40s", path);
        return false;
    }
    bool fail(const char *m) {
        snprintf(error, sizeof error, "%s", m);
        return false;
    }
    // the reader refuses a key given twice, so this only holds the rule for a sink fed some other way
    bool mark(uint32_t bit, const char *path) {
        if (seen & bit) {
            snprintf(error, sizeof error, "%.40s appears twice", path);
            return false;
        }
        seen |= bit;
        return true;
    }
    bool typeError(const char *path, const char *want) {
        snprintf(error, sizeof error, "%.40s must be %s", path, want);
        return false;
    }
    bool midi(const char *path, double num, uint8_t &dest) {
        if (num < 0 || num > 127 || !isWhole(num)) {
            snprintf(error, sizeof error, "%.40s must be a whole MIDI note from 0 to 127", path);
            return false;
        }
        dest = (uint8_t)num;
        return true;
    }
};

ProfileResult refuse(const char *m) {
    ProfileResult r{false, ""};
    snprintf(r.message, sizeof r.message, "%s", m);
    return r;
}

// the checks that need several fields at once, shared by the JSON path and
// the flash decoder so neither can admit a profile the other would refuse
const char *crossCheck(const Profile &p) {
    if (p.type == ProfileType::Keyboard) {
        if (p.lowest > p.highest) {
            return "notes.lowest must not be above notes.highest";
        }
        if (p.layout == ProfileLayout::Grid) {
            return "a keyboard cannot use the grid layout";
        }
        if (p.whiteKeyCentiMm == 0) {
            return "a keyboard needs geometry.white_key_mm";
        }
        if (p.layout == ProfileLayout::Strip && p.densityDeciPerM == 0) {
            return "the strip layout needs leds.density_per_m";
        }
        int leds = profileLedCount(p);
        if (leds < 1 || leds > limits::kKeyLedsMax) {
            return "the profile needs more LEDs than the hub can drive (180)";
        }
    } else {
        if (p.stringCount == 0 || p.frets == 0) {
            return "a fretboard needs strings and frets";
        }
        if (p.layout != ProfileLayout::Grid) {
            return "a fretboard must use the grid layout";
        }
        int leds = profileLedCount(p);
        if (leds < 1 || leds > limits::kFretLedsMax) {
            return "the grid needs more LEDs than the hub can drive (150)";
        }
    }
    return nullptr;
}

}  // namespace

ProfileResult parseProfile(const char *json, size_t length, Profile &out) {
    ProfileSink sink;
    // strings up to 95 bytes, the reader's most, reach the field checks, so a name or a $schema a little too long
    // gets its own message
    JsonLimits lim{limits::kProfileJsonBytes, 4, 95, limits::kMaxStrings + 1};
    JsonResult jr = jsonWalk(json, length, lim, sink);
    if (!jr.ok) {
        return refuse(sink.error[0] ? sink.error : jr.message);
    }
    const uint32_t need = kId | kName | kType | kLayout;
    if ((sink.seen & need) != need) {
        return refuse("a profile needs id, name, type and leds.layout");
    }
    Profile &p = sink.p;
    if (p.type == ProfileType::Keyboard) {
        if (!(sink.seen & kLowest) || !(sink.seen & kHighest) || !(sink.seen & kWhiteKey)) {
            return refuse("a keyboard needs notes.lowest, notes.highest and geometry.white_key_mm");
        }
        if (sink.seen & (kStrings | kFrets | kSerpentine)) {
            return refuse("strings, frets and serpentine belong to a fretboard");
        }
    } else {
        if (!(sink.seen & kStrings) || !(sink.seen & kFrets)) {
            return refuse("a fretboard needs strings and frets");
        }
        if (sink.seen & (kNotes | kGeometry)) {
            return refuse("notes and geometry belong to a keyboard");
        }
    }
    if (p.layout == ProfileLayout::Strip && !(sink.seen & kDensity)) {
        return refuse("the strip layout needs leds.density_per_m");
    }
    if (const char *m = crossCheck(p)) {
        return refuse(m);
    }
    out = p;
    return ProfileResult{true, "ok"};
}

Profile defaultProfile() {
    Profile p{};
    strcpy(p.id, "piano-88");
    strcpy(p.name, "88-key keyboard (A0 to C8)");
    p.type = ProfileType::Keyboard;
    p.layout = ProfileLayout::PerKey;
    p.lowest = 21;
    p.highest = 108;
    p.whiteKeyCentiMm = 2350;
    return p;
}

KeyboardProfile toKeyboardProfile(const Profile &p) {
    return KeyboardProfile{p.lowest,
                           p.highest,
                           p.whiteKeyCentiMm / 100.0f,
                           p.layout == ProfileLayout::Strip ? LedLayout::Strip : LedLayout::PerKey,
                           p.densityDeciPerM / 10.0f,
                           (int16_t)p.offset,
                           p.reversed};
}

const char *const kFretboardNotLit = "this firmware cannot light a fret bar yet";

FretProfile toFretProfile(const Profile &p) {
    FretProfile f{};
    f.stringCount = p.stringCount;
    memcpy(f.strings, p.strings, sizeof f.strings);
    f.frets = p.frets;
    f.offset = p.offset;
    f.reversed = p.reversed;
    f.serpentine = p.serpentine;
    return f;
}

int profileLedCount(const Profile &p) {
    if (p.type == ProfileType::Fretboard) {
        return fretLedCount(toFretProfile(p));
    }
    if (p.layout == ProfileLayout::Strip && p.densityDeciPerM == 0) {
        return 0;
    }
    return ledCount(toKeyboardProfile(p));
}

size_t encodeProfile(const Profile &p, uint8_t *out, size_t cap) {
    if (cap < kProfileBytes) {
        return 0;
    }
    memset(out, 0, kProfileBytes);
    memcpy(out, p.id, limits::kIdMax + 1);
    memcpy(out + limits::kIdMax + 1, p.name, limits::kNameMax + 1);
    size_t at = limits::kIdMax + 1 + limits::kNameMax + 1;
    out[at++] = (uint8_t)p.type;
    out[at++] = (uint8_t)p.layout;
    out[at++] = p.lowest;
    out[at++] = p.highest;
    out[at++] = (uint8_t)(p.whiteKeyCentiMm & 0xFF);
    out[at++] = (uint8_t)(p.whiteKeyCentiMm >> 8);
    out[at++] = (uint8_t)(p.densityDeciPerM & 0xFF);
    out[at++] = (uint8_t)(p.densityDeciPerM >> 8);
    out[at++] = p.offset;
    // bit 2 is room_lights.ddp. A record from before the field has it clear and the stream stays off
    out[at++] = (uint8_t)((p.reversed ? 1 : 0) | (p.serpentine ? 2 : 0) | (p.roomLightsDdp ? 4 : 0));
    out[at++] = p.stringCount;
    out[at++] = p.frets;
    memcpy(out + at, p.strings, limits::kMaxStrings);
    return kProfileBytes;
}

bool decodeProfile(const uint8_t *in, size_t length, Profile &out) {
    if (length != kProfileBytes) {
        return false;
    }
    Profile p{};
    memcpy(p.id, in, limits::kIdMax + 1);
    memcpy(p.name, in + limits::kIdMax + 1, limits::kNameMax + 1);
    p.id[limits::kIdMax] = '\0';
    p.name[limits::kNameMax] = '\0';
    size_t at = limits::kIdMax + 1 + limits::kNameMax + 1;
    if (in[at] > 1 || in[at + 1] > 2) {
        return false;
    }
    p.type = (ProfileType)in[at++];
    p.layout = (ProfileLayout)in[at++];
    p.lowest = in[at++];
    p.highest = in[at++];
    p.whiteKeyCentiMm = (uint16_t)(in[at] | (in[at + 1] << 8));
    at += 2;
    p.densityDeciPerM = (uint16_t)(in[at] | (in[at + 1] << 8));
    at += 2;
    p.offset = in[at++];
    p.reversed = in[at] & 1;
    p.serpentine = (in[at] & 2) != 0;
    p.roomLightsDdp = (in[at++] & 4) != 0;
    p.stringCount = in[at++];
    p.frets = in[at++];
    memcpy(p.strings, in + at, limits::kMaxStrings);
    if (!validId(p.id) || !validName(p.name) || p.lowest > 127 || p.highest > 127 || p.offset > limits::kOffsetMax ||
        p.stringCount > limits::kMaxStrings || p.frets > limits::kMaxFrets) {
        return false;
    }
    if (p.type == ProfileType::Keyboard &&
        (p.whiteKeyCentiMm < 500 || p.whiteKeyCentiMm > 5000 ||
         (p.layout == ProfileLayout::Strip && (p.densityDeciPerM < 100 || p.densityDeciPerM > 3000)))) {
        return false;
    }
    for (int i = 0; i < p.stringCount; i++) {
        if (p.strings[i] > 127) {
            return false;
        }
    }
    if (crossCheck(p) != nullptr) {
        return false;
    }
    out = p;
    return true;
}

}  // namespace melophos
