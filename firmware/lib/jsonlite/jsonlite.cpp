#include "jsonlite.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

namespace melophos {

namespace {

const size_t kPathMax = 64;
// the largest whole part a number may have: 2^53, the range a double holds exactly. The server's counters must stay
// below BIG in server/app/mqtt.py (2^53, exclusive), so the largest it stores is 2^53 - 1 and is never refused here
const uint64_t kMaxWhole = 9007199254740992ull;

class Walker {
   public:
    Walker(const char *t, size_t n, const JsonLimits &l, JsonSink &s) : p_(t), end_(t + n), limits_(l), sink_(s) {}

    JsonResult run() {
        JsonResult result{true, ""};
        path_[0] = '\0';
        if (!value(0, 0)) {
            result.ok = false;
            snprintf(result.message, sizeof result.message, "%s", error_[0] ? error_ : "not valid JSON");
            return result;
        }
        skipSpace();
        if (p_ != end_) {
            result.ok = false;
            snprintf(result.message, sizeof result.message, "extra content after the document");
        }
        return result;
    }

   private:
    const char *p_;
    const char *end_;
    const JsonLimits &limits_;
    JsonSink &sink_;
    char path_[kPathMax];
    char scratch_[96];
    char error_[80] = "";

    bool fail(const char *message) {
        if (!error_[0]) {
            snprintf(error_, sizeof error_, "%s", message);
        }
        return false;
    }

    void skipSpace() {
        while (p_ < end_ && (*p_ == ' ' || *p_ == '\t' || *p_ == '\n' || *p_ == '\r')) {
            p_++;
        }
    }

    bool literal(const char *word) {
        size_t n = strlen(word);
        if ((size_t)(end_ - p_) < n || memcmp(p_, word, n) != 0) {
            return fail("not valid JSON");
        }
        p_ += n;
        return true;
    }

    // copies a string into out, which holds limits_.maxString + 1 bytes at most
    bool string(char *out, size_t cap) {
        p_++;  // opening quote
        size_t n = 0;
        while (p_ < end_ && *p_ != '"') {
            unsigned char c = (unsigned char)*p_;
            if (c < 0x20) {
                return fail("control character inside a string");
            }
            if (c == '\\') {
                return fail("string escapes are not supported");
            }
            if (n >= limits_.maxString || n + 1 >= cap) {
                return fail("a string is too long");
            }
            out[n++] = (char)c;
            p_++;
        }
        if (p_ >= end_) {
            return fail("a string is not closed");
        }
        p_++;
        out[n] = '\0';
        return true;
    }

    bool number(double &out) {
        bool negative = false;
        if (p_ < end_ && *p_ == '-') {
            negative = true;
            p_++;
        }
        // JSON allows no digit after a leading 0: 012 is not twelve
        if (end_ - p_ >= 2 && p_[0] == '0' && p_[1] >= '0' && p_[1] <= '9') {
            return fail("not valid JSON");
        }
        // counted in integers, so the limit is exact: a double would round 2^53 + 1 down to 2^53
        uint64_t whole = 0;
        int digits = 0;
        while (p_ < end_ && *p_ >= '0' && *p_ <= '9') {
            uint64_t digit = (uint64_t)(*p_ - '0');
            if (whole > (kMaxWhole - digit) / 10) {
                return fail("a number is too large");
            }
            whole = whole * 10 + digit;
            digits++;
            p_++;
        }
        if (digits == 0) {
            return fail("not valid JSON");
        }
        double fraction = 0;
        if (p_ < end_ && *p_ == '.') {
            p_++;
            double scale = 0.1;
            int places = 0;
            while (p_ < end_ && *p_ >= '0' && *p_ <= '9') {
                fraction += (*p_ - '0') * scale;
                scale /= 10;
                p_++;
                if (++places > 6) {
                    return fail("a number has too many decimal places");
                }
            }
            if (places == 0) {
                return fail("not valid JSON");
            }
        }
        if (p_ < end_ && (*p_ == 'e' || *p_ == 'E')) {
            return fail("exponent numbers are not supported");
        }
        out = (double)whole + fraction;
        if (negative) {
            out = -out;
        }
        return true;
    }

    bool emit(JsonKind kind, const char *text, double num, bool flag) {
        if (!sink_.leaf(path_, kind, text, num, flag)) {
            return fail("the value was refused");
        }
        return true;
    }

    // tells the sink a container begins at the current path and whether it is empty, which it cannot see otherwise
    bool open(bool list, char close) {
        p_++;
        skipSpace();
        bool empty = p_ < end_ && *p_ == close;
        if (!sink_.container(path_, list, empty)) {
            return fail("the value was refused");
        }
        return true;
    }

    // true when key already names a field of the object whose members begin at from, before to. The reader takes
    // no escapes, so every quote opens or closes a string. A key is the first string after the object's opening or
    // after a comma at the object's own level. Each key reads the object again: at most limits_.maxBytes, which
    // every caller keeps small
    bool repeated(const char *from, const char *to, const char *key) const {
        size_t n = strlen(key);
        int depth = 0;
        bool atKey = true;
        for (const char *q = from; q < to; q++) {
            if (*q == '"') {
                const char *s = ++q;
                while (q < to && *q != '"') {
                    q++;
                }
                if (depth == 0 && atKey && (size_t)(q - s) == n && memcmp(s, key, n) == 0) {
                    return true;
                }
                atKey = atKey && depth != 0;
            } else if (*q == '{' || *q == '[') {
                depth++;
            } else if (*q == '}' || *q == ']') {
                depth--;
            } else if (*q == ',' && depth == 0) {
                atKey = true;
            }
        }
        return false;
    }

    bool value(int depth, size_t pathLen) {
        if (depth > limits_.maxDepth) {
            return fail("the document is nested too deeply");
        }
        skipSpace();
        if (p_ >= end_) {
            return fail("the document ends too early");
        }
        char c = *p_;
        if (c == '{') {
            return object(depth, pathLen);
        }
        if (c == '[') {
            return array(depth, pathLen);
        }
        if (c == '"') {
            if (!string(scratch_, sizeof scratch_)) {
                return false;
            }
            return emit(JsonKind::String, scratch_, 0, false);
        }
        if (c == 't') {
            return literal("true") && emit(JsonKind::Bool, "", 0, true);
        }
        if (c == 'f') {
            return literal("false") && emit(JsonKind::Bool, "", 0, false);
        }
        if (c == 'n') {
            return literal("null") && emit(JsonKind::Null, "", 0, false);
        }
        double num = 0;
        if (!number(num)) {
            return false;
        }
        return emit(JsonKind::Number, "", num, false);
    }

    bool object(int depth, size_t pathLen) {
        if (!open(false, '}')) {
            return false;
        }
        if (p_ < end_ && *p_ == '}') {
            p_++;
            return true;
        }
        const char *members = p_;
        char key[48];
        for (;;) {
            skipSpace();
            if (p_ >= end_ || *p_ != '"') {
                return fail("an object key is missing");
            }
            const char *keyAt = p_;
            if (!string(key, sizeof key)) {
                return false;
            }
            // an empty key adds nothing to the path and a dot or a bracket reads as a step into another field:
            // either would reach the sink as a path the document does not have
            if (key[0] == '\0') {
                return fail("a field name is empty");
            }
            if (strpbrk(key, ".[]") != nullptr) {
                return fail("a field name has a character that is not allowed");
            }
            size_t add = strlen(key) + (pathLen ? 1 : 0);
            if (pathLen + add + 1 > kPathMax) {
                return fail("a field name path is too long");
            }
            size_t at = pathLen;
            if (pathLen) {
                path_[at++] = '.';
            }
            memcpy(path_ + at, key, strlen(key) + 1);
            // a key given twice would reach the sink twice. Readers differ on which copy wins
            if (repeated(members, keyAt, key)) {
                char said[80];
                snprintf(said, sizeof said, "%.60s appears twice", path_);
                return fail(said);
            }
            skipSpace();
            if (p_ >= end_ || *p_ != ':') {
                return fail("a colon is missing");
            }
            p_++;
            if (!value(depth + 1, at + strlen(key))) {
                return false;
            }
            path_[pathLen] = '\0';
            skipSpace();
            if (p_ < end_ && *p_ == ',') {
                p_++;
                continue;
            }
            if (p_ < end_ && *p_ == '}') {
                p_++;
                return true;
            }
            return fail("an object is not closed");
        }
    }

    bool array(int depth, size_t pathLen) {
        if (!open(true, ']')) {
            return false;
        }
        if (p_ < end_ && *p_ == ']') {
            p_++;
            return true;
        }
        for (int index = 0;; index++) {
            if (index >= limits_.maxArray) {
                return fail("an array has too many items");
            }
            char suffix[12];
            int n = snprintf(suffix, sizeof suffix, "[%d]", index);
            if (pathLen + (size_t)n + 1 > kPathMax) {
                return fail("a field name path is too long");
            }
            memcpy(path_ + pathLen, suffix, (size_t)n + 1);
            if (!value(depth + 1, pathLen + (size_t)n)) {
                return false;
            }
            path_[pathLen] = '\0';
            skipSpace();
            if (p_ < end_ && *p_ == ',') {
                p_++;
                continue;
            }
            if (p_ < end_ && *p_ == ']') {
                p_++;
                return true;
            }
            return fail("an array is not closed");
        }
    }
};

}  // namespace

JsonResult jsonWalk(const char *text, size_t length, const JsonLimits &limits, JsonSink &sink) {
    if (text == nullptr || length == 0) {
        return JsonResult{false, "the document is empty"};
    }
    if (length > limits.maxBytes) {
        return JsonResult{false, "the document is too large"};
    }
    Walker w(text, length, limits, sink);
    return w.run();
}

}  // namespace melophos
