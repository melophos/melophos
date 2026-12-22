#include "profilecmd.h"

#include <string.h>

#include "textout.h"

namespace melophos {

namespace {

bool failWith(char *reply, size_t cap, const char *why) {
    TextOut o(reply, cap);
    o.raw("{\"ok\":false,\"message\":");
    o.str(why);
    o.raw("}");
    return false;
}

// the store's refusal in words. A refusal for coming too soon says how long to wait
bool failStatus(const ProfileStore &store, ProfileStore::Status s, char *reply, size_t cap) {
    char why[160];
    store.describe(s, why, sizeof why);
    return failWith(reply, cap, why);
}

bool word(const char *msg, size_t len, const char *w, const char **rest, size_t *restLen) {
    size_t n = strlen(w);
    if (len < n || memcmp(msg, w, n) != 0 || (len > n && msg[n] != ' ')) {
        return false;
    }
    size_t skip = len > n ? n + 1 : n;
    *rest = msg + skip;
    *restLen = len - skip;
    return true;
}

bool copyId(const char *s, size_t n, char *out) {
    if (n == 0 || n > limits::kIdMax) {
        return false;
    }
    memcpy(out, s, n);
    out[n] = '\0';
    return strlen(out) == n;  // an embedded NUL would shorten it
}

// a fretboard has no renderer yet: as the active profile its lights would stay dark without a word
bool refuseFretboard(char *reply, size_t cap) {
    TextOut o(reply, cap);
    o.raw("{\"ok\":false,\"message\":\"a fretboard profile can be stored but ");
    o.raw(kFretboardNotLit);
    o.raw(": switch to a keyboard profile\"}");
    return false;
}

}  // namespace

bool handleProfileCommand(ProfileStore &store, const char *message, size_t length, char *reply, size_t cap,
                          bool *activeChanged) {
    if (activeChanged) {
        *activeChanged = false;
    }
    if (message == nullptr || length == 0 || length > limits::kProfileJsonBytes + 8) {
        return failWith(reply, cap, "the command is empty or too long");
    }
    const char *rest;
    size_t restLen;
    char id[limits::kIdMax + 1];

    if (word(message, length, "list", &rest, &restLen) && restLen == 0) {
        TextOut o(reply, cap);
        char active[limits::kIdMax + 1];
        if (!store.keysProfileId(active, sizeof active)) {
            // the keys run the built-in piano-88, not a stored profile: none is set, the stored one is a fretboard
            // an older build allowed or it did not read back when it was applied. The status names piano-88 then
            active[0] = '\0';
        }
        o.raw("{\"ok\":true,\"active\":");
        o.str(active);
        o.raw(",\"profiles\":[");
        bool first = true;  // an entry that cannot be read is left out, so the comma follows what was written
        for (int i = 0; i < store.count(); i++) {
            char pid[limits::kIdMax + 1];
            Profile p;
            if (!store.idAt(i, pid, sizeof pid) || store.load(pid, p) != ProfileStore::Ok) {
                continue;
            }
            if (!first) {
                o.raw(",");
            }
            first = false;
            o.raw("{\"id\":");
            o.str(p.id);
            o.raw(",\"name\":");
            o.str(p.name);
            o.raw("}");
        }
        o.raw("]}");
        if (o.overflowed()) {
            return failWith(reply, cap, "the profile list does not fit the reply");
        }
        return true;
    }
    if (word(message, length, "switch", &rest, &restLen)) {
        if (!copyId(rest, restLen, id)) {
            return failWith(reply, cap, "switch needs a profile id of 1 to 32 characters");
        }
        // only a profile that reads back now can be checked, so anything else is refused: an unreadable one would
        // otherwise skip the fretboard check and become active
        Profile target;
        ProfileStore::Status loaded = store.load(id, target);
        if (loaded != ProfileStore::Ok) {
            return failStatus(store, loaded, reply, cap);
        }
        if (target.type != ProfileType::Keyboard) {
            return refuseFretboard(reply, cap);
        }
        ProfileStore::Status s = store.setActive(id);
        if (s != ProfileStore::Ok) {
            return failStatus(store, s, reply, cap);
        }
        if (activeChanged) {
            *activeChanged = true;
        }
        TextOut o(reply, cap);
        o.raw("{\"ok\":true,\"active\":");
        o.str(id);
        o.raw("}");
        return true;
    }
    if (word(message, length, "remove", &rest, &restLen)) {
        if (!copyId(rest, restLen, id)) {
            return failWith(reply, cap, "remove needs a profile id of 1 to 32 characters");
        }
        char before[limits::kIdMax + 1] = "";
        char after[limits::kIdMax + 1] = "";
        store.activeId(before, sizeof before);
        ProfileStore::Status s = store.remove(id);
        store.activeId(after, sizeof after);
        if (activeChanged && strcmp(before, after) != 0) {
            // the hub falls back to the default profile. A remove that failed after the pointer was cleared has
            // changed it too
            *activeChanged = true;
        }
        if (s != ProfileStore::Ok) {
            return failStatus(store, s, reply, cap);
        }
        TextOut o(reply, cap);
        o.raw("{\"ok\":true}");
        return true;
    }
    if (word(message, length, "put", &rest, &restLen)) {
        Profile p;
        ProfileResult r = parseProfile(rest, restLen, p);
        if (!r.ok) {
            return failWith(reply, cap, r.message);
        }
        char active[limits::kIdMax + 1] = "";
        store.activeId(active, sizeof active);
        if (p.type != ProfileType::Keyboard && !strcmp(active, p.id)) {
            return refuseFretboard(reply, cap);
        }
        ProfileStore::Status s = store.save(p);
        if (s != ProfileStore::Ok) {
            return failStatus(store, s, reply, cap);
        }
        if (activeChanged && !strcmp(active, p.id)) {
            *activeChanged = true;  // the stored copy changed under the running one
        }
        TextOut o(reply, cap);
        o.raw("{\"ok\":true,\"id\":");
        o.str(p.id);
        o.raw("}");
        return true;
    }
    return failWith(reply, cap, "unknown command: use list, switch, put or remove");
}

}  // namespace melophos
