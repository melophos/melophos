#pragma once

#include "hal.h"

namespace melophos {

// Wi-Fi update glue. Every build compiles this file, because ota_esp.cpp carries
// the version marker every image needs. The update code inside is compiled only
// when the build defines MELOPHOS_ENABLE_OTA (see melophos_config.h), which no
// environment does. Without it begin() only keeps the marker in the image and
// checkNow() says updates are switched off.
//
// Compiles for the board. It has never run on one: see docs/updates.md for
// what remains and the bring-up checklist.
class OtaService {
   public:
    // first thing in setup(): decides whether this boot is a trial
    void begin(Flash &stateFlash);
    // every loop pass. healthy is this pass's verdict for the trial
    void tick(uint32_t uptimeMs, bool healthy);
    // fetches, verifies and stages an update, then restarts into it. Returns the reason when it does not
    const char *checkNow(uint32_t runningVersion);
    bool enabled() const;
};

}  // namespace melophos
