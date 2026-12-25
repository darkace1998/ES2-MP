#pragma once
#include <string>

// Which build this is. scripts/build.sh passes `git describe`, so a release reads v0.4.0 and anything built
// between releases names its commit. There is nothing to bump by hand.
#ifndef ES2MP_VERSION
#define ES2MP_VERSION "unknown"
#endif

namespace es2coop {
inline const char* Version() { return ES2MP_VERSION; }

// What to tell the player when the other side runs something else; empty when both match. A build from
// before versions were exchanged sends none, so `theirs` is empty for it.
inline std::string VersionMismatch(const std::string& who, const std::string& theirs, const std::string& mine) {
    if (theirs == mine) return {};
    return "ES2-MP version mismatch: " + who + " has " + (theirs.empty() ? "an older version" : theirs)
         + ", you have " + mine + ". Install the same version on both, or things will be missing or wrong.";
}
}
