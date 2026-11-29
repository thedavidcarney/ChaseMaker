#pragma once
// ChaseMaker's side of the team "out of date" check (iftk_version_check.h,
// vendored from noschmo-plugin-kit, kit 1.0.1 @ 75e28a5). Release builds
// set CHASEMAKER_RELEASE_VERSION in CMake; without it this is a dev build
// and stays silent + offline. Kept in its own TU so <windows.h>
// never reaches panel_ui.cpp.
#include <string>

namespace version_check {

enum class Level { Quiet, Warn, Alert };   // grey, amber, red

struct Line {
    Level level = Level::Quiet;
    std::string text;
};

void Begin();      // first panel draw; later calls do nothing
Line Get();        // cheap; safe every frame
void Shutdown();   // AE quit (death hook): joins a fetch still running

}  // namespace version_check
