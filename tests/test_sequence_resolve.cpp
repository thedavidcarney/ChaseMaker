// Which file a picked EXR actually scans.
//
// Blender writes `Wall_v3` + frame `0001` as Wall_v30001.exr, so
// versions in one folder share a prefix/suffix with a digit run. They
// used to be read as frames of one sequence and frame 1 (the OLDEST
// version) got scanned — a re-render looked like a stale cache. Runs
// against the reload test renders named by CHASEMAKER_TEST_RELOAD_DIR
// (versioned_siblings/, real_sequence/, underscore_versions/) and skips
// when that isn't set (renders aren't in the public repo).

#include "test_harness.h"

#include <chrono>
#include <cstdlib>
#include <string>
#include <thread>

#include "exr_scan.h"
#include "panel_state.h"

namespace {

struct Scanned {
    std::string scan_path;
    int scan_frame = -1, frame_count = 0;
    bool has_layer_d = false;
};

const char* ReloadDir()
{
    const char* d = std::getenv("CHASEMAKER_TEST_RELOAD_DIR");
    return (d && *d) ? d : nullptr;
}

Scanned Scan(const std::string& path)
{
    PanelState st;
    exr_scan::StartScan(path, &st, false);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    for (int i = 0; i < 6000 && st.scanning.load(); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    Scanned r;
    if (st.sources.empty()) return r;
    const Source& s = st.sources.front();
    r.scan_path   = s.scan_path;
    r.scan_frame  = s.scan_frame;
    r.frame_count = s.frame_count;
    for (const LayerInfo& L : s.layers)
        if (L.display_name == "Light_D") r.has_layer_d = true;
    return r;
}

bool EndsWith(const std::string& s, const std::string& tail)
{
    return s.size() >= tail.size() &&
           s.compare(s.size() - tail.size(), tail.size(), tail) == 0;
}

} // namespace

TEST(picked_version_is_scanned_not_oldest_sibling)
{
    const char* dir = ReloadDir();
    if (!dir) { th::Skip("CHASEMAKER_TEST_RELOAD_DIR not set"); return; }
    const Scanned r = Scan(std::string(dir) + "/versioned_siblings/Wall_v30001.exr");
    CHECK(EndsWith(r.scan_path, "Wall_v30001.exr"));
    CHECK_EQ(r.frame_count, 1);
    CHECK(r.has_layer_d);
}

TEST(picked_frame_of_real_sequence_is_scanned)
{
    const char* dir = ReloadDir();
    if (!dir) { th::Skip("CHASEMAKER_TEST_RELOAD_DIR not set"); return; }
    const Scanned r = Scan(std::string(dir) + "/real_sequence/Seq_0002.exr");
    CHECK(EndsWith(r.scan_path, "Seq_0002.exr"));
    CHECK_EQ(r.scan_frame, 1);
    CHECK_EQ(r.frame_count, 3);
}

TEST(underscore_versions_stay_separate)
{
    const char* dir = ReloadDir();
    if (!dir) { th::Skip("CHASEMAKER_TEST_RELOAD_DIR not set"); return; }
    const Scanned r = Scan(std::string(dir) + "/underscore_versions/Wall_v3_0001.exr");
    CHECK(EndsWith(r.scan_path, "Wall_v3_0001.exr"));
    CHECK_EQ(r.frame_count, 1);
    CHECK(r.has_layer_d);
}
