#pragma once

#include <stddef.h>

#include "profilestore.h"

namespace melophos {

// the Studio's profile commands, one per message:
//   list                 {"ok":true,"active":"id","profiles":[{"id":..,"name":..}]}. active is "" when the keys
//                        run the built-in piano-88 in place of a stored profile: none is set, the stored one is a
//                        fretboard an older build made active or it could not be read after a restart or a profile
//                        change. A record that goes bad in between leaves the keys and active as they were
//   switch <id>          make a stored profile the active one. Refused unless the profile reads back now
//   put <profile json>   validate against the schema limits and store
//   remove <id>          delete a stored profile
// A fretboard is stored but never made active, since the hub cannot light a fret bar yet. A switch to one is
// refused. So is a put that would turn the active profile into one. A refusal for coming too soon says how many
// seconds to wait.
// Every reply is JSON with "ok" and, when false, a "message" a person can act
// on. Returns true when the command succeeded. A switch or put of the active
// profile sets switched so the caller can reload the LED mapping.
bool handleProfileCommand(ProfileStore &store, const char *message, size_t length, char *reply, size_t cap,
                          bool *activeChanged);

}  // namespace melophos
