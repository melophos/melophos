#pragma once

#include <stddef.h>

namespace melophos {

enum class JsonKind { String, Number, Bool, Null };

// receives every leaf of a document with a flat path such as "leds.layout" or
// "strings[2]". Return false to stop with a clear error.
class JsonSink {
   public:
    virtual ~JsonSink() {}
    virtual bool leaf(const char *path, JsonKind kind, const char *text, double number, bool flag) = 0;
    // an object or a list begins at path ("" for the whole document), before anything inside it. empty is true
    // for {} and [], which hold no leaves, so this is the only sign of them. A reader that needs only the leaves
    // keeps this default. Return false to stop with a clear error
    virtual bool container(const char * /*path*/, bool /*list*/, bool /*empty*/) { return true; }
};

struct JsonLimits {
    size_t maxBytes;
    int maxDepth;
    size_t maxString;
    int maxArray;
};

struct JsonResult {
    bool ok;
    char message[80];
};

// A bounded, allocation-free reader for documents that arrive from outside.
// It refuses what it does not understand (string escapes, exponents, nesting
// past the limit, a number whose whole part is above 2^53, a number with a
// leading zero) instead of guessing. It also refuses a key that would read as
// another path (an empty key, a key with a dot or a bracket) and a key given
// twice in one object, so every path reaches the sink once at most.
// Each key rereads its object, so maxBytes must stay in the low kilobytes.
JsonResult jsonWalk(const char *text, size_t length, const JsonLimits &limits, JsonSink &sink);

}  // namespace melophos
