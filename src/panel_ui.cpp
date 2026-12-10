#include "panel_ui.h"

#include "panel_state.h"
#include "exr_scan.h"   // IncludeSkippedLayer for the Skipped section
#include "chase_gen.h"
#include "session_io.h"
#include "version_check.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "imgui.h"
#include "imgui_internal.h"   // ImGui::TabItemButton, ImGuiInputTextFlags_*

namespace panel_ui {

namespace {

using namespace chase_gen;

// ===== Preview frame-rate badge =======================================

// A preview that plays under rate lies about the chase: the timing is
// still right (the playhead advances on real elapsed time) but the
// motion you judge it by is not what the comp will do. So say so, over
// the top-left of the picture, with the rate it is actually managing.
//
// Silent while the panel is keeping up — a badge that is always lit is
// not a warning. The measure is this ImGui context's own frame rate
// (a rolling average), i.e. how often this panel actually redraws.
void DrawFpsBadge(ImVec2 top_left, float session_fps)
{
    const float measured = ImGui::GetIO().Framerate;
    if (session_fps < 1.f || measured <= 0.f) return;
    // A little grace, because the redraw timer sits only just above 30
    // and an exact compare would blink the badge on and off every
    // second or two at the boundary.
    if (measured >= session_fps * 0.92f) return;

    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.0f / %.0f fps", measured, session_fps);
    const ImVec2 sz = ImGui::CalcTextSize(buf);
    const ImVec2 pad(5.f, 3.f);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(ImVec2(top_left.x + 4.f, top_left.y + 4.f),
                      ImVec2(top_left.x + 4.f + sz.x + pad.x * 2.f,
                             top_left.y + 4.f + sz.y + pad.y * 2.f),
                      IM_COL32(140, 30, 20, 210), 3.f);
    dl->AddText(ImVec2(top_left.x + 4.f + pad.x, top_left.y + 4.f + pad.y),
                IM_COL32(255, 225, 215, 255), buf);
}

// ===== String / inclusion helpers =====================================

bool ContainsCI(const std::string& haystack, const char* needle)
{
    if (!needle || !*needle) return false;
    const size_t n = std::strlen(needle);
    if (haystack.size() < n) return false;
    auto lower = [](char c) { return static_cast<char>(
        std::tolower(static_cast<unsigned char>(c))); };
    for (size_t i = 0; i + n <= haystack.size(); ++i) {
        bool match = true;
        for (size_t j = 0; j < n; ++j) {
            if (lower(haystack[i + j]) != lower(needle[j])) {
                match = false;
                break;
            }
        }
        if (match) return true;
    }
    return false;
}

int IncludedCount(const std::vector<LayerInfo>& layers)
{
    int n = 0;
    for (const auto& L : layers) if (L.included) ++n;
    return n;
}

int IndexOfHash(const std::vector<LayerInfo>& layers, uint32_t hash)
{
    if (hash == 0) return -1;
    for (int i = 0; i < (int)layers.size(); ++i) {
        if (layers[i].fnv1a_hash == hash) return i;
    }
    return -1;
}

int FullIndexOfIncluded(const std::vector<LayerInfo>& layers, int included_idx)
{
    int sub = 0;
    for (int i = 0; i < static_cast<int>(layers.size()); ++i) {
        if (!layers[i].included) continue;
        if (sub == included_idx) return i;
        ++sub;
    }
    return -1;
}

void TickPreview(PanelState* state, int n_included)
{
    if (n_included == 0) {
        state->preview_playing = false;
        state->preview_index = 0;
        state->preview_accum_ms = 0.f;
        return;
    }
    if (state->preview_index >= n_included) state->preview_index = 0;
    if (!state->preview_playing) {
        state->preview_accum_ms = 0.f;
        return;
    }
    const float dt_ms = ImGui::GetIO().DeltaTime * 1000.f;
    state->preview_accum_ms += dt_ms;
    const float step = std::max(20.f, state->preview_ms_step);
    int safety = 1000;
    while (state->preview_accum_ms >= step && safety-- > 0) {
        state->preview_index = (state->preview_index + 1) % n_included;
        state->preview_accum_ms -= step;
    }
    if (safety <= 0) state->preview_accum_ms = 0.f;
}

// Basename helper — strip directory component for compact source labels.
std::string Basename(const std::string& path)
{
    size_t slash = path.find_last_of("/\\");
    if (slash == std::string::npos) return path;
    return path.substr(slash + 1);
}

// ColorForId, ExtractTagPrefix, and AutotagByName moved into
// panel_state.h so exr_scan can trigger autotag automatically after
// a scan completes (no explicit button needed).

// ===== Frame snapshot =================================================

struct SourceSummary {
    uint32_t    source_id   = 0;
    std::string path;
    std::string scan_path;
    int         scan_frame  = 0;
    int         frame_count = 1;
    bool        animation   = false;
    bool        is_movie    = false;
    int         image_width = 0;
    int         image_height = 0;
    size_t      layer_count = 0;
    size_t      skipped_count = 0;
    bool        is_active   = false;
};

struct FrameSnapshot {
    // Active source (the one whose layers the Staging tab table shows)
    uint32_t                       active_source_id = 0;
    std::string                    exr_path;
    int                            image_width = 0;
    int                            image_height = 0;
    std::vector<LayerInfo>         layers;       // working copy (UI mutates `included`)
    std::vector<SkippedLayer>      skipped;
    // Source list summary (for the Sources tab)
    std::vector<SourceSummary>     source_summaries;
    // Session-level data (deep-copied so the UI sees a consistent frame)
    std::vector<Bind>              binds;
    std::vector<Tag>               tags;
    std::vector<PositionOverride>  position_overrides;
    std::vector<Chase>             chases;
    int                            active_chase_index = -1;
    PanelTab                       active_tab = PanelTab::Sources;
    bool                           chase_in_wizard = false;
    bool                           hide_unchecked = false;
    std::string                    session_save_path;
    // AE's project filename, the natural default for the export prefix.
    std::string                    ae_project_name;
    // What the .aep store last did — "Stored in USC_CatTowers", or the
    // reason it could not.
    std::string                    project_store_status;
    // Status fields
    std::string                    last_error;
    std::string                    last_status;
    bool                           scanning = false;
};

FrameSnapshot TakeSnapshot(PanelState* state)
{
    FrameSnapshot s;
    s.scanning        = state->scanning.load();
    std::lock_guard<std::mutex> lk(state->mu);
    s.active_tab         = state->active_tab;
    s.active_chase_index = state->active_chase_index;
    s.chase_in_wizard    = state->chase_in_wizard;
    s.hide_unchecked     = state->hide_unchecked;
    s.session_save_path  = state->session_save_path;
    s.last_error         = state->last_error;
    s.last_status        = state->last_status;
    if (const Source* src = ActiveSource(*state)) {
        s.active_source_id = src->source_id;
        s.exr_path         = src->path;
        s.image_width      = src->image_width;
        s.image_height     = src->image_height;
    }
    // Unify Staging / centroid / skipped across EVERY loaded
    // source — "all sources are the same scene, activated at all
    // times." Each LayerInfo carries its owning Source's
    // `source_id` (transient) so the table, canvas, and bulk
    // actions build correct LayerRefs per-row. `active_source_id`
    // is informational + drives rescan focus only.
    //
    // When `dedupe_by_name` is on, layers sharing a display_name
    // across sources collapse to ONE row — the winner picked by
    // BuildDedupeKeepSet (explicit user override > highest
    // `total` luminance > first-seen). Using the same keep-set
    // here that autotag / chase generators / AE build use keeps
    // the Staging table consistent with downstream output.
    // Skipped is NOT deduped (it's a diagnostic list; duplicates
    // there don't drive build output).
    //
    // First: build the set of names that DECODED SUCCESSFULLY in
    // ANY source — used to filter the Skipped UI: a layer broken
    // in one source but working in another isn't user-actionable.
    std::unordered_set<std::string> working_names;
    for (const Source& src : state->sources) {
        for (const LayerInfo& L : src.layers) {
            working_names.insert(L.display_name);
        }
    }
    // ONE Staging list across every source (David, 2026-12-10). A new
    // source, a re-included skipped layer or a session load leaves a
    // light unranked; rank the whole union by the current sort then.
    const bool multi_source = state->sources.size() > 1;
    if (multi_source) {
        bool unranked = false;
        for (const Source& src : state->sources) {
            for (const LayerInfo& L : src.layers) {
                if (L.staging_rank < 0) { unranked = true; break; }
            }
            if (unranked) break;
        }
        if (unranked) {
            SortAllSources(*state, state->sort_mode, state->sort_reverse,
                           state->random_seed);
        }
    }
    const auto dedupe_keep = BuildDedupeKeepSet(*state);
    const bool dedupe_on   = state->dedupe_by_name;
    for (const Source& src : state->sources) {
        s.layers.reserve(s.layers.size() + src.layers.size());
        for (const LayerInfo& src_L : src.layers) {
            if (!DedupeKeeps(dedupe_keep, dedupe_on,
                             src.source_id, src_L.fnv1a_hash)) continue;
            LayerInfo L = src_L;
            L.source_id = src.source_id;
            s.layers.push_back(std::move(L));
        }
        s.skipped.reserve(s.skipped.size() + src.skipped.size());
        for (const SkippedLayer& src_sk : src.skipped) {
            // Hide skipped entries that have a working equivalent
            // somewhere — they're noise (broken in this source,
            // fine in another). The build path already prefers the
            // working one; the Staging "Skipped" list is for
            // genuinely unrecoverable layers.
            if (working_names.count(src_sk.display_name)) continue;
            SkippedLayer sk = src_sk;
            sk.source_id = src.source_id;
            s.skipped.push_back(std::move(sk));
        }
    }
    if (multi_source) {
        std::stable_sort(s.layers.begin(), s.layers.end(),
            [](const LayerInfo& a, const LayerInfo& b) {
                return a.staging_rank < b.staging_rank;
            });
    }
    s.source_summaries.reserve(state->sources.size());
    for (const Source& src : state->sources) {
        SourceSummary ss;
        ss.source_id     = src.source_id;
        ss.path          = src.path;
        ss.scan_path     = src.scan_path;
        ss.scan_frame    = src.scan_frame;
        ss.frame_count   = src.frame_count;
        ss.animation     = src.animation;
        ss.is_movie      = src.is_movie;
        ss.image_width   = src.image_width;
        ss.image_height  = src.image_height;
        ss.layer_count   = src.layers.size();
        ss.skipped_count = src.skipped.size();
        ss.is_active     = (src.source_id == s.active_source_id);
        s.source_summaries.push_back(std::move(ss));
    }
    s.ae_project_name    = state->ae_project_name;
    s.project_store_status = state->project_store_status;
    s.binds              = state->binds;
    s.tags               = state->tags;
    s.position_overrides = state->position_overrides;
    s.chases             = state->chases;
    return s;
}

// Push layer inclusion changes back into every owning source. With
// the unified Staging table the working copy can contain layers from
// multiple sources, so we dispatch each row by (source_id +
// display_name). Stale rows (e.g. a layer scrubbed mid-edit by a
// concurrent rescan) are silently ignored.
void PublishInclusionChanges(PanelState* state,
                             const std::vector<LayerInfo>& working)
{
    std::lock_guard<std::mutex> lk(state->mu);
    // Build (source_id -> Source*) for O(1) dispatch.
    std::unordered_map<uint32_t, Source*> by_id;
    by_id.reserve(state->sources.size());
    for (Source& src : state->sources) by_id[src.source_id] = &src;
    for (const LayerInfo& w : working) {
        auto it = by_id.find(w.source_id);
        if (it == by_id.end()) continue;
        Source* src = it->second;
        for (LayerInfo& L : src->layers) {
            if (L.display_name == w.display_name) {
                L.included = w.included;
                break;
            }
        }
    }
}

// Reorder layers by display_name to match `desired_order`. With the
// unified Staging table `desired_order` is a flat list across all
// sources, so we scope the reorder per-source: each source's layers
// vector is permuted to follow the order in which ITS rows appear in
// `desired_order`. Cross-source drags don't migrate a layer between
// sources — they just change the relative order within whichever
// source the dragged row belongs to.
void PublishLayerReorder(PanelState* state,
                         const std::vector<std::string>& desired_order,
                         const std::vector<uint32_t>& desired_source_ids)
{
    std::lock_guard<std::mutex> lk(state->mu);
    if (desired_order.size() != desired_source_ids.size()) return;
    // Per-source: list of display names in the order they appear in
    // the unified working list.
    std::unordered_map<uint32_t, std::vector<std::string>> per_src;
    for (size_t i = 0; i < desired_order.size(); ++i) {
        per_src[desired_source_ids[i]].push_back(desired_order[i]);
    }
    // The flat Staging order IS the drag result: rank every row by its
    // place in it, so a drag can move a light between sources' rows.
    // Rows hidden by dedupe keep their rank, sorting after.
    for (Source& src : state->sources) {
        for (LayerInfo& L : src.layers) {
            for (size_t i = 0; i < desired_order.size(); ++i) {
                if (desired_source_ids[i] == src.source_id &&
                    desired_order[i] == L.display_name) {
                    L.staging_rank = (int)i;
                    break;
                }
            }
        }
    }
    for (Source& src : state->sources) {
        auto it = per_src.find(src.source_id);
        if (it == per_src.end()) continue;
        const std::vector<std::string>& order = it->second;
        if (order.size() != src.layers.size()) continue;
        std::unordered_map<std::string, size_t> idx;
        idx.reserve(src.layers.size());
        for (size_t i = 0; i < src.layers.size(); ++i) {
            idx.emplace(src.layers[i].display_name, i);
        }
        std::vector<LayerInfo> reordered;
        reordered.reserve(src.layers.size());
        bool ok = true;
        for (const std::string& nm : order) {
            auto fi = idx.find(nm);
            if (fi == idx.end()) { ok = false; break; }
            reordered.push_back(src.layers[fi->second]);
        }
        if (ok) src.layers = std::move(reordered);
    }
}

// Legacy single-arg overload (kept for now for any call site that
// still treats Staging as single-source).
void PublishLayerReorder(PanelState* state,
                         const std::vector<std::string>& desired_order)
{
    std::lock_guard<std::mutex> lk(state->mu);
    Source* src = ActiveSource(*state);
    if (!src) return;
    if (src->layers.size() != desired_order.size()) return;
    std::unordered_map<std::string, size_t> idx;
    idx.reserve(src->layers.size());
    for (size_t i = 0; i < src->layers.size(); ++i) {
        idx.emplace(src->layers[i].display_name, i);
    }
    std::vector<LayerInfo> reordered;
    reordered.reserve(src->layers.size());
    for (const auto& name : desired_order) {
        auto it = idx.find(name);
        if (it == idx.end()) return;  // mismatch -> abort, don't corrupt
        reordered.push_back(std::move(src->layers[it->second]));
    }
    src->layers = std::move(reordered);
}

// Re-scan the active source in place (same source_id) — used by the
// preview-size buttons to regenerate thumbnails at the new
// resolution. Routes via AddSourcePath so a movie source re-runs its
// AE-render analysis instead of the OpenEXR scanner. (EXR re-scan
// bumps scan_generation so the renderer frees old thumbnail textures.)
void RequestActiveSourceRescan(PanelState* state)
{
    if (!state || state->scanning.load()) return;
    std::string path;
    uint32_t sid = 0;
    int frame = 0;
    {
        std::lock_guard<std::mutex> lk(state->mu);
        const Source* s = ActiveSource(*state);
        if (!s || s->path.empty()) return;
        path  = s->path;
        sid   = s->source_id;
        frame = s->scan_frame;
    }
    exr_scan::AddSourcePath(path, state, /*append=*/true, sid, frame);
}

// Buttons row above the preview: pick the preview RESOLUTION (which
// is also its on-screen size — bigger res = bigger preview, the
// user's mental model). Changing it regenerates thumbnails for
// EVERY loaded source (multi-source preview composites need all
// thumbs at a consistent size — the active-source-only rescan left
// other sources at their old size, which leaked through as
// missing/mismatched halves of e.g. Center Out symmetric pairs).
// Default stays the small size.
void DrawPreviewSizeButtons(PanelState* state, bool scanning)
{
    static const int  kSizes[] = { 256, 384, 512, 768, 1024 };
    static const char* kLabels[] = { "S", "M", "L", "XL", "XXL" };
    ImGui::TextDisabled("Preview size:");
    ImGui::SameLine();
    for (int i = 0; i < 5; ++i) {
        const bool cur = (state->thumb_max_width == kSizes[i]);
        if (cur)
            ImGui::PushStyleColor(ImGuiCol_Button,
                                  ImVec4(0.28f, 0.52f, 0.30f, 1.f));
        ImGui::BeginDisabled(scanning);
        if (ImGui::SmallButton(kLabels[i])) {
            state->thumb_max_width = kSizes[i];
            // Queue every source for rescan; the Sources tab drains
            // one per frame (StartScan refuses re-entry while one is
            // running, so we serialise via pending_rescans).
            std::lock_guard<std::mutex> lk(state->mu);
            // Keep queued new adds (id 0: drops / project items).
            state->pending_rescans.erase(std::remove_if(
                state->pending_rescans.begin(), state->pending_rescans.end(),
                [](const PanelState::PendingRescan& q) { return q.id != 0; }),
                state->pending_rescans.end());
            for (const Source& s : state->sources) {
                if (s.path.empty()) continue;
                state->pending_rescans.push_back(
                    { s.source_id, s.path, s.scan_frame });
            }
        }
        ImGui::EndDisabled();
        if (cur) ImGui::PopStyleColor();
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("%d px (regenerates thumbnails for all sources)",
                              kSizes[i]);
        ImGui::SameLine();
    }
    ImGui::NewLine();
}

// ===== Centroid canvas =================================================

void DrawCentroidCanvas(const std::vector<LayerInfo>& layers,
                        uint32_t source_id,
                        const std::vector<PositionOverride>& overrides,
                        int image_w, int image_h,
                        int highlight_full_index,
                        int selected_index,
                        SortMode sort_mode,
                        float requested_height,
                        PanelState* state = nullptr,
                        bool allow_drag = true)
{
    const float pane_w = ImGui::GetContentRegionAvail().x;
    if (pane_w < 80.f) {
        ImGui::Dummy(ImVec2(0.f, requested_height));
        return;
    }
    const float aspect = (image_w > 0 && image_h > 0)
        ? static_cast<float>(image_w) / static_cast<float>(image_h)
        : 16.f / 9.f;
    float canvas_w = pane_w - 4.f;
    float canvas_h = canvas_w / aspect;
    if (canvas_h > requested_height) {
        canvas_h = requested_height;
        canvas_w = canvas_h * aspect;
    }
    canvas_w = std::max(80.f, canvas_w);
    canvas_h = std::max(40.f, canvas_h);

    const ImVec2 origin = ImGui::GetCursorScreenPos();
    const ImVec2 max(origin.x + canvas_w, origin.y + canvas_h);
    ImDrawList* dl = ImGui::GetWindowDrawList();

    // Interactive hit-test layer over the canvas. InvisibleButton
    // registers clicks + drag tracking without consuming the visual
    // area (we still draw the rect/dots manually below).
    bool hovered = false, active = false;
    if (state) {
        ImGui::InvisibleButton("centroid_canvas_hit",
                               ImVec2(canvas_w, canvas_h));
        hovered = ImGui::IsItemHovered();
        active  = ImGui::IsItemActive();
    }

    dl->AddRectFilled(origin, max, IM_COL32(20, 22, 26, 255), 4.f);
    dl->AddRect(origin, max, IM_COL32(70, 72, 78, 255), 4.f);
    const float midx = origin.x + canvas_w * 0.5f;
    const float midy = origin.y + canvas_h * 0.5f;
    dl->AddLine(ImVec2(origin.x, midy), ImVec2(max.x, midy),
                IM_COL32(48, 50, 56, 255));
    dl->AddLine(ImVec2(midx, origin.y), ImVec2(midx, max.y),
                IM_COL32(48, 50, 56, 255));

    // Per-row source_id: with the unified Staging table each
    // LayerInfo carries its owning Source's id, so override matching
    // uses L.source_id (not the function-scope `source_id`, which is
    // now the active source — informational only).
    auto override_pos = [&](const LayerInfo& L, float& ox, float& oy) -> bool {
        for (const auto& po : overrides) {
            if (po.layer.source_id == L.source_id &&
                po.layer.fnv1a_hash == L.fnv1a_hash) {
                ox = po.cx;
                oy = po.cy;
                return true;
            }
        }
        return false;
    };
    // effective_xy returns the position to render for a given layer.
    // When the layer is bound (and state is provided), all members of
    // the bind collapse to ONE position so the canvas shows a single
    // dot per bind. Position priority:
    //   1. Any bind member's position override
    //   2. Mean of bind members' scanned centroids
    //   3. Single-layer override
    //   4. Scanned centroid
    auto effective_xy = [&](const LayerInfo& L, float& dx, float& dy) {
        if (state) {
            LayerRef ref{ L.source_id, L.fnv1a_hash };
            if (const Bind* b = BindOfLayer(*state, ref)) {
                // Any-member override wins.
                for (const auto& m : b->members) {
                    for (const auto& po : overrides) {
                        if (po.layer == m) {
                            dx = po.cx; dy = po.cy;
                            return;
                        }
                    }
                }
                // Mean of member centroids.
                float sx = 0.f, sy = 0.f; int n = 0;
                for (const auto& m : b->members) {
                    const LayerInfo* mL = FindLayerByRef(*state, m);
                    if (mL) {
                        sx += LayerDisplayX(*mL, sort_mode);
                        sy += LayerDisplayY(*mL, sort_mode);
                        ++n;
                    }
                }
                if (n > 0) { dx = sx / n; dy = sy / n; return; }
            }
        }
        if (override_pos(L, dx, dy)) return;
        dx = LayerDisplayX(L, sort_mode);
        dy = LayerDisplayY(L, sort_mode);
    };

    // ---- Interaction: hold-delay drag-arm, then drag, then commit. ----
    if (state) {
        const ImGuiIO& io = ImGui::GetIO();
        const ImVec2 mp = ImGui::GetMousePos();
        const float mx_norm = std::min(1.f, std::max(0.f,
                                    (mp.x - origin.x) / canvas_w));
        const float my_norm = std::min(1.f, std::max(0.f,
                                    (mp.y - origin.y) / canvas_h));

        // Helper: find the closest dot under the cursor (or -1).
        auto hit_test_dot = [&]() -> int {
            int hit = -1;
            float best_d2 = 81.f;  // 9 px² hit radius
            for (int i = 0; i < (int)layers.size(); ++i) {
                float dx, dy;
                effective_xy(layers[i], dx, dy);
                const float sx = origin.x + dx * canvas_w;
                const float sy = origin.y + dy * canvas_h;
                const float ddx = sx - mp.x;
                const float ddy = sy - mp.y;
                const float d2 = ddx*ddx + ddy*ddy;
                if (d2 < best_d2) { best_d2 = d2; hit = i; }
            }
            return hit;
        };

        // Phase 1: idle → arm on mouse-down over a dot.
        // Selection happens IMMEDIATELY on mouse-down so the row
        // tint + canvas ring update without waiting for release.
        // The drag itself still requires holding for
        // kCentroidDragHoldSeconds to avoid accidental moves.
        if (state->drag_layer_hash == 0 &&
            state->drag_armed_layer_hash == 0 &&
            hovered &&
            ImGui::IsMouseClicked(ImGuiMouseButton_Left))
        {
            int hit = hit_test_dot();
            if (hit >= 0) {
                // Drag-to-reposition the centroid is a Staging-only
                // affordance (Staging is the master config; Chase mode
                // is for manual tweaks, not moving lights around). When
                // drags are disabled we still select on press so the
                // click-to-pin preview works in the chase editor.
                if (allow_drag) {
                    // Arm against the HIT dot's owning source so a
                    // drag on a non-active-source layer still writes
                    // the override to the right (source_id, hash).
                    state->drag_armed_source_id  = layers[hit].source_id;
                    state->drag_armed_layer_hash = layers[hit].fnv1a_hash;
                    state->drag_armed_press_time = ImGui::GetTime();
                }
                // Plain-click-style selection on press: replace the
                // multi-select set with this single layer so the
                // visual + context-menu state matches the row-click
                // path's behavior.
                state->selected_hash       = layers[hit].fnv1a_hash;
                state->last_selected_hash  = layers[hit].fnv1a_hash;
                state->selected_hashes.clear();
                state->selected_hashes.push_back(layers[hit].fnv1a_hash);
            }
        }

        // Phase 2: armed → either drag (upgrade after hold) or end
        // (release before hold).
        if (state->drag_armed_layer_hash != 0) {
            const bool released = ImGui::IsMouseReleased(ImGuiMouseButton_Left);
            const double held = ImGui::GetTime() - state->drag_armed_press_time;
            if (released) {
                // Released before hold threshold — selection already
                // happened on press; nothing else to commit.
                state->drag_armed_layer_hash = 0;
                state->drag_armed_source_id  = 0;
                (void)io;
            } else if (held >= kCentroidDragHoldSeconds) {
                // Hold threshold reached → enter drag.
                state->drag_layer_source_id = state->drag_armed_source_id;
                state->drag_layer_hash      = state->drag_armed_layer_hash;
                state->drag_cursor_x        = mx_norm;
                state->drag_cursor_y        = my_norm;
                state->drag_armed_layer_hash = 0;
                state->drag_armed_source_id  = 0;
            }
        }

        // Phase 3: actively dragging.
        if (state->drag_layer_hash != 0 && active) {
            state->drag_cursor_x = mx_norm;
            state->drag_cursor_y = my_norm;
        }
        if (state->drag_layer_hash != 0 &&
            ImGui::IsMouseReleased(ImGuiMouseButton_Left))
        {
            LayerRef ref{ state->drag_layer_source_id, state->drag_layer_hash };
            std::lock_guard<std::mutex> lk(state->mu);
            // If the dragged layer is part of a bind, write the
            // override to ALL bind members so the whole bind moves
            // together. Otherwise it's a single-layer override.
            std::vector<LayerRef> targets;
            const Bind* b = BindOfLayer(*state, ref);
            if (b) {
                for (const auto& m : b->members) targets.push_back(m);
            } else {
                targets.push_back(ref);
            }
            for (const LayerRef& tgt : targets) {
                bool found = false;
                for (auto& po : state->position_overrides) {
                    if (po.layer == tgt) {
                        po.cx = state->drag_cursor_x;
                        po.cy = state->drag_cursor_y;
                        found = true;
                        break;
                    }
                }
                if (!found) {
                    state->position_overrides.push_back(
                        PositionOverride{ tgt, state->drag_cursor_x,
                                          state->drag_cursor_y, 0.f });
                }
            }
            state->drag_layer_hash = 0;
            state->drag_layer_source_id = 0;
        }
    }

    // ---- Draw the dots. Dragging dot follows the cursor. ----
    for (int i = 0; i < static_cast<int>(layers.size()); ++i) {
        const LayerInfo& L = layers[i];
        float dx, dy;
        if (state && state->drag_layer_hash == L.fnv1a_hash &&
            state->drag_layer_source_id == L.source_id)
        {
            dx = state->drag_cursor_x;
            dy = state->drag_cursor_y;
        } else {
            effective_xy(L, dx, dy);
        }
        const float x = origin.x + dx * canvas_w;
        const float y = origin.y + dy * canvas_h;
        if (!L.included) {
            dl->AddCircleFilled(ImVec2(x, y), 2.5f, IM_COL32(80, 80, 86, 200));
        } else {
            dl->AddCircleFilled(ImVec2(x, y), 3.0f, IM_COL32(220, 200, 80, 220));
        }
    }
    if (selected_index >= 0 && selected_index < static_cast<int>(layers.size())) {
        const LayerInfo& L = layers[selected_index];
        float dx, dy;
        if (state && state->drag_layer_hash == L.fnv1a_hash &&
            state->drag_layer_source_id == L.source_id)
        {
            dx = state->drag_cursor_x;
            dy = state->drag_cursor_y;
        } else {
            effective_xy(L, dx, dy);
        }
        const float x = origin.x + dx * canvas_w;
        const float y = origin.y + dy * canvas_h;
        dl->AddCircleFilled(ImVec2(x, y), 7.f, IM_COL32(120, 180, 255, 70));
        dl->AddCircle(ImVec2(x, y), 7.f, IM_COL32(120, 180, 255, 255), 0, 2.f);
    }
    if (highlight_full_index >= 0 &&
        highlight_full_index < static_cast<int>(layers.size())) {
        const LayerInfo& L = layers[highlight_full_index];
        float dx, dy;
        effective_xy(L, dx, dy);
        const float x = origin.x + dx * canvas_w;
        const float y = origin.y + dy * canvas_h;
        dl->AddCircleFilled(ImVec2(x, y), 8.f, IM_COL32(255, 240, 160, 90));
        dl->AddCircle(ImVec2(x, y), 8.f, IM_COL32(255, 240, 160, 255), 0, 2.f);
    }

    // When NOT interactive, still need to advance the cursor for
    // layout flow (InvisibleButton did it in the interactive path).
    if (!state) ImGui::Dummy(ImVec2(canvas_w, canvas_h));
}

void DrawPositionBar(float pos)
{
    constexpr float kBarHeight = 8.f;
    ImGui::Dummy(ImVec2(0.f, 2.f));
    const ImVec2 p_min = ImGui::GetCursorScreenPos();
    const float avail = std::max(80.f, ImGui::GetContentRegionAvail().x);
    const ImVec2 p_max(p_min.x + avail, p_min.y + kBarHeight);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(p_min, p_max, IM_COL32(60, 60, 65, 255), 2.f);
    const float clamped = pos < 0.f ? 0.f : (pos > 1.f ? 1.f : pos);
    const float marker_x = p_min.x + clamped * avail;
    dl->AddRectFilled(ImVec2(marker_x - 1.f, p_min.y - 1.f),
                      ImVec2(marker_x + 1.f, p_max.y + 1.f),
                      IM_COL32(220, 200, 80, 255));
    ImGui::Dummy(ImVec2(avail, kBarHeight + 2.f));
}

float SortPosition(const LayerInfo& L, SortMode mode, double max_brightness)
{
    switch (mode) {
    case SortMode::CentroidX:  return L.cx;
    case SortMode::CentroidY:  return L.cy;
    case SortMode::HotspotX:   return L.cx_hot;
    case SortMode::HotspotY:   return L.cy_hot;
    case SortMode::PeakX:      return L.peak_x;
    case SortMode::PeakY:      return L.peak_y;
    case SortMode::Brightness:
        return max_brightness > 0.0
            ? static_cast<float>(L.total / max_brightness)
            : 0.f;
    case SortMode::RadialSweep: {
        float a = std::atan2(L.cy - 0.5f, L.cx - 0.5f);
        constexpr float kPi = 3.14159265f;
        return (a + kPi) / (2.f * kPi);
    }
    case SortMode::DistanceFromCenter: {
        float dx = L.cx - 0.5f, dy = L.cy - 0.5f;
        return std::sqrt(dx * dx + dy * dy) / std::sqrt(0.5f);
    }
    case SortMode::Random:
    case SortMode::Alphabetical:
    case SortMode::IncludedFirst:
    case SortMode::TagName:
    case SortMode::EffectiveX:
    case SortMode::EffectiveY:
        return -1.f;
    }
    return 0.f;
}

// ===== Layers table (Staging tab) =====================================

enum class TableCol : int {
    None = 0, Index, On, Src, Layer, Tags, X, Y, Z,
};

struct TableInteractionResult {
    int       clicked_row = -1;      // -1 if no click
    int       drag_from   = -1;
    int       drag_to     = -1;      // valid if drag_from >= 0
    bool      open_context_menu = false;
    int       context_menu_row = -1;
    TableCol  header_clicked_col = TableCol::None;
};

// Returns row interaction. Caller persists selection / drag results.
TableInteractionResult DrawLayersTable(std::vector<LayerInfo>& layers,
                                       uint32_t source_id,
                                       const std::vector<Bind>& binds,
                                       const std::vector<Tag>& tags,
                                       const std::vector<PositionOverride>& state_position_overrides,
                                       const std::vector<uint32_t>& selected_set,
                                       int highlight_full_index,
                                       int selected_index,
                                       SortMode sort_mode,
                                       bool show_source_col,
                                       bool hide_unchecked,
                                       float table_height)
{
    TableInteractionResult r;
    if (layers.empty()) return r;

    constexpr ImGuiTableFlags kTableFlags =
        ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersV |
        ImGuiTableFlags_BordersOuterH | ImGuiTableFlags_SizingStretchProp |
        ImGuiTableFlags_ScrollY;

    double max_brightness = 0.0;
    for (const auto& L : layers) {
        if (L.total > max_brightness) max_brightness = L.total;
    }

    const int n_cols = show_source_col ? 8 : 7;
    if (!ImGui::BeginTable("layers", n_cols, kTableFlags,
                           ImVec2(0.f, table_height))) {
        return r;
    }
    ImGui::TableSetupScrollFreeze(0, 1);
    ImGui::TableSetupColumn("#",   ImGuiTableColumnFlags_WidthFixed, 32.f);
    ImGui::TableSetupColumn("On",  ImGuiTableColumnFlags_WidthFixed, 28.f);
    if (show_source_col) {
        ImGui::TableSetupColumn("Src", ImGuiTableColumnFlags_WidthFixed, 64.f);
    }
    ImGui::TableSetupColumn("Layer",   ImGuiTableColumnFlags_WidthStretch, 3.0f);
    ImGui::TableSetupColumn("Tags",    ImGuiTableColumnFlags_WidthStretch, 1.5f);
    ImGui::TableSetupColumn("X",       ImGuiTableColumnFlags_WidthFixed, 48.f);
    ImGui::TableSetupColumn("Y",       ImGuiTableColumnFlags_WidthFixed, 48.f);
    ImGui::TableSetupColumn("Z",       ImGuiTableColumnFlags_WidthFixed, 48.f);
    // Manual headers so we can detect clicks on each column and use
    // them as sort shortcuts.
    auto header_with_click = [&](const char* label,
                                  TableCol col,
                                  const char* tooltip = nullptr)
    {
        ImGui::TableHeader(label);
        if (ImGui::IsItemClicked()) r.header_clicked_col = col;
        if (tooltip && ImGui::IsItemHovered()) ImGui::SetTooltip("%s", tooltip);
    };
    ImGui::TableNextRow(ImGuiTableRowFlags_Headers);
    ImGui::TableNextColumn(); ImGui::TableHeader("#");
    ImGui::TableNextColumn();
    header_with_click("On", TableCol::On, "Click to sort included rows first");
    if (show_source_col) {
        ImGui::TableNextColumn();
        header_with_click("Src", TableCol::Src, "Click to sort by source");
    }
    ImGui::TableNextColumn();
    header_with_click("Layer", TableCol::Layer,
        "Click to sort alphabetically (toggle direction on re-click)");
    ImGui::TableNextColumn();
    header_with_click("Tags", TableCol::Tags,
        "Click to group by tag (alphabetical, untagged last)");
    ImGui::TableNextColumn();
    header_with_click("X", TableCol::X, "Click to sort by effective X");
    ImGui::TableNextColumn();
    header_with_click("Y", TableCol::Y, "Click to sort by effective Y");
    ImGui::TableNextColumn();
    header_with_click("Z", TableCol::Z, "Click to sort by Z (mostly 0)");

    // Build per-layer lookups for bind + tag membership. Each row
    // matches against ITS OWN source_id (the unified Staging table
    // mixes layers from every loaded source).
    auto bind_for = [&](const LayerInfo& L) -> const Bind* {
        for (const auto& b : binds) {
            for (const auto& m : b.members) {
                if (m.source_id == L.source_id &&
                    m.fnv1a_hash == L.fnv1a_hash)
                    return &b;
            }
        }
        return nullptr;
    };
    auto tags_for = [&](const LayerInfo& L, std::vector<const Tag*>& out) {
        out.clear();
        for (const auto& t : tags) {
            for (const auto& m : t.members) {
                if (m.source_id == L.source_id &&
                    m.fnv1a_hash == L.fnv1a_hash) {
                    out.push_back(&t);
                    break;
                }
            }
        }
    };
    std::vector<const Tag*> tag_list;

    // Helper: pick high-contrast text color (black or white) for a
    // given background. Uses Rec.709 luminance; threshold tuned by eye.
    auto contrasting_text = [](ImU32 bg) -> ImU32 {
        int r = (bg >>  0) & 0xFF;
        int g = (bg >>  8) & 0xFF;
        int b = (bg >> 16) & 0xFF;
        float Y = 0.2126f * r + 0.7152f * g + 0.0722f * b;  // 0..255
        return (Y > 140.f) ? IM_COL32(20, 20, 20, 255)
                           : IM_COL32(240, 240, 240, 255);
    };

    for (int i = 0; i < static_cast<int>(layers.size()); ++i) {
        LayerInfo& L = layers[i];
        if (hide_unchecked && !L.included) continue;
        ImGui::TableNextRow();

        // Wrap the entire row in PushID(i) so every widget inside —
        // tag pills, checkbox, drag source, etc. — has a unique ID
        // even when their labels repeat across rows (e.g. tag "Fire"
        // pill rendered on many rows after Autotag by name).
        ImGui::PushID(i);

        const Bind* b = bind_for(L);
        // "Selected" = in the multi-select set (drives bulk actions).
        // The single-row "focus" (selected_index) gets a slightly
        // brighter tint to indicate it's the keyboard/anchor row.
        bool in_set = false;
        for (uint32_t h : selected_set) {
            if (h == L.fnv1a_hash) { in_set = true; break; }
        }
        if (i == highlight_full_index) {
            ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg0,
                                   IM_COL32(120, 80, 30, 80));
        } else if (i == selected_index) {
            ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg0,
                                   IM_COL32(95, 165, 240, 200));
        } else if (in_set) {
            ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg0,
                                   IM_COL32(60, 125, 200, 165));
        } else if (b) {
            ImU32 c = b->color;
            ImU32 faded = (c & 0x00FFFFFFu) | 0x40000000u;
            ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg0, faded);
        } else if (!L.included) {
            ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg0,
                                   IM_COL32(40, 40, 44, 120));
        }

        // # column with row-spanning Selectable for click + DnD.
        ImGui::TableNextColumn();
        const bool is_selected = (i == selected_index);
        if (ImGui::Selectable("##row", is_selected,
                ImGuiSelectableFlags_SpanAllColumns |
                ImGuiSelectableFlags_AllowOverlap)) {
            r.clicked_row = i;
        }
        if (ImGui::IsItemHovered() &&
            ImGui::IsMouseClicked(ImGuiMouseButton_Right))
        {
            r.open_context_menu = true;
            r.context_menu_row = i;
        }
        if (ImGui::BeginDragDropSource(ImGuiDragDropFlags_SourceAllowNullID)) {
            ImGui::SetDragDropPayload("CM_ROW", &i, sizeof(int));
            ImGui::Text("Move: %s", L.display_name.c_str());
            ImGui::EndDragDropSource();
        }
        if (ImGui::BeginDragDropTarget()) {
            if (const ImGuiPayload* payload = ImGui::AcceptDragDropPayload("CM_ROW")) {
                int src_i = *(const int*)payload->Data;
                if (src_i != i) {
                    r.drag_from = src_i;
                    r.drag_to   = i;
                }
            }
            ImGui::EndDragDropTarget();
        }
        ImGui::SameLine();
        if (L.included) ImGui::Text("%d", i + 1);
        else            ImGui::TextDisabled("%d", i + 1);

        // On column
        ImGui::TableNextColumn();
        ImGui::Checkbox("##on", &L.included);

        // Source column (only when 2+ sources). Shows each row's
        // OWN source_id so the unified table is readable.
        if (show_source_col) {
            ImGui::TableNextColumn();
            ImGui::TextDisabled("#%u", L.source_id);
        }

        // Layer column (name + optional bind badge)
        ImGui::TableNextColumn();
        if (b) {
            ImGui::TextColored(ImVec4(0.6f, 0.85f, 1.0f, 1.0f),
                               "[%s] ", b->name.c_str());
            ImGui::SameLine(0.f, 4.f);
        }
        if (L.included) ImGui::TextUnformatted(L.display_name.c_str());
        else            ImGui::TextDisabled("%s", L.display_name.c_str());
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("FNV-1a hash: 0x%08x\nTotal luminance: %.4g",
                              L.fnv1a_hash, L.total);
        }

        // Tags column (pills). Each pill is keyed by tag_id (PushID)
        // so identical labels across rows don't collide. Text color
        // is chosen for legibility against the pill background.
        ImGui::TableNextColumn();
        tags_for(L, tag_list);
        for (size_t ti = 0; ti < tag_list.size(); ++ti) {
            const Tag* t = tag_list[ti];
            const ImU32 bg_col = t->color;
            const ImU32 fg_col = contrasting_text(bg_col);
            const ImVec4 bg_v = ImGui::ColorConvertU32ToFloat4(bg_col);
            const ImVec4 fg_v = ImGui::ColorConvertU32ToFloat4(fg_col);
            ImGui::PushID(static_cast<int>(t->tag_id));
            ImGui::PushStyleColor(ImGuiCol_Button, bg_v);
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, bg_v);
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, bg_v);
            ImGui::PushStyleColor(ImGuiCol_Text, fg_v);
            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(4.f, 0.f));
            ImGui::SmallButton(t->name.c_str());
            ImGui::PopStyleVar();
            ImGui::PopStyleColor(4);
            ImGui::PopID();
            if (ti + 1 < tag_list.size()) ImGui::SameLine(0.f, 2.f);
        }

        // X / Y / Z columns. Reads through the same effective-position
        // logic the canvas uses so bound layers and overridden layers
        // display the same values you see on the dot.
        float dx = LayerDisplayX(L, sort_mode);
        float dy = LayerDisplayY(L, sort_mode);
        float dz = 0.f;
        // Single-layer override is the only place cz lives today.
        for (size_t poi = 0; poi < state_position_overrides.size(); ++poi) {
            const auto& po = state_position_overrides[poi];
            if (po.layer.source_id == source_id &&
                po.layer.fnv1a_hash == L.fnv1a_hash)
            {
                dx = po.cx; dy = po.cy; dz = po.cz;
                break;
            }
        }
        ImGui::TableNextColumn();
        if (L.included) ImGui::Text("%.2f", dx); else ImGui::TextDisabled("%.2f", dx);
        ImGui::TableNextColumn();
        if (L.included) ImGui::Text("%.2f", dy); else ImGui::TextDisabled("%.2f", dy);
        ImGui::TableNextColumn();
        if (L.included) ImGui::Text("%.2f", dz); else ImGui::TextDisabled("%.2f", dz);
        (void)max_brightness;
        ImGui::PopID();  // matches the PushID(i) at the top of the row
    }
    ImGui::EndTable();
    return r;
}

void DrawSkippedSection(PanelState* state, uint32_t /*active_src*/,
                        const std::vector<SkippedLayer>& skipped)
{
    if (skipped.empty()) return;
    std::string header = "Skipped (" + std::to_string(skipped.size()) +
                         ")  \xE2\x80\x94  click Include if a layer was "
                         "wrongly classified###skipped";
    // Resolve source_id -> filename tail once so each row can name
    // its source instead of just showing an opaque numeric id.
    std::unordered_map<uint32_t, std::string> src_tail;
    if (state) {
        std::lock_guard<std::mutex> lk(state->mu);
        for (const Source& src : state->sources) {
            size_t p = src.path.find_last_of("/\\");
            src_tail[src.source_id] = (p == std::string::npos)
                ? src.path : src.path.substr(p + 1);
        }
    }
    if (ImGui::CollapsingHeader(header.c_str())) {
        for (size_t i = 0; i < skipped.size(); ++i) {
            const SkippedLayer& s = skipped[i];
            ImGui::PushID(static_cast<int>(i));
            // "all black" and "read failed" stay un-includable; their
            // payload data is genuinely useless (or unreadable). The
            // common false-positive case is substring matches like
            // "Crypto*" — those are include-able.
            const bool includable =
                (s.reason != "all black") &&
                (s.reason != "read failed") &&
                (s.reason != "not RGB-complete");
            ImGui::BeginDisabled(!includable || state == nullptr);
            if (ImGui::SmallButton("Include")) {
                // Use each row's OWN source_id (the unified Skipped
                // list mixes every loaded source); active_src is
                // ignored.
                exr_scan::IncludeSkippedLayer(state, s.source_id,
                                              s.display_name);
            }
            ImGui::EndDisabled();
            ImGui::SameLine();
            auto tit = src_tail.find(s.source_id);
            const char* src_name = tit != src_tail.end()
                ? tit->second.c_str() : "(unknown)";
            ImGui::Text("[%s]  %s  \xE2\x80\x94  %s",
                        src_name,
                        s.display_name.c_str(), s.reason.c_str());
            ImGui::PopID();
        }
    }
}

// ===== Sources tab ====================================================

void DrawGeneratePack(PanelState* state, const FrameSnapshot& snap);

// The four things that have to be right before generating chases —
// how many lights are actually staged, what got left out, the project
// frame rate, and the loop length. Everything here is a read of state
// the Sources tab already owns; it is gathered in one place so the
// answer to "is this scene set up correctly" is one glance rather than
// a hunt across the panel.
void DrawQuickStart(PanelState* state, FrameSnapshot& snap)
{
    if (snap.layers.empty() && snap.source_summaries.empty()) return;

    int lights = 0, excluded = 0;
    std::string excluded_names, hint_names;
    int hint_count = 0;
    for (const auto& L : snap.layers) {
        if (L.included) { ++lights; continue; }
        ++excluded;
        if (excluded <= 3) {
            if (!excluded_names.empty()) excluded_names += ", ";
            excluded_names += L.display_name;
        }
    }
    for (const auto& L : snap.layers) {
        if (!L.included) continue;
        if (exr_scan::EnvironmentHint(L.display_name).empty()) continue;
        ++hint_count;
        if (hint_count <= 3) {
            if (!hint_names.empty()) hint_names += ", ";
            hint_names += L.display_name;
        }
    }

    ImGui::SeparatorText("Quick start");

    ImGui::Text("%d light%s ready", lights, lights == 1 ? "" : "s");
    if (excluded > 0) {
        ImGui::SameLine();
        ImGui::TextDisabled("\xE2\x80\xA2  %d excluded (%s%s)", excluded,
                            excluded_names.c_str(),
                            excluded > 3 ? ", ..." : "");
    }

    // Scenery-looking names are a suggestion, never an automatic
    // exclusion — pass names are arbitrary and "Ambient Wash" may well
    // be a real fixture. One click acts on it.
    if (hint_count > 0) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.f, 0.62f, 0.18f, 1.f));
        ImGui::Text("%d name%s look%s like scenery: %s%s", hint_count,
                    hint_count == 1 ? "" : "s",
                    hint_count == 1 ? "s" : "", hint_names.c_str(),
                    hint_count > 3 ? ", ..." : "");
        ImGui::PopStyleColor();
        ImGui::SameLine();
        if (ImGui::SmallButton("Exclude them")) {
            // Write to the WORKING COPY, not straight to state. The
            // frame ends with PublishInclusionChanges(state,
            // snap.layers), which copies this snapshot's flags over
            // whatever state holds — so writing to state here was
            // undone by the same frame that did it, and the button
            // looked dead.
            for (auto& L : snap.layers) {
                if (!L.included) continue;
                if (!exr_scan::EnvironmentHint(L.display_name).empty()) {
                    L.included = false;
                }
            }
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Untick every light whose name looks like a\n"
                              "world / ambient / HDRI pass. Reversible in\n"
                              "the Staging tab.");
        }
    }

    const float fps = state->project_fps.load();
    ImGui::Text("%.2f fps", fps);
    ImGui::SameLine();
    ImGui::TextDisabled(state->project_fps_user ? "(pinned)"
                                                : "(from the active comp)");
    ImGui::SameLine(0.f, 20.f);
    {
        std::lock_guard<std::mutex> lk(state->mu);
        if (SessionAnimates(*state)) {
            const Chase probe;
            const int loop = ChaseLoopFrames(probe, *state, fps);
            ImGui::Text("Loop: %d frames (%.1f s)", loop,
                        fps > 0.f ? loop / fps : 0.f);
            // A loop shorter than the light count can't give each light
            // even one frame of its own — every light changes every
            // frame and the chase reads as noise. Usually this means a
            // still was picked up as a short sequence (dropping
            // shot_0001.exr finds _0002 and _0003 beside it), so say
            // what to do about it.
            if (lights > 1 && loop > 0 && loop < lights) {
                ImGui::PushStyleColor(ImGuiCol_Text,
                                      ImVec4(1.f, 0.42f, 0.35f, 1.f));
                ImGui::TextWrapped(
                    "This loop is %d frame%s for %d lights — %.2f frames "
                    "each, so every light changes every frame. If these "
                    "are reference stills rather than an animation, untick "
                    "Animation for the source below.",
                    loop, loop == 1 ? "" : "s", lights,
                    (float)loop / (float)lights);
                ImGui::PopStyleColor();
            }
        } else {
            ImGui::TextDisabled("Stills \xE2\x80\x94 no loop; chases sweep "
                                "once");
        }
    }

    DrawGeneratePack(state, snap);
    ImGui::Separator();
    ImGui::Spacing();
}

void DrawSourcesTab(PanelState* state, FrameSnapshot& snap)
{
    DrawQuickStart(state, snap);
    ImGui::TextWrapped("Drag EXR, PNG, movie (.mov/.mp4), or still-image "
                       "files (from Explorer/Finder) onto this panel to add "
                       "sources. Each movie or still becomes one light; a "
                       "multilayer EXR contributes its light layers. To pull "
                       "an item from AE's Project panel, select it and click "
                       "\"Add active project item\" below (import a PNG "
                       "sequence as a sequence in AE first to loop it). "
                       "Switch the Staging tab's focus with the Use buttons.");
    ImGui::Spacing();
    if (ImGui::Button("Add active project item")) {
        // Deferred to the idle hook (needs an AEGP context to read the
        // active Project-panel item). Routes by type once it has a path.
        state->want_add_active_item.store(true);
        std::lock_guard<std::mutex> lk(state->mu);
        state->last_status = "Adding active project item...";
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("Adds the footage items selected in AE's "
                          "Project panel (select several to add them all). "
                          "Stills come in as one light; movies "
                          "and image sequences come in as loop-mode animation "
                          "(read from the item — no checkbox needed).");
    }
    ImGui::Spacing();

    if (snap.scanning) {
        ImGui::TextColored(ImVec4(0.9f, 0.7f, 0.2f, 1.f),
                           "Scanning... %s", snap.last_status.c_str());
    } else if (!snap.last_error.empty()) {
        ImGui::TextColored(ImVec4(0.95f, 0.45f, 0.45f, 1.f),
                           "%s", snap.last_error.c_str());
    }


    // Project settings — the ONE frame rate used by EVERY chase
    // (preview + AE build). Auto-seeded from the active AE comp until
    // pinned here, then the pinned value wins (fixes "stuck at 24
    // while the project is 30"). Not per-chase, not per-source.
    {
        ImGui::Separator();
        float fps = state->project_fps.load();
        const bool pinned = state->project_fps_user.load();
        ImGui::TextUnformatted("Project FPS");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(90.f);
        if (ImGui::InputFloat("##projfps", &fps, 1.0f, 5.0f, "%.3f")) {
            if (fps < 1.f)   fps = 1.f;
            if (fps > 240.f) fps = 240.f;
            state->project_fps.store(fps);
            state->project_fps_user.store(true);
        }
        ImGui::SameLine();
        if (pinned) {
            if (ImGui::SmallButton("Auto")) {
                // Resume auto-tracking the AE comp's fps.
                state->project_fps_user.store(false);
            }
            ImGui::SameLine();
            ImGui::TextDisabled("pinned \xC2\xB7 applies to all chases & builds");
        } else {
            ImGui::TextDisabled("auto from AE comp \xC2\xB7 edit to pin");
        }

        // Preview thumbnail size — bigger = sharper preview but
        // slower compositing. Applies on the next scan (re-add /
        // re-scan a source to regenerate at the new size).
        int tw = state->thumb_max_width;
        ImGui::TextUnformatted("Preview thumb px");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(90.f);
        if (ImGui::InputInt("##thumbpx", &tw)) {
            if (tw < 64)   tw = 64;
            if (tw > 1024) tw = 1024;
            state->thumb_max_width = tw;
        }
        ImGui::SameLine();
        ImGui::TextDisabled("applies on next scan");

        // Rescan every source at once. Useful after a thumb-px change
        // or when EXR files on disk have been re-rendered. Each
        // source's existing scan_frame is preserved; identity
        // (source_id) is reused so binds/tags/chases still resolve.
        // Queue is drained serially at the top of this tab.
        {
            size_t pending_n = 0;
            {
                std::lock_guard<std::mutex> lk(state->mu);
                pending_n = state->pending_rescans.size();
            }
            const bool disabled = snap.scanning || pending_n > 0 ||
                                  snap.source_summaries.empty();
            ImGui::BeginDisabled(disabled);
            if (ImGui::Button("Rescan all")) {
                std::lock_guard<std::mutex> lk(state->mu);
                // Keep queued new adds (id 0: drops / project items).
            state->pending_rescans.erase(std::remove_if(
                state->pending_rescans.begin(), state->pending_rescans.end(),
                [](const PanelState::PendingRescan& q) { return q.id != 0; }),
                state->pending_rescans.end());
                for (const Source& s : state->sources) {
                    if (s.path.empty()) continue;
                    state->pending_rescans.push_back(
                        { s.source_id, s.path, s.scan_frame });
                }
            }
            ImGui::EndDisabled();
            if (pending_n > 0) {
                ImGui::SameLine();
                ImGui::TextDisabled("rescanning %zu source(s)...",
                                    pending_n);
            }
        }

        // Dedupe-by-name toggle. ON = identical display names across
        // sources collapse to one row everywhere (Staging table,
        // autotag, chase generators, AE build). Off = every layer
        // counts as its own light. Re-runs autotag immediately so the
        // tag set reflects the new filter.
        bool dedupe = state->dedupe_by_name;
        if (ImGui::Checkbox("Dedupe layers by name", &dedupe)) {
            state->dedupe_by_name = dedupe;
            AutotagByName(state);
        }
        ImGui::SameLine();
        ImGui::TextDisabled("collapse same-named layers across sources");
    }

    ImGui::Spacing();
    if (snap.source_summaries.empty()) {
        ImGui::Dummy(ImVec2(0.f, 8.f));
        ImGui::TextDisabled("No sources loaded yet. Drop an EXR, PNG, or movie clip anywhere on the panel.");
        return;
    }

    if (ImGui::BeginTable("sources_table", 7,
            ImGuiTableFlags_BordersOuterH | ImGuiTableFlags_BordersV |
            ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn("Active",  ImGuiTableColumnFlags_WidthFixed, 54.f);
        ImGui::TableSetupColumn("File",    ImGuiTableColumnFlags_WidthStretch, 4.f);
        ImGui::TableSetupColumn("Size",    ImGuiTableColumnFlags_WidthFixed, 92.f);
        ImGui::TableSetupColumn("Layers",  ImGuiTableColumnFlags_WidthFixed, 60.f);
        ImGui::TableSetupColumn("Scan frame", ImGuiTableColumnFlags_WidthFixed, 116.f);
        // "Animation", not "Loop": the checkbox says what the source
        // IS, not what the chase does with it.
        ImGui::TableSetupColumn("Animation", ImGuiTableColumnFlags_WidthFixed, 74.f);
        // Wide enough for "Rescan" + "Remove" so the last button
        // doesn't spill past the panel's right edge.
        ImGui::TableSetupColumn("",        ImGuiTableColumnFlags_WidthFixed, 150.f);
        ImGui::TableHeadersRow();

        for (size_t i = 0; i < snap.source_summaries.size(); ++i) {
            const SourceSummary& ss = snap.source_summaries[i];
            ImGui::TableNextRow();
            ImGui::PushID(static_cast<int>(ss.source_id));

            ImGui::TableNextColumn();
            if (ss.is_active) ImGui::TextColored(ImVec4(0.5f, 0.85f, 0.5f, 1.f), "ACTIVE");
            else {
                if (ImGui::SmallButton("Use")) {
                    std::lock_guard<std::mutex> lk(state->mu);
                    state->active_source_index = static_cast<int>(i);
                    // Don't bump scan_generation here — that would
                    // release the renderer's SRVs while other sources'
                    // LayerInfos still reference them. Per-layer
                    // texture_ids stay valid; new source's layers
                    // (texture_id == 0) get fresh SRVs lazily.
                }
            }

            ImGui::TableNextColumn();
            ImGui::TextUnformatted(Basename(ss.path).c_str());
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", ss.path.c_str());

            ImGui::TableNextColumn();
            ImGui::Text("%d x %d", ss.image_width, ss.image_height);

            ImGui::TableNextColumn();
            ImGui::Text("%zu", ss.layer_count);
            if (ss.skipped_count > 0 && ImGui::IsItemHovered()) {
                ImGui::SetTooltip("Plus %zu skipped", ss.skipped_count);
            }

            // Scan-frame picker: re-scan a different frame of the
            // sequence in place. Only one frame is needed for centroid
            // / sort / thumbnails — the chase is the animation layered
            // on top, not the underlying scene motion.
            ImGui::TableNextColumn();
            if (ss.is_movie) {
                // A movie is one self-contained clip; there's no
                // per-frame scan to step (analysis always samples a
                // representative frame). Show the clip length instead.
                ImGui::TextDisabled("movie");
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip("Movie clip — %d frame%s @ project fps",
                                      ss.frame_count,
                                      ss.frame_count == 1 ? "" : "s");
            } else if (ss.frame_count > 1) {
                const bool busy = snap.scanning;
                ImGui::BeginDisabled(busy || ss.scan_frame <= 0);
                if (ImGui::SmallButton("<")) {
                    exr_scan::AddSourcePath(ss.path, state, /*append=*/true,
                                            ss.source_id, ss.scan_frame - 1);
                }
                ImGui::EndDisabled();
                ImGui::SameLine();
                ImGui::Text("%d/%d", ss.scan_frame + 1, ss.frame_count);
                if (ImGui::IsItemHovered() && !ss.scan_path.empty())
                    ImGui::SetTooltip("Scanned: %s", ss.scan_path.c_str());
                ImGui::SameLine();
                ImGui::BeginDisabled(busy ||
                                     ss.scan_frame >= ss.frame_count - 1);
                if (ImGui::SmallButton(">")) {
                    exr_scan::AddSourcePath(ss.path, state, /*append=*/true,
                                            ss.source_id, ss.scan_frame + 1);
                }
                ImGui::EndDisabled();
            } else {
                ImGui::TextDisabled("single");
            }

            // Animation toggle: when on, chases from this source are
            // seamless loops over its duration (footage time-locked,
            // envelope sweeps). Auto-on for sequences; override here.
            ImGui::TableNextColumn();
            {
                bool anim = ss.animation;
                if (ImGui::Checkbox("##anim", &anim)) {
                    std::lock_guard<std::mutex> lk(state->mu);
                    if (Source* s = FindSourceById(*state, ss.source_id))
                        s->animation = anim;
                }
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip(
                        anim ? "Animation: seamless loop over %d frames "
                               "(footage time-locked)"
                             : "Treated as a still (shift-in-time chase)",
                        ss.frame_count);
            }

            ImGui::TableNextColumn();
            ImGui::BeginDisabled(snap.scanning);
            if (ImGui::SmallButton("Rescan")) {
                // In-place re-scan (same source_id) — picks up a new
                // Preview thumb size and bumps scan_generation so the
                // renderer releases the old thumbnail textures (no
                // GPU/memory accumulation on repeated rescans). Routes
                // via AddSourcePath so a movie re-runs AE-render
                // analysis instead of the OpenEXR scanner.
                exr_scan::AddSourcePath(ss.path, state, /*append=*/true,
                                        ss.source_id, ss.scan_frame);
            }
            ImGui::EndDisabled();
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("Re-scan this source (applies a new "
                                  "Preview thumb size; frees old textures).");
            ImGui::SameLine();
            if (ImGui::SmallButton("Remove")) {
                std::lock_guard<std::mutex> lk(state->mu);
                if (i < state->sources.size()) {
                    state->sources.erase(state->sources.begin() + i);
                    if (state->active_source_index >= (int)state->sources.size()) {
                        state->active_source_index = state->sources.empty() ? -1 : 0;
                    }
                    // Removed source's SRVs in the renderer cache
                    // leak until the next scan bumps the generation;
                    // small and rare in practice (few sources per
                    // session), tolerable for now.
                }
            }
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
}

// ===== Staging tab ====================================================

void DrawStagingTab(PanelState* state, FrameSnapshot& snap, float w, float h)
{
    if (snap.layers.empty()) {
        ImGui::Dummy(ImVec2(0.f, 8.f));
        ImGui::TextDisabled("Active source has no layers yet. Add an EXR, PNG, or movie clip in the Sources tab.");
        if (!snap.skipped.empty()) {
            DrawSkippedSection(state, snap.active_source_id, snap.skipped);
        }
        return;
    }
    const int included_now = IncludedCount(snap.layers);
    TickPreview(state, included_now);

    int highlight_full_index = -1;
    if (state->preview_playing && included_now > 0) {
        highlight_full_index = FullIndexOfIncluded(snap.layers,
                                                   state->preview_index);
    }
    const int selected_index = IndexOfHash(snap.layers, state->selected_hash);

    // Status line
    ImGui::Text("Image: %d x %d  •  %d/%zu included  •  %zu binds, %zu tags",
                snap.image_width, snap.image_height,
                included_now, snap.layers.size(),
                snap.binds.size(), snap.tags.size());

    // Filter row
    ImGui::SetNextItemWidth(180.f);
    ImGui::InputTextWithHint("##excludeFilter",
        "substring (e.g. fire)",
        state->exclude_filter, sizeof(state->exclude_filter));
    ImGui::SameLine();
    if (ImGui::Button("Exclude matching")) {
        for (auto& L : snap.layers) {
            if (ContainsCI(L.display_name, state->exclude_filter)) L.included = false;
        }
    }
    ImGui::SameLine();
    if (ImGui::Button("Include matching")) {
        for (auto& L : snap.layers) {
            if (ContainsCI(L.display_name, state->exclude_filter)) L.included = true;
        }
    }
    ImGui::SameLine();
    if (ImGui::Button("All on"))  for (auto& L : snap.layers) L.included = true;
    ImGui::SameLine();
    if (ImGui::Button("All off")) for (auto& L : snap.layers) L.included = false;
    ImGui::SameLine();
    ImGui::Checkbox("Hide unchecked", &state->hide_unchecked);
    // Autotag-by-name now runs automatically when a source finishes
    // scanning (see exr_scan.cpp); no button needed.

    // Sort mode
    static const char* kSortLabels[] = {
        "Centroid (Left to Right)",
        "Centroid (Top to Bottom)",
        "Hotspot (Left to Right)",
        "Hotspot (Top to Bottom)",
        "Brightness (Brightest first)",
        "Radial Sweep (angle around center)",
        "Distance from Center (in to out)",
        "Random",
        "Alphabetical (A \xE2\x86\x92 Z)",
        "Included first",
        "Tag name (A \xE2\x86\x92 Z)",
        "Effective X (override-aware)",
        "Effective Y (override-aware)",
        "Peak pixel (Left to Right)",
        "Peak pixel (Top to Bottom)",
    };
    int sort_choice = static_cast<int>(state->sort_mode);
    ImGui::SetNextItemWidth(260.f);
    bool resort_now = false;
    if (ImGui::Combo("sort by", &sort_choice, kSortLabels,
                     IM_ARRAYSIZE(kSortLabels))) {
        state->sort_mode = static_cast<SortMode>(sort_choice);
        if (state->sort_mode == SortMode::Random) {
            std::random_device rd;
            state->random_seed = rd();
        }
        resort_now = true;
    }
    ImGui::SameLine();
    if (ImGui::Checkbox("reverse", &state->sort_reverse)) resort_now = true;
    if (state->sort_mode == SortMode::Random) {
        ImGui::SameLine();
        if (ImGui::Button("Re-shuffle")) {
            std::random_device rd;
            state->random_seed = rd();
            resort_now = true;
        }
    }
    if (resort_now) {
        std::lock_guard<std::mutex> lk(state->mu);
        // Across every source, not just the active one: a show
        // rendered one clip per light has 138 sources of one layer
        // each, and sorting each of those on its own is a no-op.
        SortAllSources(*state, state->sort_mode, state->sort_reverse,
                       state->random_seed);
    }

    // Preview controls
    const char* play_label = state->preview_playing ? "Pause preview" : "Play preview";
    if (ImGui::Button(play_label)) {
        state->preview_playing = !state->preview_playing;
        state->preview_accum_ms = 0.f;
    }
    ImGui::SameLine();
    if (ImGui::Button("Reset")) {
        state->preview_index = 0;
        state->preview_accum_ms = 0.f;
    }
    ImGui::SameLine();
    ImGui::SetNextItemWidth(140.f);
    ImGui::SliderFloat("ms/light", &state->preview_ms_step,
                       20.f, 2000.f, "%.0f ms",
                       ImGuiSliderFlags_Logarithmic);

    ImGui::Separator();

    // ---- Table + canvas split pane ----
    const float pane_h = std::max(120.f, ImGui::GetContentRegionAvail().y - 40.f);
    const float canvas_w = std::min(360.f, std::max(160.f, w * 0.36f));
    const float table_w  = std::max(200.f,
                            ImGui::GetContentRegionAvail().x - canvas_w - 12.f);

    ImGui::BeginChild("table_pane", ImVec2(table_w, pane_h), false);
    const bool show_source_col = snap.source_summaries.size() > 1;
    TableInteractionResult ti = DrawLayersTable(
        snap.layers, snap.active_source_id, snap.binds, snap.tags,
        snap.position_overrides, state->selected_hashes,
        highlight_full_index, selected_index,
        state->sort_mode, show_source_col, snap.hide_unchecked,
        pane_h - 8.f);
    if (ti.clicked_row >= 0 && ti.clicked_row < (int)snap.layers.size()) {
        const uint32_t clicked_hash = snap.layers[ti.clicked_row].fnv1a_hash;
        const ImGuiIO& io = ImGui::GetIO();
        if (io.KeyShift && state->last_selected_hash != 0) {
            // Range select from last_selected to this hash in the
            // current sorted order. Add (don't replace) so combining
            // Shift with Ctrl keeps prior selection.
            int a_idx = IndexOfHash(snap.layers, state->last_selected_hash);
            int b_idx = ti.clicked_row;
            if (a_idx > b_idx) std::swap(a_idx, b_idx);
            if (a_idx < 0) a_idx = b_idx;  // last_selected no longer present
            if (!io.KeyCtrl) state->selected_hashes.clear();
            for (int k = a_idx; k <= b_idx; ++k) {
                uint32_t h = snap.layers[k].fnv1a_hash;
                bool already = false;
                for (uint32_t e : state->selected_hashes) if (e == h) { already = true; break; }
                if (!already) state->selected_hashes.push_back(h);
            }
            state->selected_hash = clicked_hash;
        } else if (io.KeyCtrl) {
            // Toggle this row in the selection set.
            bool removed = false;
            for (auto it = state->selected_hashes.begin();
                 it != state->selected_hashes.end(); )
            {
                if (*it == clicked_hash) {
                    it = state->selected_hashes.erase(it);
                    removed = true;
                } else ++it;
            }
            if (!removed) state->selected_hashes.push_back(clicked_hash);
            state->selected_hash = clicked_hash;
            state->last_selected_hash = clicked_hash;
        } else {
            // Plain click — single-select.
            state->selected_hashes.clear();
            state->selected_hashes.push_back(clicked_hash);
            state->selected_hash = clicked_hash;
            state->last_selected_hash = clicked_hash;
        }
    }
    // Layer header click → alphabetical sort. Re-click toggles
    // direction.
    if (ti.header_clicked_col == TableCol::Layer) {
        if (state->sort_mode == SortMode::Alphabetical) {
            state->sort_reverse = !state->sort_reverse;
        } else {
            state->sort_mode = SortMode::Alphabetical;
            state->sort_reverse = false;
        }
        std::lock_guard<std::mutex> lk(state->mu);
        // Across every source, not just the active one: a show
        // rendered one clip per light has 138 sources of one layer
        // each, and sorting each of those on its own is a no-op.
        SortAllSources(*state, state->sort_mode, state->sort_reverse,
                       state->random_seed);
    }
    // Column header clicks for On / Tags / X / Y — toggle direction
    // on re-click of the same column, else set new mode.
    auto column_header_click = [&](SortMode m) {
        if (state->sort_mode == m) state->sort_reverse = !state->sort_reverse;
        else { state->sort_mode = m; state->sort_reverse = false; }
        std::lock_guard<std::mutex> lk(state->mu);
        // Across every source, not just the active one: a show
        // rendered one clip per light has 138 sources of one layer
        // each, and sorting each of those on its own is a no-op.
        SortAllSources(*state, state->sort_mode, state->sort_reverse,
                       state->random_seed);
    };
    if (ti.header_clicked_col == TableCol::On)   column_header_click(SortMode::IncludedFirst);
    if (ti.header_clicked_col == TableCol::Tags) column_header_click(SortMode::TagName);
    if (ti.header_clicked_col == TableCol::X)    column_header_click(SortMode::EffectiveX);
    if (ti.header_clicked_col == TableCol::Y)    column_header_click(SortMode::EffectiveY);
    // Apply drag-to-reorder.
    if (ti.drag_from >= 0 && ti.drag_to >= 0 &&
        ti.drag_from < (int)snap.layers.size() &&
        ti.drag_to   < (int)snap.layers.size())
    {
        LayerInfo moved = snap.layers[ti.drag_from];
        snap.layers.erase(snap.layers.begin() + ti.drag_from);
        // After erase, indices >= drag_from shifted by 1
        int target = ti.drag_to;
        if (ti.drag_from < ti.drag_to) target = ti.drag_to - 1;
        if (target < 0) target = 0;
        if (target > (int)snap.layers.size()) target = (int)snap.layers.size();
        snap.layers.insert(snap.layers.begin() + target, std::move(moved));
        std::vector<std::string> order;
        std::vector<uint32_t>    sids;
        order.reserve(snap.layers.size());
        sids.reserve(snap.layers.size());
        for (const auto& L : snap.layers) {
            order.push_back(L.display_name);
            sids.push_back(L.source_id);
        }
        PublishLayerReorder(state, order, sids);
    }

    // ---- Keyboard nav ----
    // Arrows move the focused selection; Ctrl+Up/Down reorder the
    // focused layer. Gated to when this list is focused/hovered and
    // no text widget is capturing keys (the AE-embedded ImGui
    // keyboard path is delicate — see the keyboard-input notes).
    if ((ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) ||
         ImGui::IsWindowHovered(ImGuiHoveredFlags_RootAndChildWindows)) &&
        !ImGui::GetIO().WantTextInput && !snap.layers.empty())
    {
        const int n = static_cast<int>(snap.layers.size());
        const int cur = selected_index;            // -1 = nothing
        const bool ctrl = ImGui::GetIO().KeyCtrl;
        const bool up   = ImGui::IsKeyPressed(ImGuiKey_UpArrow);
        const bool down = ImGui::IsKeyPressed(ImGuiKey_DownArrow);
        if (ctrl && (up || down) && cur >= 0) {
            const int tgt = cur + (down ? 1 : -1);
            if (tgt >= 0 && tgt < n) {
                std::swap(snap.layers[cur], snap.layers[tgt]);
                std::vector<std::string> order;
                std::vector<uint32_t>    sids;
                order.reserve(n);
                sids.reserve(n);
                for (const auto& L : snap.layers) {
                    order.push_back(L.display_name);
                    sids.push_back(L.source_id);
                }
                PublishLayerReorder(state, order, sids);
                state->selected_hash = snap.layers[tgt].fnv1a_hash;
            }
        } else if (!ctrl && (up || down)) {
            int tgt;
            if (cur < 0) tgt = down ? 0 : n - 1;
            else {
                tgt = cur + (down ? 1 : -1);
                if (tgt < 0) tgt = 0;
                else if (tgt >= n) tgt = n - 1;
            }
            const uint32_t hh = snap.layers[tgt].fnv1a_hash;
            state->selected_hash      = hh;
            state->last_selected_hash = hh;
            state->selected_hashes.clear();
            state->selected_hashes.push_back(hh);
        }
    }
    ImGui::EndChild();

    ImGui::SameLine();

    ImGui::BeginChild("canvas_pane", ImVec2(canvas_w, pane_h), false);
    // Preview layer pick. Priority:
    //   0. Currently-being-dragged layer (so the user sees what
    //      they're moving in image-space while dragging the dot)
    //   1. Playback-highlighted layer
    //   2. User selection
    //   3. First included
    int preview_layer = -1;
    if (state->drag_layer_hash != 0) {
        for (int i = 0; i < (int)snap.layers.size(); ++i) {
            if (snap.layers[i].fnv1a_hash == state->drag_layer_hash) {
                preview_layer = i; break;
            }
        }
    }
    if (preview_layer < 0) preview_layer = highlight_full_index;
    if (preview_layer < 0 && selected_index >= 0) preview_layer = selected_index;
    if (preview_layer < 0) {
        for (int i = 0; i < (int)snap.layers.size(); ++i) {
            if (snap.layers[i].included) { preview_layer = i; break; }
        }
        if (preview_layer < 0 && !snap.layers.empty()) preview_layer = 0;
    }

    if (preview_layer >= 0 && preview_layer < (int)snap.layers.size()) {
        const LayerInfo& L = snap.layers[preview_layer];
        ImGui::TextDisabled("preview: %s", L.display_name.c_str());
        const float pane_w = ImGui::GetContentRegionAvail().x;
        if (L.texture_id != 0 && L.thumb_w > 0 && L.thumb_h > 0) {
            const float aspect = float(L.thumb_h) / float(L.thumb_w);
            float tw = pane_w;
            float th = tw * aspect;
            const float max_h = pane_h * 0.55f;
            if (th > max_h) { th = max_h; tw = th / aspect; }
            const ImVec2 img_p_min = ImGui::GetCursorScreenPos();
            ImGui::Image((ImTextureID)L.texture_id, ImVec2(tw, th));
            // Mirror the drag cursor onto the thumbnail so the user
            // sees where they're placing the override in image space.
            if (state->drag_layer_hash == L.fnv1a_hash &&
                state->drag_layer_source_id == L.source_id)
            {
                const float gx = img_p_min.x + state->drag_cursor_x * tw;
                const float gy = img_p_min.y + state->drag_cursor_y * th;
                ImDrawList* dl = ImGui::GetWindowDrawList();
                dl->AddCircleFilled(ImVec2(gx, gy), 7.f,
                                    IM_COL32(255, 240, 160, 110));
                dl->AddCircle(ImVec2(gx, gy), 7.f,
                              IM_COL32(255, 240, 160, 255), 0, 2.f);
                // Crosshair for precision.
                dl->AddLine(ImVec2(gx - 12.f, gy), ImVec2(gx - 4.f, gy),
                            IM_COL32(255, 240, 160, 200), 1.f);
                dl->AddLine(ImVec2(gx + 4.f, gy), ImVec2(gx + 12.f, gy),
                            IM_COL32(255, 240, 160, 200), 1.f);
                dl->AddLine(ImVec2(gx, gy - 12.f), ImVec2(gx, gy - 4.f),
                            IM_COL32(255, 240, 160, 200), 1.f);
                dl->AddLine(ImVec2(gx, gy + 4.f), ImVec2(gx, gy + 12.f),
                            IM_COL32(255, 240, 160, 200), 1.f);
            }
        } else {
            ImGui::Dummy(ImVec2(pane_w, 40.f));
            ImGui::TextDisabled("(thumbnail not ready)");
        }
    } else {
        ImGui::TextDisabled("preview: (no layers)");
    }
    ImGui::Separator();
    ImGui::TextDisabled("Centroid map  (yellow = included)");
    DrawCentroidCanvas(snap.layers, snap.active_source_id,
                       snap.position_overrides,
                       snap.image_width, snap.image_height,
                       highlight_full_index, selected_index,
                       state->sort_mode,
                       std::max(80.f, ImGui::GetContentRegionAvail().y - 8.f),
                       state);  // interactive: click-select + drag-to-override
    ImGui::EndChild();

    DrawSkippedSection(state, snap.active_source_id, snap.skipped);

    // ---- Context menu actions (bind, tag, override) ----
    // We track the right-clicked row and re-open the popup as a stable
    // window so multi-step menu items don't dismiss it prematurely.
    // If the right-click landed on a row that ISN'T currently in the
    // multi-select set, treat the right-click as a single-select on
    // that row (so the user sees the menu acting on the row they
    // clicked, not on a stale selection).
    if (ti.open_context_menu && ti.context_menu_row >= 0) {
        const uint32_t ctx_hash = snap.layers[ti.context_menu_row].fnv1a_hash;
        bool in_sel = false;
        for (uint32_t h : state->selected_hashes) {
            if (h == ctx_hash) { in_sel = true; break; }
        }
        if (!in_sel) {
            state->selected_hashes.clear();
            state->selected_hashes.push_back(ctx_hash);
            state->last_selected_hash = ctx_hash;
        }
        state->selected_hash = ctx_hash;
        ImGui::OpenPopup("row_actions");
    }
    if (ImGui::BeginPopup("row_actions")) {
        // Collect the active selection as a set of LayerRefs.
        // selected_hashes is still a raw uint32_t set (deferred
        // refactor — see project_multi_source_unification.md), so
        // resolve each hash to its owning source_id by scanning the
        // unified snapshot. If a hash matches layers in multiple
        // sources we add a ref for EACH — keeps bulk actions
        // hitting every visible row with that hash.
        std::vector<LayerRef> sel_refs;
        for (uint32_t h : state->selected_hashes) {
            bool any = false;
            for (const LayerInfo& L : snap.layers) {
                if (L.fnv1a_hash == h) {
                    sel_refs.push_back(LayerRef{ L.source_id, h });
                    any = true;
                }
            }
            // Fallback when the hash isn't visible in the unified
            // snapshot (concurrent rescan / hidden source) — keep
            // the legacy behavior of stamping the active source so
            // we don't silently drop the operation.
            if (!any) {
                sel_refs.push_back(
                    LayerRef{ snap.active_source_id, h });
            }
        }
        // Expand any bound member to include all its bind siblings —
        // tag / bind / override operations act on the whole bind.
        auto expand_to_bind_members = [&](std::vector<LayerRef>& v) {
            std::vector<LayerRef> out;
            std::unordered_set<uint64_t> seen;
            for (const auto& r : v) {
                if (const Bind* b = BindOfLayer(*state, r)) {
                    for (const auto& m : b->members) {
                        uint64_t key = (uint64_t(m.source_id) << 32) | m.fnv1a_hash;
                        if (seen.insert(key).second) out.push_back(m);
                    }
                } else {
                    uint64_t key = (uint64_t(r.source_id) << 32) | r.fnv1a_hash;
                    if (seen.insert(key).second) out.push_back(r);
                }
            }
            v = std::move(out);
        };

        const int N = static_cast<int>(sel_refs.size());
        if (N > 0) {
            // Header — show selection size + focus name.
            const LayerInfo* focus_L = nullptr;
            for (const auto& Li : snap.layers) {
                if (Li.fnv1a_hash == state->selected_hash) { focus_L = &Li; break; }
            }
            if (N == 1 && focus_L) {
                ImGui::TextDisabled("%s", focus_L->display_name.c_str());
            } else {
                ImGui::TextDisabled("%d rows selected", N);
            }
            ImGui::Separator();

            // ---- Bind submenu ----
            if (ImGui::BeginMenu("Bind...")) {
                ImGui::BeginDisabled(N < 2);
                if (ImGui::MenuItem("Bind selected together (new bind)")) {
                    std::lock_guard<std::mutex> lk(state->mu);
                    // De-duplicate and avoid making a bind that
                    // overlaps existing bind members; if any selected
                    // ref is already in a bind, pull its bind siblings
                    // out and absorb them into the new bind.
                    std::vector<LayerRef> all = sel_refs;
                    expand_to_bind_members(all);
                    // Remove members from any existing binds first.
                    for (auto& bex : state->binds) {
                        for (auto it = bex.members.begin(); it != bex.members.end(); ) {
                            bool drop = false;
                            for (const auto& nm : all) if (nm == *it) { drop = true; break; }
                            if (drop) it = bex.members.erase(it); else ++it;
                        }
                    }
                    // Discard now-empty binds.
                    for (auto it = state->binds.begin(); it != state->binds.end(); ) {
                        if (it->members.empty()) it = state->binds.erase(it); else ++it;
                    }
                    Bind nb;
                    nb.bind_id = state->next_bind_id++;
                    nb.name    = "Bind " + std::to_string(state->binds.size() + 1);
                    nb.color   = ColorForId(nb.bind_id);
                    nb.members = std::move(all);
                    state->binds.push_back(std::move(nb));
                }
                ImGui::EndDisabled();
                // Unbind: if any selected row belongs to a bind, allow
                // pulling those layers back out. If all selected rows
                // belong to the same single bind, this dissolves that
                // bind cleanly.
                bool any_bound = false;
                for (const auto& r : sel_refs) {
                    if (BindOfLayer(*state, r)) { any_bound = true; break; }
                }
                ImGui::BeginDisabled(!any_bound);
                if (ImGui::MenuItem("Unbind selected")) {
                    std::lock_guard<std::mutex> lk(state->mu);
                    for (auto& b : state->binds) {
                        for (auto it = b.members.begin(); it != b.members.end(); ) {
                            bool drop = false;
                            for (const auto& r : sel_refs) if (*it == r) { drop = true; break; }
                            if (drop) it = b.members.erase(it); else ++it;
                        }
                    }
                    for (auto it = state->binds.begin(); it != state->binds.end(); ) {
                        if (it->members.empty()) it = state->binds.erase(it); else ++it;
                    }
                }
                ImGui::EndDisabled();
                ImGui::EndMenu();
            }

            // ---- Tag submenu ----
            if (ImGui::BeginMenu("Tag...")) {
                static char new_tag_buf[64] = {};
                ImGui::InputTextWithHint("##newtag", "new tag name",
                                         new_tag_buf, sizeof(new_tag_buf));
                ImGui::SameLine();
                if (ImGui::Button("Create + assign")) {
                    if (new_tag_buf[0]) {
                        std::vector<LayerRef> all = sel_refs;
                        expand_to_bind_members(all);
                        Tag t;
                        t.tag_id = state->next_tag_id++;
                        t.name   = new_tag_buf;
                        t.color  = ColorForId(t.tag_id);
                        t.members = std::move(all);
                        std::lock_guard<std::mutex> lk(state->mu);
                        state->tags.push_back(std::move(t));
                        new_tag_buf[0] = 0;
                    }
                }
                ImGui::Separator();
                for (auto& t : state->tags) {
                    // Tristate: tag applies to all / some / none of the
                    // current selection (expanded to bind members).
                    std::vector<LayerRef> all = sel_refs;
                    expand_to_bind_members(all);
                    int in_count = 0;
                    for (const auto& r : all) {
                        for (const auto& m : t.members) {
                            if (m == r) { ++in_count; break; }
                        }
                    }
                    const char* mark = (in_count == (int)all.size())
                        ? "[\xE2\x9C\x93]"
                        : (in_count > 0 ? "[~]" : "[ ]");
                    char label[160];
                    std::snprintf(label, sizeof(label), "%s %s",
                                  mark, t.name.c_str());
                    if (ImGui::MenuItem(label)) {
                        std::lock_guard<std::mutex> lk(state->mu);
                        const bool all_in = (in_count == (int)all.size());
                        if (all_in) {
                            // Remove all selection from tag.
                            for (auto it = t.members.begin(); it != t.members.end(); ) {
                                bool drop = false;
                                for (const auto& r : all) if (*it == r) { drop = true; break; }
                                if (drop) it = t.members.erase(it); else ++it;
                            }
                        } else {
                            for (const auto& r : all) {
                                bool already = false;
                                for (const auto& m : t.members) if (m == r) { already = true; break; }
                                if (!already) t.members.push_back(r);
                            }
                        }
                    }
                }
                ImGui::EndMenu();
            }

            // ---- "Use this source for [name]" — per-name dedupe
            //      winner override. Visible whenever this display
            //      name appears in 2+ loaded sources, regardless of
            //      the dedupe-by-name toggle (so the user can
            //      author the preference before flipping dedupe on).
            //      Single-row only. Persisted in
            //      state.preferred_source_per_name. ----
            if (N == 1 && focus_L) {
                // Collect every source_id that has a layer with
                // this display name. (Done under lock so we get a
                // consistent snapshot of state->sources.)
                std::vector<std::pair<uint32_t, std::string>> candidates;
                std::string name = focus_L->display_name;
                {
                    std::lock_guard<std::mutex> lk(state->mu);
                    for (const Source& src : state->sources) {
                        for (const LayerInfo& Ls : src.layers) {
                            if (Ls.display_name == name) {
                                // Path tail for the menu label.
                                size_t p = src.path.find_last_of("/\\");
                                std::string tail = (p == std::string::npos)
                                    ? src.path : src.path.substr(p + 1);
                                candidates.emplace_back(src.source_id,
                                                        std::move(tail));
                                break;
                            }
                        }
                    }
                }
                if (candidates.size() >= 2) {
                    if (ImGui::BeginMenu("Use this source for this name...")) {
                        uint32_t current = 0;
                        {
                            std::lock_guard<std::mutex> lk(state->mu);
                            auto it = state->preferred_source_per_name.find(name);
                            if (it != state->preferred_source_per_name.end())
                                current = it->second;
                        }
                        for (const auto& kv : candidates) {
                            char buf[256];
                            std::snprintf(buf, sizeof(buf), "%s %s  (src #%u)",
                                kv.first == current ? "\xE2\x97\x8F" : "  ",
                                kv.second.c_str(), kv.first);
                            if (ImGui::MenuItem(buf)) {
                                std::lock_guard<std::mutex> lk(state->mu);
                                state->preferred_source_per_name[name] = kv.first;
                            }
                        }
                        ImGui::Separator();
                        if (ImGui::MenuItem("Auto (highest total)")) {
                            std::lock_guard<std::mutex> lk(state->mu);
                            state->preferred_source_per_name.erase(name);
                        }
                        ImGui::EndMenu();
                    }
                }
            }

            // ---- Position override (single-row only) ----
            if (N == 1 && focus_L) {
                // focus_L's source_id is set by the unified snapshot;
                // build the ref from it (not from active_source_id).
                LayerRef ref{ focus_L->source_id, focus_L->fnv1a_hash };
                if (ImGui::BeginMenu("Position override...")) {
                    PositionOverride* found = nullptr;
                    for (auto& po : state->position_overrides) {
                        if (po.layer == ref) { found = &po; break; }
                    }
                    float cx = found ? found->cx : LayerDisplayX(*focus_L, state->sort_mode);
                    float cy = found ? found->cy : LayerDisplayY(*focus_L, state->sort_mode);
                    float cz = found ? found->cz : 0.f;
                    bool changed = false;
                    ImGui::SetNextItemWidth(120.f);
                    if (ImGui::SliderFloat("X##ox", &cx, 0.f, 1.f, "%.3f")) changed = true;
                    ImGui::SetNextItemWidth(120.f);
                    if (ImGui::SliderFloat("Y##oy", &cy, 0.f, 1.f, "%.3f")) changed = true;
                    ImGui::SetNextItemWidth(120.f);
                    if (ImGui::SliderFloat("Z##oz", &cz, -1.f, 1.f, "%.3f")) changed = true;
                    if (changed) {
                        std::lock_guard<std::mutex> lk(state->mu);
                        if (!found) {
                            state->position_overrides.push_back(
                                PositionOverride{ ref, cx, cy, cz });
                        } else {
                            found->cx = cx; found->cy = cy; found->cz = cz;
                        }
                    }
                    if (found && ImGui::MenuItem("Clear override")) {
                        std::lock_guard<std::mutex> lk(state->mu);
                        for (auto it = state->position_overrides.begin();
                             it != state->position_overrides.end(); )
                        {
                            if (it->layer == ref) it = state->position_overrides.erase(it);
                            else ++it;
                        }
                    }
                    ImGui::EndMenu();
                }
            }
        }
        ImGui::EndPopup();
    }
}

// Reset-to-default on the just-drawn item. Triggers on middle-click,
// right-click, OR double-click — tablet users (no middle button) and
// AE "right-click param → reset" muscle memory both work. Sliders
// have no default right-click/double-click behavior so there's no
// conflict (this is used on sliders, not table rows). Use right
// after a slider / drag / input:
//   ImGui::SliderFloat(...); if (MiddleClickReset(value, default)) changed = true;
template <typename T>
bool MiddleClickReset(T& value, T default_value)
{
    if (ImGui::IsItemHovered() &&
        (ImGui::IsMouseClicked(ImGuiMouseButton_Middle) ||
         ImGui::IsMouseClicked(ImGuiMouseButton_Right)  ||
         ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)))
    {
        value = default_value;
        return true;
    }
    return false;
}

// Left-labeled integer "frames" slider with -/+ steppers.
//  - drag the slider to scrub
//  - type a value: Ctrl+click (ImGui built-in) OR double-click —
//    either swaps in a focused, select-all input field; Enter or
//    click-away commits
//  - -/+ nudge by one
//  - right-click or middle-click resets to `def`
// Label is drawn on the LEFT (ImGui's default is right). `value`
// stays float (loop-mode derives a fractional step). No ImGui::
// InputInt steppers — its arrow auto-repeat / step_fast caused the
// wild multi-step jumps; the typed field uses step 0 (no arrows).
inline bool FrameSlider(const char* label, float& value,
                        int lo, int hi, int def)
{
    if (hi < lo) hi = lo;
    int v = static_cast<int>(std::lround(value));
    if (v < lo) v = lo; else if (v > hi) v = hi;
    bool changed = false;
    ImGui::PushID(label);
    ImGui::TextUnformatted(label);
    ImGui::SameLine();
    if (ImGui::SmallButton("-") && v > lo) { --v; changed = true; }
    ImGui::SameLine();

    ImGuiStorage* st = ImGui::GetStateStorage();
    const ImGuiID kEdit  = ImGui::GetID("##edit");
    const ImGuiID kFocus = ImGui::GetID("##focus");
    const bool editing = st->GetBool(kEdit, false);

    ImGui::SetNextItemWidth(140.f);
    if (editing) {
        if (st->GetBool(kFocus, false)) {
            ImGui::SetKeyboardFocusHere();
            st->SetBool(kFocus, false);
        }
        int iv = v;
        const bool entered = ImGui::InputInt(
            "##typ", &iv, 0, 0,
            ImGuiInputTextFlags_EnterReturnsTrue |
            ImGuiInputTextFlags_AutoSelectAll);
        // Enter, Tab, Esc or click-away ends edit mode; commit the
        // typed value.
        if (entered || ImGui::IsItemDeactivated()) {
            v = iv; changed = true;
            st->SetBool(kEdit, false);
        }
    } else {
        if (ImGui::SliderInt("##sld", &v, lo, hi)) changed = true;
        if (ImGui::IsItemHovered()) {
            if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
                st->SetBool(kEdit, true);    // double-click -> type
                st->SetBool(kFocus, true);
            } else if (ImGui::IsMouseClicked(ImGuiMouseButton_Right) ||
                       ImGui::IsMouseClicked(ImGuiMouseButton_Middle)) {
                v = def; changed = true;     // reset to default
            }
        }
    }

    ImGui::SameLine();
    if (ImGui::SmallButton("+") && v < hi) { ++v; changed = true; }
    ImGui::PopID();
    if (changed) {
        if (v < lo) v = lo; else if (v > hi) v = hi;
        value = static_cast<float>(v);
    }
    return changed;
}

// FrameSlider's interaction in a compact form, for the Review cells:
// no label of its own (the format string carries the meaning, e.g.
// "next after 10 f"), and it fits a given total width. Same three ways
// in as everywhere else — drag it, step it with -/+, or double-click to
// type an exact number. Right-click resets to `def`.
//
// `step` is what one press of -/+ moves; `fmt` is the slider's own
// display format, while typing always shows a plain number so the unit
// words don't have to be retyped.
inline bool CellSlider(const char* id, float& value, float lo, float hi,
                       const char* fmt, float step, float def,
                       float total_w)
{
    if (hi < lo) hi = lo;
    float v = value;
    if (v < lo) v = lo; else if (v > hi) v = hi;
    bool changed = false;

    ImGui::PushID(id);
    const ImGuiStyle& sty = ImGui::GetStyle();
    const float btn_w = ImGui::CalcTextSize("-").x + sty.FramePadding.x * 2.f;
    float sld_w = total_w - 2.f * (btn_w + sty.ItemSpacing.x);
    if (sld_w < 40.f) sld_w = 40.f;

    if (ImGui::SmallButton("-")) {
        v -= step;
        changed = true;
    }
    ImGui::SameLine();

    ImGuiStorage* st = ImGui::GetStateStorage();
    const ImGuiID kEdit  = ImGui::GetID("##edit");
    const ImGuiID kFocus = ImGui::GetID("##focus");
    const bool editing = st->GetBool(kEdit, false);

    ImGui::SetNextItemWidth(sld_w);
    if (editing) {
        if (st->GetBool(kFocus, false)) {
            ImGui::SetKeyboardFocusHere();
            st->SetBool(kFocus, false);
        }
        float fv = v;
        const bool entered = ImGui::InputFloat(
            "##typ", &fv, 0.f, 0.f, "%.2f",
            ImGuiInputTextFlags_EnterReturnsTrue |
            ImGuiInputTextFlags_AutoSelectAll);
        if (entered || ImGui::IsItemDeactivated()) {
            v = fv; changed = true;
            st->SetBool(kEdit, false);
        }
    } else {
        if (ImGui::SliderFloat("##sld", &v, lo, hi, fmt)) changed = true;
        if (ImGui::IsItemHovered()) {
            if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
                st->SetBool(kEdit, true);
                st->SetBool(kFocus, true);
            } else if (ImGui::IsMouseClicked(ImGuiMouseButton_Right) ||
                       ImGui::IsMouseClicked(ImGuiMouseButton_Middle)) {
                v = def; changed = true;
            }
        }
    }

    ImGui::SameLine();
    if (ImGui::SmallButton("+")) {
        v += step;
        changed = true;
    }
    ImGui::PopID();

    if (changed) {
        if (v < lo) v = lo; else if (v > hi) v = hi;
        value = v;
    }
    return changed;
}

// Same widget for an int& (loop multiple / clumps / etc.).
inline bool IntSlider(const char* label, int& value,
                      int lo, int hi, int def)
{
    float f = static_cast<float>(value);
    if (FrameSlider(label, f, lo, hi, def)) {
        value = static_cast<int>(f);
        return true;
    }
    return false;
}







// ===== Chase tab + wizard =============================================


// The hit curve picker: Noah's four Light Hit presets and nothing
// else. The curve is never edited by hand — a duration lowered under
// the preset's attack left no fall and the light snapped off. Timing
// is WHEN lights fire (step / clip / cycles), not this.
bool HitPresetCombo(const char* label, ChaseTiming& t)
{
    int hit = NearestHitPreset(t);
    const char* names[kHitPresetCount];
    for (int i = 0; i < kHitPresetCount; ++i) names[i] = kHitPresets[i].name;
    ImGui::TextUnformatted(label);
    ImGui::SameLine();
    ImGui::SetNextItemWidth(110.f);
    ImGui::PushID(label);
    const bool changed = ImGui::Combo("##hitpreset", &hit, names,
                                      kHitPresetCount);
    ImGui::PopID();
    if (changed) ApplyHitPreset(t, hit);
    return changed;
}

void DrawWizardForChaseTab(PanelState* state, FrameSnapshot& snap, int chase_index)
{
    if (chase_index < 0 || chase_index >= (int)snap.chases.size()) return;
    Chase& cs = snap.chases[chase_index];

    ImGui::TextWrapped("Create a new chase. Pick a template, optional "
                       "tag filter, and the starting timing — you can "
                       "tweak everything afterward.");
    ImGui::Spacing();

    ImGui::SetNextItemWidth(220.f);
    ImGui::Combo("Template", &state->wizard_template_index,
                 kChaseTemplateNames, IM_ARRAYSIZE(kChaseTemplateNames));

    // Tag filter — multi-select. Empty selection = no filter (all
    // staged layers, including untagged). All / None reset buttons.
    auto wiz_has_tag = [&](uint32_t id) {
        for (uint32_t x : state->wizard_tag_filter) if (x == id) return true;
        return false;
    };
    ImGui::Text("Tag filter");
    ImGui::SameLine();
    ImGui::TextDisabled(state->wizard_tag_filter.empty()
        ? "(all layers — no filter)"
        : "(%d selected)", (int)state->wizard_tag_filter.size());
    ImGui::SameLine();
    if (ImGui::SmallButton("All")) {
        state->wizard_tag_filter.clear();
        for (const auto& t : snap.tags) {
            state->wizard_tag_filter.push_back(t.tag_id);
        }
    }
    ImGui::SameLine();
    if (ImGui::SmallButton("None")) state->wizard_tag_filter.clear();
    // Single column by default, sized to its CONTENT so the timing
    // sliders + Create button sit right below the list (not floated
    // far down). Only split into columns if one tall column would
    // overflow the cap.
    const int   cm_ntags = static_cast<int>(snap.tags.size());
    const float cm_rowH  = ImGui::GetFrameHeightWithSpacing();
    const float cm_capH  = std::max(120.f,
                               ImGui::GetContentRegionAvail().y - 120.f);
    const float cm_oneColH = std::max(1, cm_ntags) * cm_rowH + 8.f;
    int cm_tag_cols = 1;
    if (cm_oneColH > cm_capH)
        cm_tag_cols = std::min(4,
            static_cast<int>(std::ceil(cm_oneColH / cm_capH)));
    const int   cm_perCol = (cm_ntags + cm_tag_cols - 1) /
                            (cm_tag_cols < 1 ? 1 : cm_tag_cols);
    const float cm_taglist_w = ImGui::GetContentRegionAvail().x;
    const float cm_taglist_h = std::min(cm_capH,
        std::max(cm_rowH + 8.f, cm_perCol * cm_rowH + 8.f));
    ImGui::BeginChild("wizard_tag_list",
                      ImVec2(cm_taglist_w, cm_taglist_h), true);
    if (snap.tags.empty()) {
        ImGui::TextDisabled("(no tags — load a source / auto-tag)");
    }
    if (!snap.tags.empty() && cm_tag_cols > 1)
        ImGui::Columns(cm_tag_cols, nullptr, false);
    for (const auto& t : snap.tags) {
        bool sel = wiz_has_tag(t.tag_id);
        ImGui::PushID((int)t.tag_id);
        if (ImGui::Checkbox(t.name.c_str(), &sel)) {
            if (sel) {
                if (!wiz_has_tag(t.tag_id)) {
                    state->wizard_tag_filter.push_back(t.tag_id);
                }
            } else {
                for (auto it = state->wizard_tag_filter.begin();
                     it != state->wizard_tag_filter.end(); ++it) {
                    if (*it == t.tag_id) {
                        state->wizard_tag_filter.erase(it);
                        break;
                    }
                }
            }
        }
        ImGui::PopID();
        if (cm_tag_cols > 1) ImGui::NextColumn();
    }
    if (!snap.tags.empty() && cm_tag_cols > 1) ImGui::Columns(1);
    ImGui::EndChild();

    ImGui::SetNextItemWidth(220.f);
    {
        ChaseTiming wt;
        wt.duration = state->wizard_hit_duration;
        if (HitPresetCombo("Hit", wt)) state->wizard_hit_duration = wt.duration;
    }
    ImGui::SetNextItemWidth(220.f);
    FrameSlider("Step duration", state->wizard_step_duration, 1, 120, 4);

    ImGui::Spacing();
    if (ImGui::Button("Create chase", ImVec2(160.f, 0.f))) {
        // Mutate the real chase under lock.
        std::lock_guard<std::mutex> lk(state->mu);
        if (chase_index < (int)state->chases.size()) {
            Chase& real = state->chases[chase_index];
            // Smart naming: "<tag> — <template>" if a tag filter is
            // set, else just "<template>". The em-dash separates the
            // two without colliding with characters that aren't
            // filesystem-safe (the comp builder slugs `/`, `\`, etc.).
            std::string tmpl = kChaseTemplateNames[state->wizard_template_index];
            std::string base = tmpl;
            const auto& wtf = state->wizard_tag_filter;
            if (wtf.size() == 1) {
                for (const auto& t : state->tags) {
                    if (t.tag_id == wtf[0]) {
                        base = t.name + " \xE2\x80\x94 " + tmpl;
                        break;
                    }
                }
            } else if (wtf.size() > 1) {
                base = std::to_string(wtf.size()) + " tags \xE2\x80\x94 " + tmpl;
            }
            real.name = base;
            // Append " 2", " 3" if a chase already exists with this
            // exact name (e.g. user creates two "Fire — Left to Right").
            int dup = 0;
            for (const auto& other : state->chases) {
                if (&other != &real && other.name == real.name) ++dup;
            }
            if (dup > 0) real.name += " " + std::to_string(dup + 1);

            real.tag_filter = state->wizard_tag_filter;
            ApplyTemplateToChase(real, state->wizard_template_index);
            real.timing = state->default_timing;
            {
                ChaseTiming wt;
                wt.duration = state->wizard_hit_duration;
                ApplyHitPreset(real.timing, NearestHitPreset(wt));
            }
            real.timing.step_duration = state->wizard_step_duration;
            ApplyHitPreset(state->default_timing,
                           NearestHitPreset(real.timing));
            state->default_timing.step_duration = state->wizard_step_duration;

            RegenerateChaseStages(real, *state, real.desired_stage_count);
            state->chase_in_wizard = false;
        }
    }
    ImGui::SameLine();
    if (ImGui::Button("Cancel")) {
        std::lock_guard<std::mutex> lk(state->mu);
        // Delete the just-created chase.
        if (chase_index >= 0 && chase_index < (int)state->chases.size()) {
            state->chases.erase(state->chases.begin() + chase_index);
            state->active_chase_index = -1;
            state->active_tab = PanelTab::Staging;
            state->chase_in_wizard = false;
        }
    }
}

void DrawChaseEditor(PanelState* state, FrameSnapshot& snap, int chase_index,
                     float panel_w, float panel_h)
{
    if (chase_index < 0 || chase_index >= (int)snap.chases.size()) return;
    (void)panel_h;

    // ---- Always refresh stages from current config + staged set ----
    // Cheap (one sort + one grouping pass over the staged layers) and
    // keeps the chase reactive: change a tag in Staging, change sort
    // here, toggle inclusion — stages and composite stay in sync
    // without a manual "Regenerate" click.
    {
        std::lock_guard<std::mutex> lk(state->mu);
        if (chase_index < (int)state->chases.size()) {
            Chase& real = state->chases[chase_index];
            RegenerateChaseStages(real, *state, real.desired_stage_count);
            if (chase_index < (int)snap.chases.size()) {
                snap.chases[chase_index].stages = real.stages;
                snap.chases[chase_index].desired_stage_count = real.desired_stage_count;
            }
        }
    }
    Chase& cs = snap.chases[chase_index];

    // ---- Header row: name + delete (with confirm) ----
    char name_buf[128];
    std::snprintf(name_buf, sizeof(name_buf), "%s", cs.name.c_str());
    ImGui::SetNextItemWidth(260.f);
    if (ImGui::InputText("Name", name_buf, sizeof(name_buf))) {
        std::lock_guard<std::mutex> lk(state->mu);
        if (chase_index < (int)state->chases.size()) {
            state->chases[chase_index].name = name_buf;
        }
    }
    ImGui::SameLine();
    if (ImGui::Button("Build in AE")) {
        state->export_pending_index = chase_index;
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip(
            "Create an AE comp for this chase inside a 'ChaseMaker'\n"
            "folder at the project root (versioned _v02/_v03 if one\n"
            "already exists). One AE layer\n"
            "per stage member, with EXRDemux applied + hash params set\n"
            "to target the right EXR layer. Single AE undo step.\n"
            "\nKeyframes (Opacity + Exposure-Gamma envelopes) land in\n"
            "a follow-up pass; for now the layers are static.");
    }
    // Chase deletion lives on the tab's close (X) button now — see
    // the confirm modal driven by chase_pending_close_index after the
    // tab bar. (The old redundant "Delete chase..." button was
    // removed.)

    // ---- Manual-arrangement banner ----
    // When the user has hand-edited the stage list, the sort + stage
    // controls no longer drive it; surface that and offer a one-click
    // way back to auto.
    if (cs.manual_stages) {
        ImGui::TextColored(ImVec4(0.95f, 0.75f, 0.30f, 1.f),
            "Manual arrangement \xE2\x80\x94 sort/stage controls disabled.");
        ImGui::SameLine();
        if (ImGui::Button("Reset to auto")) {
            std::lock_guard<std::mutex> lk(state->mu);
            if (chase_index < (int)state->chases.size()) {
                state->chases[chase_index].manual_stages = false;
            }
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Discard the manual stage edits and rebuild\n"
                              "stages from the sort + stage settings.");
        }
    }

    // ---- Sort + stage grouping ----
    static const char* kSortLabels[] = {
        "Centroid X", "Centroid Y", "Hotspot X", "Hotspot Y",
        "Brightness", "Radial Sweep", "Distance from Center", "Random",
        "Alphabetical", "Included first", "Tag", "Effective X", "Effective Y",
    };
    ImGui::BeginDisabled(cs.manual_stages);
    int sort_choice = static_cast<int>(cs.sort_mode);
    bool sort_changed = false;
    ImGui::SetNextItemWidth(180.f);
    if (ImGui::Combo("Sort", &sort_choice, kSortLabels, IM_ARRAYSIZE(kSortLabels))) {
        sort_changed = true;
    }
    ImGui::SameLine();
    bool rev = cs.sort_reverse;
    if (ImGui::Checkbox("reverse", &rev)) sort_changed = true;
    ImGui::SameLine();
    // Stages slider max = number of LOGICAL lights (binds count as
    // one). Iterate current stages, treating each bind as one entry
    // regardless of member count.
    int total_eligible = 0;
    {
        std::unordered_set<uint32_t> binds_seen;
        for (const auto& stage : cs.stages) {
            for (const auto& m : stage.members) {
                const Bind* b = BindOfLayer(*state, m);
                if (b) {
                    if (binds_seen.insert(b->bind_id).second) ++total_eligible;
                } else {
                    ++total_eligible;
                }
            }
        }
    }
    // "Chunks" = number of groups. Lights split as evenly as
    // possible across the chunks (sizes differ by at most one — 31
    // lights, Chunks=3 -> [11][10][10]). At max (= light count) it's
    // one light per stage — the default — stored as 0 so it
    // auto-tracks the light count as the staged set changes.
    bool grouping_changed = false;
    const int max_chunks = std::max(1, total_eligible);
    int chunks_disp = (cs.desired_stage_count <= 0 ||
                       cs.desired_stage_count >= max_chunks)
                          ? max_chunks : cs.desired_stage_count;
    if (IntSlider("Chunks", chunks_disp, 1, max_chunks, max_chunks))
        grouping_changed = true;
    const int desired = (chunks_disp >= max_chunks) ? 0 : chunks_disp;
    ImGui::SameLine();
    ImGui::TextDisabled(desired == 0 ? "one light / stage"
                                     : "groups, even split");
    ImGui::EndDisabled();

    // ---- Timing sliders (compact, two rows) ----
    // Middle-click any slider to reset it to its factory default.
    // Defaults match the ChaseTiming struct's in-class initialisers
    // and the original NWE Light Hit preset envelope shape.
    ImGui::Separator();
    ChaseTiming t = cs.timing;
    bool t_changed = false;
    const float slider_w = 150.f;
    ImGui::SetNextItemWidth(slider_w);
    if (HitPresetCombo("Hit", t)) t_changed = true;
    ImGui::SameLine();
    ImGui::SetNextItemWidth(slider_w);
    if (FrameSlider("Hit Hold", t.hold, 0, 600, 0)) t_changed = true;
    ImGui::SameLine();
    ImGui::SetNextItemWidth(slider_w);
    const bool loop_mode = SessionAnimates(*state);
    if (loop_mode) {
        // Animation source: loop length is locked to WHOLE source
        // durations (integer ×N only — never a free length, so it
        // always wraps seamlessly and stays phase-locked). Step is
        // derived (loop / stage count), not user-editable.
        int loop_mult = cs.loop_multiple < 1 ? 1 : cs.loop_multiple;
        if (IntSlider("Source loops", loop_mult, 1, 60, 1)) t_changed = true;
        if (loop_mult < 1) loop_mult = 1;
        cs.loop_multiple = loop_mult;
        // Cycles = inverse of Source loops: how many times the
        // chase pattern repeats INSIDE the comp loop. 1 = one sweep
        // (default); 2..10 = 2..10 sweeps per loop.
        int loop_cyc = cs.loop_cycles < 1 ? 1 : cs.loop_cycles;
        if (IntSlider("Cycles", loop_cyc, 1, 50, 1)) t_changed = true;
        if (loop_cyc < 1) loop_cyc = 1;
        cs.loop_cycles = loop_cyc;
        const int   lf  = ChaseLoopFrames(cs, *state, 0.f);
        const int   per_src = loop_mult > 0 ? lf / loop_mult : lf;
        const size_t n  = cs.stages.empty() ? 1 : cs.stages.size();
        const float cyc_period   = static_cast<float>(lf) /
                                   static_cast<float>(loop_cyc);
        const float derived_step = cyc_period / static_cast<float>(n);
        t.step_duration = derived_step;
        // Master offset: shift the first beat anywhere inside the
        // cycle period. Wraps seamlessly, so the chase still loops
        // and respects the cycle count. Slider range = [0, period-1]
        // — beyond that just repeats. Clamp/wrap on commit.
        const int per_int  = static_cast<int>(cyc_period + 0.5f);
        const int max_off  = per_int > 0 ? per_int - 1 : 0;
        int loop_off = cs.loop_offset;
        if (per_int > 0) {
            loop_off %= per_int;
            if (loop_off < 0) loop_off += per_int;
        } else {
            loop_off = 0;
        }
        if (IntSlider("Master offset", loop_off, 0, max_off, 0)) {
            t_changed = true;
        }
        if (per_int > 0) {
            loop_off %= per_int;
            if (loop_off < 0) loop_off += per_int;
        } else {
            loop_off = 0;
        }
        cs.loop_offset = loop_off;
        // Step is auto (period/stages = loop/(stages*cycles)).
        // Stages fire at integer multiples of step. A hit longer than
        // the step overlaps the next one; each still plays whole.
        ImGui::TextDisabled(
            "Seamless loop: %d-frame source \xC3\x97%d = %d f \xC2\xB7 "
            "%d cycle(s) \xC2\xB7 %zu stages \xC2\xB7 auto step %.2f f "
            "\xC2\xB7 offset %d f",
            per_src, loop_mult, lf, loop_cyc, n,
            derived_step, loop_off);
    } else {
        if (FrameSlider("Step", t.step_duration, 1, 120, 4)) t_changed = true;
    }
    // Opacity/gamma envelope tuned rarely — collapsed by default to
    // keep the common timing controls uncluttered.
    if (ImGui::TreeNode("Opacity / Gamma envelope")) {
        ImGui::SetNextItemWidth(slider_w);
        if (ImGui::SliderFloat("Opacity peak", &t.opacity_peak, 0.f, 100.f, "%.0f%%")) t_changed = true;
        if (MiddleClickReset(t.opacity_peak, 100.0f)) t_changed = true;
        ImGui::SameLine();
        ImGui::SetNextItemWidth(slider_w);
        // Floor: the trough the envelope bottoms out at (never below
        // this %). Clamped to peak on apply. Loop mode = true global
        // floor; still mode = where each trimmed hit fades to.
        if (ImGui::SliderFloat("Opacity floor", &t.opacity_floor, 0.f, 100.f, "%.0f%%")) t_changed = true;
        if (MiddleClickReset(t.opacity_floor, 0.0f)) t_changed = true;
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Minimum ON%% the light bottoms out to "
                              "(0 = fully off between hits).");
        ImGui::SetNextItemWidth(slider_w);
        if (ImGui::SliderFloat("Gamma peak", &t.gamma_peak, 0.01f, 4.f, "%.2f")) t_changed = true;
        if (MiddleClickReset(t.gamma_peak, 1.0f)) t_changed = true;
        ImGui::SameLine();
        ImGui::SetNextItemWidth(slider_w);
        if (ImGui::SliderFloat("Gamma base", &t.gamma_baseline, 0.01f, 4.f, "%.2f")) t_changed = true;
        if (MiddleClickReset(t.gamma_baseline, 0.25f)) t_changed = true;
        ImGui::TreePop();
    }

    if (sort_changed || t_changed || grouping_changed) {
        std::lock_guard<std::mutex> lk(state->mu);
        if (chase_index < (int)state->chases.size()) {
            Chase& real = state->chases[chase_index];
            real.sort_mode = static_cast<SortMode>(sort_choice);
            real.sort_reverse = rev;
            real.timing = t;
            real.desired_stage_count = desired;
            real.loop_multiple = cs.loop_multiple < 1 ? 1 : cs.loop_multiple;
            real.loop_cycles   = cs.loop_cycles   < 1 ? 1 : cs.loop_cycles;
            real.loop_offset   = cs.loop_offset   < 0 ? 0 : cs.loop_offset;
            state->default_timing = t;
        }
    }

    // ---- Preview transport ----
    ImGui::Separator();
    const float fps = std::max(1.f, state->project_fps.load());
    const float total = ChaseTotalFrames(cs, *state, fps);
    if (state->chase_preview_frame > total) state->chase_preview_frame = 0.f;
    if (state->chase_preview_playing && total > 0.f) {
        state->chase_preview_frame += ImGui::GetIO().DeltaTime * fps;
        if (state->chase_preview_frame >= total) state->chase_preview_frame = 0.f;
    }
    const char* play_label = state->chase_preview_playing ? "Pause" : "Play";
    if (ImGui::Button(play_label)) state->chase_preview_playing = !state->chase_preview_playing;
    ImGui::SameLine();
    if (ImGui::Button("Reset")) state->chase_preview_frame = 0.f;
    // -/+ step the playhead one whole frame at a time. Handy for
    // checking exact frame values around the loop boundary or stage
    // transitions when you can't tell from playback alone.
    ImGui::SameLine();
    if (ImGui::Button("-")) {
        float f = state->chase_preview_frame - 1.f;
        if (f < 0.f) f = std::max(0.f, total - 1.f);
        state->chase_preview_frame = f;
        state->chase_preview_playing = false;
    }
    ImGui::SameLine();
    if (ImGui::Button("+")) {
        float f = state->chase_preview_frame + 1.f;
        if (f >= total) f = 0.f;
        state->chase_preview_frame = f;
        state->chase_preview_playing = false;
    }
    ImGui::SameLine();
    ImGui::SetNextItemWidth(280.f);
    // SliderFloat with integer-frame snapping: scrub at integer
    // resolution so clicking the slider lands exactly on whole
    // frames (no sub-frame fractional positions). The display
    // format reads as a whole frame.
    int scrub_frame = static_cast<int>(std::lround(state->chase_preview_frame));
    const int total_frames_i = std::max(1, static_cast<int>(std::round(total)));
    bool scrub_used = ImGui::SliderInt("##scrub", &scrub_frame,
                       0, total_frames_i, "frame %d");
    if (scrub_used) {
        if (scrub_frame < 0) scrub_frame = 0;
        if (scrub_frame > total_frames_i) scrub_frame = total_frames_i;
        state->chase_preview_frame = static_cast<float>(scrub_frame);
    }
    // Grabbing the timeline releases click-to-pin so the preview
    // follows the playhead in realtime instead of staying frozen on
    // the pinned light (the "scrubbing doesn't update" report).
    if (scrub_used || ImGui::IsItemActive()) state->selected_hash = 0;
    ImGui::SameLine();
    ImGui::TextDisabled("/ %.0f f (%.1f s @ %.0f fps)",
                        total, total / fps, fps);

    // ---- Build composite ----
    // Click-to-pin: while the preview is NOT playing and the user
    // has a layer selected (row or centroid click) that belongs to
    // this chase, freeze the preview on that layer's whole stage
    // (so a multi-light / bound stage shows all its members). Once
    // the user presses Play, the animated composite takes over.
    {
        const auto _pb0 = std::chrono::steady_clock::now();
        std::vector<uint8_t> rgba;
        int w = 0, h = 0;
        bool built = false;
        if (!state->chase_preview_playing && state->selected_hash != 0) {
            for (const auto& st : cs.stages) {
                bool here = false;
                for (const auto& m : st.members) {
                    if (m.fnv1a_hash == state->selected_hash) { here = true; break; }
                }
                if (here) {
                    built = BuildRefsComposite(st.members, *state, rgba, w, h);
                    break;
                }
            }
        }
        if (!built) {
            built = BuildChaseComposite(cs, *state,
                                        state->chase_preview_frame, rgba, w, h);
        }
        if (built) {
            state->chase_composite_rgba = std::move(rgba);
            state->chase_composite_w = w;
            state->chase_composite_h = h;
            state->chase_composite_dirty = true;
        } else {
            state->chase_composite_rgba.clear();
            state->chase_composite_w = 0;
            state->chase_composite_h = 0;
            state->chase_composite_texture_id = 0;
        }
        const double _pbms =
            std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - _pb0).count();
        const double budget_ms = 1000.0 / (fps < 1.f ? 1.f : fps);
        if (built && _pbms > budget_ms * 1.25) {
            ImGui::TextColored(ImVec4(0.95f, 0.55f, 0.30f, 1.f),
                "Preview slow: %.1f ms/frame > %.1f ms @ %.0f fps "
                "\xC2\xB7 lower \"Preview thumb px\" in Sources",
                _pbms, budget_ms, fps);
        }
    }

    // ---- Identify active stages for highlighting ----
    std::vector<float> stage_envelopes(cs.stages.size(), 0.f);
    int   active_stage_top = -1;
    float active_top_env = 0.f;
    // ChaseWraps, not SessionAnimates: a self-looping chase (3 Step,
    // the LR/BT/CO sweeps) wraps on a still scene too, so the highlight
    // has to wrap the tails the same way the composite does.
    const int hl_loop_frames = ChaseWraps(cs, *state)
        ? ChaseLoopFrames(cs, *state, fps) : 0;
    for (size_t si = 0; si < cs.stages.size(); ++si) {
        stage_envelopes[si] = ChaseStageEnvelopeAt(
            cs, si, state->chase_preview_frame, hl_loop_frames);
        if (stage_envelopes[si] > active_top_env) {
            active_top_env = stage_envelopes[si];
            active_stage_top = static_cast<int>(si);
        }
    }

    // ---- Split pane: stages table | composite preview + centroid map ----
    ImGui::Separator();
    const float pane_h = std::max(160.f, ImGui::GetContentRegionAvail().y - 8.f);
    // The preview pane grows to fit the chosen preview resolution so
    // the whole composite is visible; the stages list is squished to
    // a still-usable minimum (it had tons of unused width).
    const float avail_x  = ImGui::GetContentRegionAvail().x;
    const float min_left = 240.f;
    float right_w = static_cast<float>(state->thumb_max_width) + 24.f;
    right_w = std::min(right_w, std::max(300.f, avail_x - min_left - 12.f));
    right_w = std::max(right_w, 300.f);
    const float left_w = std::max(min_left, avail_x - right_w - 12.f);

    // Stages table (left). One row per layer, Staging-style:
    // shift/ctrl multi-select, drag to reorder, right-click to
    // Bind / Unbind. A multi-light stage = a chase-local "bind"
    // (same UX + name as Staging, but it only welds *this* chase;
    // it is not a session bind). Any edit flips the chase to manual.
    ImGui::BeginChild("chase_stages", ImVec2(left_w, pane_h), false);
    ImGui::TextDisabled("Click to preview \xC2\xB7 shift/ctrl multi-select "
                        "\xC2\xB7 drag to reorder \xC2\xB7 right-click to "
                        "Bind \xC2\xB7 edits switch this chase to manual");

    // Flatten stages -> per-layer rows.
    struct FlatRow { LayerRef ref; int stage; bool first; int group; };
    std::vector<FlatRow> flat;
    for (size_t si = 0; si < cs.stages.size(); ++si) {
        const auto& mem = cs.stages[si].members;
        for (size_t mi = 0; mi < mem.size(); ++mi) {
            flat.push_back({ mem[mi], static_cast<int>(si),
                             mi == 0, static_cast<int>(mem.size()) });
        }
    }
    auto is_sel = [&](uint32_t h) {
        for (uint32_t x : state->selected_hashes) if (x == h) return true;
        return false;
    };

    // Deferred edits (applied under the lock after the table; the
    // table iterates the snap copy so mid-loop mutation would
    // invalidate indices). Refs, not indices, so they survive.
    bool      do_move = false;
    LayerRef  move_ref{}, before_ref{};
    bool      open_ctx = false;
    uint32_t  ctx_hash = 0;

    constexpr ImGuiTableFlags kTblFlags =
        ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersV |
        ImGuiTableFlags_BordersOuterH | ImGuiTableFlags_SizingStretchProp |
        ImGuiTableFlags_ScrollY;
    if (ImGui::BeginTable("chase_stages_table", 3, kTblFlags,
                          ImVec2(0.f, pane_h - 8.f))) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("Stage", ImGuiTableColumnFlags_WidthFixed, 48.f);
        ImGui::TableSetupColumn("Layer", ImGuiTableColumnFlags_WidthStretch, 3.0f);
        ImGui::TableSetupColumn("Env", ImGuiTableColumnFlags_WidthStretch, 1.2f);
        ImGui::TableHeadersRow();
        for (int r = 0; r < (int)flat.size(); ++r) {
            const FlatRow& fr = flat[r];
            const float env = (fr.stage < (int)stage_envelopes.size())
                              ? stage_envelopes[fr.stage] : 0.f;
            const LayerInfo* L = FindLayerByRef(*state, fr.ref);
            ImGui::TableNextRow();
            if (env > 0.f) {
                ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg0,
                    IM_COL32(120, 80, 30,
                             static_cast<int>(40 + 120 * env)));
            } else if (fr.group > 1) {
                // Faint stable stripe so a chase-local bind reads as
                // one contiguous block.
                ImU32 c = ColorForId(static_cast<uint32_t>(fr.stage) + 1);
                ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg0,
                    (c & 0x00FFFFFFu) | 0x33000000u);
            }
            ImGui::TableNextColumn();
            ImGui::PushID(r);
            const uint32_t hh = fr.ref.fnv1a_hash;
            if (ImGui::Selectable("##crow", is_sel(hh),
                    ImGuiSelectableFlags_SpanAllColumns |
                    ImGuiSelectableFlags_AllowOverlap))
            {
                const ImGuiIO& io = ImGui::GetIO();
                if (io.KeyCtrl) {
                    bool removed = false;
                    for (auto it = state->selected_hashes.begin();
                         it != state->selected_hashes.end(); ++it) {
                        if (*it == hh) {
                            state->selected_hashes.erase(it);
                            removed = true; break;
                        }
                    }
                    if (!removed) state->selected_hashes.push_back(hh);
                    state->last_selected_hash = hh;
                } else if (io.KeyShift && state->last_selected_hash != 0) {
                    int anchor = -1;
                    for (int k = 0; k < (int)flat.size(); ++k) {
                        if (flat[k].ref.fnv1a_hash ==
                            state->last_selected_hash) { anchor = k; break; }
                    }
                    if (anchor < 0) anchor = r;
                    int a = std::min(anchor, r), b = std::max(anchor, r);
                    state->selected_hashes.clear();
                    for (int k = a; k <= b; ++k) {
                        state->selected_hashes.push_back(
                            flat[k].ref.fnv1a_hash);
                    }
                } else {
                    state->selected_hashes.clear();
                    state->selected_hashes.push_back(hh);
                    state->last_selected_hash = hh;
                }
                state->selected_hash = hh;  // drives the preview pin
            }
            if (ImGui::IsItemHovered() &&
                ImGui::IsMouseClicked(ImGuiMouseButton_Right))
            {
                open_ctx = true;
                ctx_hash = hh;
            }
            if (ImGui::BeginDragDropSource(
                    ImGuiDragDropFlags_SourceAllowNullID)) {
                ImGui::SetDragDropPayload("CM_CHROW", &r, sizeof(int));
                ImGui::Text("Move: %s",
                            L ? L->display_name.c_str() : "(missing)");
                ImGui::EndDragDropSource();
            }
            if (ImGui::BeginDragDropTarget()) {
                if (const ImGuiPayload* p =
                        ImGui::AcceptDragDropPayload("CM_CHROW")) {
                    int from = *static_cast<const int*>(p->Data);
                    if (from >= 0 && from < (int)flat.size() && from != r) {
                        do_move    = true;
                        move_ref   = flat[from].ref;
                        before_ref = fr.ref;
                    }
                }
                ImGui::EndDragDropTarget();
            }
            ImGui::SameLine();
            if (fr.first) ImGui::Text("%d", fr.stage + 1);
            else          ImGui::TextDisabled("\xC2\xB7");
            ImGui::PopID();
            ImGui::TableNextColumn();
            if (fr.group > 1) {
                ImU32 c = ColorForId(static_cast<uint32_t>(fr.stage) + 1)
                          | 0xFF000000u;
                ImGui::TextColored(ImColor(c).Value, "%s",
                    L ? L->display_name.c_str() : "(missing)");
            } else {
                ImGui::TextUnformatted(
                    L ? L->display_name.c_str() : "(missing)");
            }
            ImGui::TableNextColumn();
            DrawPositionBar(env);
        }
        ImGui::EndTable();
    }
    ImGui::EndChild();

    // ---- Context menu (Bind / Unbind, Staging-style) ----
    if (open_ctx) {
        if (!is_sel(ctx_hash)) {
            state->selected_hashes.clear();
            state->selected_hashes.push_back(ctx_hash);
            state->last_selected_hash = ctx_hash;
        }
        state->selected_hash = ctx_hash;
        ImGui::OpenPopup("chase_row_actions");
    }
    bool do_bind = false, do_unbind = false;
    if (ImGui::BeginPopup("chase_row_actions")) {
        // Selected refs, in flat order, restricted to this chase.
        std::vector<LayerRef> selv;
        for (const auto& fr : flat) {
            if (is_sel(fr.ref.fnv1a_hash)) selv.push_back(fr.ref);
        }
        const int N = static_cast<int>(selv.size());
        // Is any selected layer in a multi-light (chase-local bind)
        // stage? Gates "Unbind".
        bool any_grouped = false;
        for (const auto& fr : flat) {
            if (fr.group > 1 && is_sel(fr.ref.fnv1a_hash)) {
                any_grouped = true; break;
            }
        }
        if (N == 1) {
            const LayerInfo* fL = FindLayerByRef(*state, selv[0]);
            ImGui::TextDisabled("%s",
                fL ? fL->display_name.c_str() : "(missing)");
        } else {
            ImGui::TextDisabled("%d layers selected", N);
        }
        ImGui::Separator();
        if (ImGui::BeginMenu("Bind...")) {
            ImGui::BeginDisabled(N < 2);
            if (ImGui::MenuItem("Bind selected together (this chase)")) {
                do_bind = true;
            }
            ImGui::EndDisabled();
            ImGui::BeginDisabled(!any_grouped);
            if (ImGui::MenuItem("Unbind selected")) {
                do_unbind = true;
            }
            ImGui::EndDisabled();
            ImGui::EndMenu();
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Bind welds the selected lights into one\n"
                              "chase stage so they fire together \xE2\x80\x94 "
                              "only in this chase (not a session bind).");
        }
        ImGui::EndPopup();
    }

    // ---- Apply deferred edits (under lock) ----
    if (do_move || do_bind || do_unbind) {
        std::lock_guard<std::mutex> lk(state->mu);
        if (chase_index < (int)state->chases.size()) {
            Chase& real = state->chases[chase_index];
            std::vector<ChaseStage> ns = real.stages;
            auto in_list = [](const std::vector<LayerRef>& v,
                              const LayerRef& x) {
                for (const auto& e : v) if (e == x) return true;
                return false;
            };
            auto remove_refs = [&](const std::vector<LayerRef>& kill) {
                for (auto it = ns.begin(); it != ns.end(); ) {
                    auto& m = it->members;
                    for (auto mi = m.begin(); mi != m.end(); ) {
                        if (in_list(kill, *mi)) mi = m.erase(mi);
                        else ++mi;
                    }
                    if (m.empty()) it = ns.erase(it); else ++it;
                }
            };
            if (do_move) {
                std::vector<LayerRef> one{ move_ref };
                remove_refs(one);
                // Resolve the drop target's stage *after* removal so
                // the index is exact even if a stage emptied out.
                int pos = -1;
                for (int i = 0; i < (int)ns.size(); ++i) {
                    for (const auto& m : ns[i].members) {
                        if (m == before_ref) { pos = i; break; }
                    }
                    if (pos >= 0) break;
                }
                if (pos < 0 || pos > (int)ns.size()) pos = (int)ns.size();
                ChaseStage st; st.members.push_back(move_ref);
                ns.insert(ns.begin() + pos, std::move(st));
            } else if (do_bind) {
                std::vector<LayerRef> selv;
                for (const auto& fr : flat) {
                    if (is_sel(fr.ref.fnv1a_hash)) selv.push_back(fr.ref);
                }
                if (selv.size() >= 2) {
                    int pos = -1;
                    for (int i = 0; i < (int)ns.size(); ++i) {
                        for (const auto& m : ns[i].members) {
                            if (in_list(selv, m)) { pos = i; break; }
                        }
                        if (pos >= 0) break;
                    }
                    remove_refs(selv);
                    if (pos < 0 || pos > (int)ns.size()) {
                        pos = (int)ns.size();
                    }
                    ChaseStage st; st.members = selv;
                    ns.insert(ns.begin() + pos, std::move(st));
                }
            } else if (do_unbind) {
                std::vector<LayerRef> selv;
                for (const auto& fr : flat) {
                    if (is_sel(fr.ref.fnv1a_hash)) selv.push_back(fr.ref);
                }
                std::vector<ChaseStage> rebuilt;
                rebuilt.reserve(ns.size());
                for (auto& stg : ns) {
                    std::vector<LayerRef> kept, pulled;
                    for (const auto& m : stg.members) {
                        if (stg.members.size() > 1 && in_list(selv, m)) {
                            pulled.push_back(m);
                        } else {
                            kept.push_back(m);
                        }
                    }
                    if (!kept.empty()) {
                        ChaseStage k; k.members = std::move(kept);
                        rebuilt.push_back(std::move(k));
                    }
                    for (const auto& p : pulled) {
                        ChaseStage one; one.members.push_back(p);
                        rebuilt.push_back(std::move(one));
                    }
                }
                ns = std::move(rebuilt);
            }
            real.stages = std::move(ns);
            real.manual_stages = true;
        }
    }

    ImGui::SameLine();

    // Composite preview + centroid map (right)
    ImGui::BeginChild("chase_preview_pane", ImVec2(right_w, pane_h), false);
    const bool pinned = !state->chase_preview_playing &&
                        state->selected_hash != 0;
    DrawPreviewSizeButtons(state, snap.scanning);
    ImGui::TextDisabled(pinned ? "Composite preview (pinned \xE2\x80\x94 "
                                 "click elsewhere or Play)"
                               : "Composite preview");
    if (state->chase_composite_texture_id != 0 &&
        state->chase_composite_w > 0 && state->chase_composite_h > 0)
    {
        const float aspect = float(state->chase_composite_h) /
                             float(state->chase_composite_w);
        // On-screen size = the chosen resolution (bigger res =
        // bigger preview). The pane scrolls if it exceeds it.
        float w = static_cast<float>(state->thumb_max_width);
        if (w < 64.f) w = 64.f; else if (w > 2048.f) w = 2048.f;
        float h = w * aspect;
        const ImVec2 img_at = ImGui::GetCursorScreenPos();
        ImGui::Image((ImTextureID)state->chase_composite_texture_id,
                     ImVec2(w, h));
        DrawFpsBadge(img_at, std::max(1.f, state->project_fps.load()));
    } else {
        ImGui::Dummy(ImVec2(ImGui::GetContentRegionAvail().x, 60.f));
        ImGui::TextDisabled("(no composite — add layers or wait for thumbs)");
    }

    ImGui::Separator();
    ImGui::TextDisabled("Centroid map  (yellow = active \xC2\xB7 ring = "
                        "selected \xC2\xB7 only this chase's lights)");
    // Only this chase's lights, not the whole staging set. `included`
    // = member of the active stage this frame (canvas draws those
    // yellow); the selected/pinned layer gets the ring.
    {
        std::unordered_set<uint32_t> chase_hashes;
        for (const auto& stg : cs.stages) {
            for (const auto& m : stg.members) {
                chase_hashes.insert(m.fnv1a_hash);
            }
        }
        std::unordered_set<uint32_t> active_hashes;
        if (active_stage_top >= 0 &&
            active_stage_top < (int)cs.stages.size()) {
            for (const auto& ref : cs.stages[active_stage_top].members) {
                active_hashes.insert(ref.fnv1a_hash);
            }
        }
        std::vector<LayerInfo> chase_layers;
        int sel_idx = -1;
        for (const auto& Lsrc : snap.layers) {
            if (!chase_hashes.count(Lsrc.fnv1a_hash)) continue;
            LayerInfo c = Lsrc;
            c.included = active_hashes.count(c.fnv1a_hash) != 0;
            if (c.fnv1a_hash == state->selected_hash) {
                sel_idx = static_cast<int>(chase_layers.size());
            }
            chase_layers.push_back(std::move(c));
        }
        DrawCentroidCanvas(chase_layers, snap.active_source_id,
                           snap.position_overrides,
                           snap.image_width, snap.image_height,
                           -1, sel_idx, cs.sort_mode,
                           std::max(80.f, ImGui::GetContentRegionAvail().y - 8.f),
                           state, /*allow_drag=*/false);
    }
    ImGui::EndChild();
}

// ===== Random-scatter editor =========================================
// Separate from DrawChaseEditor: scatter chases have no stages / sort
// / manual arrangement, so a dedicated screen is cleaner than
// threading `if (random_scatter)` through the stage UI.
void DrawScatterEditor(PanelState* state, FrameSnapshot& snap,
                       int chase_index, float panel_w, float panel_h)
{
    if (chase_index < 0 || chase_index >= (int)snap.chases.size()) return;
    (void)panel_h;
    const float fps = std::max(1.f, state->project_fps.load());

    // Per-frame regen so the scatter tracks param / staging changes.
    {
        std::lock_guard<std::mutex> lk(state->mu);
        if (chase_index < (int)state->chases.size()) {
            Chase& real = state->chases[chase_index];
            RegenerateScatter(real, *state, fps);
            if (chase_index < (int)snap.chases.size()) {
                snap.chases[chase_index].scatter = real.scatter;
            }
        }
    }
    Chase& cs = snap.chases[chase_index];

    // ---- Header: name + Build in AE ----
    char name_buf[128];
    std::snprintf(name_buf, sizeof(name_buf), "%s", cs.name.c_str());
    ImGui::SetNextItemWidth(260.f);
    if (ImGui::InputText("Name", name_buf, sizeof(name_buf))) {
        std::lock_guard<std::mutex> lk(state->mu);
        if (chase_index < (int)state->chases.size())
            state->chases[chase_index].name = name_buf;
    }
    ImGui::SameLine();
    if (ImGui::Button("Build in AE")) state->export_pending_index = chase_index;
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip(
            "Build a seamless looping comp: every eligible light gets\n"
            "Density copies scattered across the loop, each with the\n"
            "hit envelope. Loops cleanly at the loop length.");
    }

    ImGui::TextColored(ImVec4(0.55f, 0.75f, 1.f, 1.f),
        "Random scatter \xE2\x80\x94 every light used, hits spread evenly, "
        "bright lights kept apart, never self-stacking.");

    // ---- Scatter params ----
    bool changed = false;
    float loop_s = cs.loop_seconds;
    int   loop_mult = cs.loop_multiple < 1 ? 1 : cs.loop_multiple;
    float dens   = cs.scatter_density;
    int   seed_i = static_cast<int>(cs.random_seed);
    const bool loopmode = SessionAnimates(*state);
    if (loopmode) {
        // Animation source: the loop is locked to WHOLE source
        // durations — never a free-form length. Only an integer
        // ×N multiple is offered, so it always wraps seamlessly and
        // stays phase-locked to the scene.
        if (IntSlider("Source loops", loop_mult, 1, 60, 1)) changed = true;
        if (loop_mult < 1) loop_mult = 1;
        cs.loop_multiple = loop_mult;
        ImGui::SameLine();
        ImGui::TextDisabled("= %d frames (\xC3\x97%d source)",
                            ChaseLoopFrames(cs, *state, fps), loop_mult);
    } else {
        ImGui::TextUnformatted("Loop length");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(150.f);
        if (ImGui::SliderFloat("##looplen", &loop_s, 1.f, 60.f, "%.1f s"))
            changed = true;
        if (MiddleClickReset(loop_s, 10.0f)) changed = true;
    }
    ImGui::TextUnformatted("Density");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(150.f);
    if (ImGui::SliderFloat("##dens", &dens, 0.05f, 25.f, "%.2f /light"))
        changed = true;
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Copies of each light spread across the loop.\n"
                          "Below 1.00 there are fewer slots than lights,\n"
                          "so some sit the loop out - that is how a big\n"
                          "rig with a long hit gets sparse.");
    // Retune the hit length to a concurrency target. Same control as
    // the pack generator: hit duration over step IS the average number
    // of lights lit, so asking for "about 4 lit" is a timing change,
    // not a re-scatter — the hits themselves stay put.
    {
        const int loop_now = ChaseLoopFrames(cs, *state, fps);
        const int n_lights = CountEligibleLights(*state, cs.tag_filter);
        float want = ScatterLightsOn(cs.scatter_density, n_lights, loop_now,
                                     cs.timing.duration);
        if (want < 0.5f) want = 0.5f;
        ImGui::TextUnformatted("Lights on");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(150.f);
        if (ImGui::SliderFloat("##lightson", &want, 0.5f, 24.f,
                               "%.1f at a time")) {
            std::lock_guard<std::mutex> lk(state->mu);
            if (chase_index < (int)state->chases.size()) {
                Chase& real = state->chases[chase_index];
                real.scatter_density =
                    DensityForLightsOn(want, n_lights, loop_now,
                                       real.timing.duration);
                RegenerateScatter(real, *state, fps);
            }
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip(
                "How many lights are lit at any instant. Sets how\n"
                "many copies of each light get scattered across the\n"
                "loop — the arithmetic you would otherwise do by\n"
                "hand, differently for every scene size.");
        }
        {
            // Every light fires at least once, so a big rig with long
            // hits cannot go as sparse as asked. Report the truth.
            const float got = ScatterLightsOn(
                DensityForLightsOn(want, n_lights, loop_now,
                                   cs.timing.duration),
                n_lights, loop_now, cs.timing.duration);
            if (got > want + 0.5f) {
                ImGui::SameLine();
                ImGui::TextDisabled("(~%.0f — every light fires once)",
                                    got);
            }
        }
    }

    ImGui::TextUnformatted("Seed");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(150.f);
    if (ImGui::InputInt("##seed", &seed_i)) changed = true;
    ImGui::SameLine();
    if (ImGui::Button("Reseed")) {
        std::random_device rd;
        seed_i = static_cast<int>(rd());
        changed = true;
    }
    ImGui::SameLine();
    // Hits-per-light is fractional now, so report the light COUNT that
    // actually fires rather than dividing by a whole density.
    ImGui::TextDisabled("%d lights \xC2\xB7 %zu hits \xC2\xB7 %d frames",
        (int)CountEligibleLights(*state, cs.tag_filter),
        cs.scatter.size(), ChaseLoopFrames(cs, *state, fps));

    // ---- Hit envelope (shared ChaseTiming; no step in scatter) ----
    ImGui::Separator();
    ChaseTiming t = cs.timing;
    bool t_changed = false;
    const float sw = 150.f;
    ImGui::SetNextItemWidth(sw);
    if (HitPresetCombo("Hit", t)) t_changed = true;
    ImGui::SameLine();
    ImGui::SetNextItemWidth(sw);
    if (FrameSlider("Hit Hold", t.hold, 0, 600, 0)) t_changed = true;
    // Opacity/gamma envelope tuned rarely — collapsed by default to
    // keep the common timing controls uncluttered.
    if (ImGui::TreeNode("Opacity / Gamma envelope")) {
        ImGui::SetNextItemWidth(sw);
        if (ImGui::SliderFloat("Opacity peak", &t.opacity_peak, 0.f, 100.f, "%.0f%%")) t_changed = true;
        if (MiddleClickReset(t.opacity_peak, 100.0f)) t_changed = true;
        ImGui::SameLine();
        ImGui::SetNextItemWidth(sw);
        // Floor: the trough the envelope bottoms out at (never below
        // this %). Clamped to peak on apply.
        if (ImGui::SliderFloat("Opacity floor", &t.opacity_floor, 0.f, 100.f, "%.0f%%")) t_changed = true;
        if (MiddleClickReset(t.opacity_floor, 0.0f)) t_changed = true;
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Minimum ON%% the light bottoms out to "
                              "(0 = fully off between hits).");
        ImGui::SetNextItemWidth(sw);
        if (ImGui::SliderFloat("Gamma peak", &t.gamma_peak, 0.01f, 4.f, "%.2f")) t_changed = true;
        if (MiddleClickReset(t.gamma_peak, 1.0f)) t_changed = true;
        ImGui::SameLine();
        ImGui::SetNextItemWidth(sw);
        if (ImGui::SliderFloat("Gamma base", &t.gamma_baseline, 0.01f, 4.f, "%.2f")) t_changed = true;
        if (MiddleClickReset(t.gamma_baseline, 0.25f)) t_changed = true;
        ImGui::TreePop();
    }

    if (changed || t_changed) {
        std::lock_guard<std::mutex> lk(state->mu);
        if (chase_index < (int)state->chases.size()) {
            Chase& real = state->chases[chase_index];
            real.loop_seconds   = std::max(0.1f, loop_s);
            real.loop_multiple  = loop_mult < 1 ? 1 : loop_mult;
            real.scatter_density = (dens > 0.f) ? dens : 0.01f;
            real.random_seed    = static_cast<uint32_t>(seed_i);
            real.timing         = t;
            state->default_timing = t;
        }
    }

    // ---- Preview transport (loops over the scatter length) ----
    ImGui::Separator();
    const float total = static_cast<float>(ChaseLoopFrames(cs, *state, fps));
    if (state->chase_preview_frame > total) state->chase_preview_frame = 0.f;
    if (state->chase_preview_playing && total > 0.f) {
        state->chase_preview_frame += ImGui::GetIO().DeltaTime * fps;
        if (state->chase_preview_frame >= total)
            state->chase_preview_frame = std::fmod(state->chase_preview_frame,
                                                   total);
    }
    if (ImGui::Button(state->chase_preview_playing ? "Pause" : "Play"))
        state->chase_preview_playing = !state->chase_preview_playing;
    ImGui::SameLine();
    if (ImGui::Button("Reset")) state->chase_preview_frame = 0.f;
    ImGui::SameLine();
    if (ImGui::Button("-")) {
        float f = state->chase_preview_frame - 1.f;
        if (f < 0.f) f = std::max(0.f, total - 1.f);
        state->chase_preview_frame = f;
        state->chase_preview_playing = false;
    }
    ImGui::SameLine();
    if (ImGui::Button("+")) {
        float f = state->chase_preview_frame + 1.f;
        if (f >= total) f = 0.f;
        state->chase_preview_frame = f;
        state->chase_preview_playing = false;
    }
    ImGui::SameLine();
    ImGui::SetNextItemWidth(280.f);
    int cm_sf = static_cast<int>(std::lround(state->chase_preview_frame));
    bool scrub_used = ImGui::SliderInt("##scrub", &cm_sf,
                       0, static_cast<int>(std::max(1.f, total)), "frame %d");
    if (scrub_used) state->chase_preview_frame = static_cast<float>(cm_sf);
    if (scrub_used || ImGui::IsItemActive()) state->selected_hash = 0;
    ImGui::SameLine();
    ImGui::TextDisabled("/ %.0f f (%.1f s @ %.0f fps, loops)",
                        total, total / fps, fps);

    // ---- Composite (pin single clicked light, else scatter) ----
    {
        const auto _pb0 = std::chrono::steady_clock::now();
        std::vector<uint8_t> rgba;
        int w = 0, h = 0;
        bool built = false;
        if (!state->chase_preview_playing && state->selected_hash != 0) {
            for (const auto& hit : cs.scatter) {
                if (hit.ref.fnv1a_hash == state->selected_hash) {
                    built = BuildRefsComposite({ hit.ref }, *state, rgba, w, h);
                    break;
                }
            }
        }
        if (!built) {
            built = BuildScatterComposite(cs, *state,
                state->chase_preview_frame, fps, rgba, w, h);
        }
        if (built) {
            state->chase_composite_rgba = std::move(rgba);
            state->chase_composite_w = w;
            state->chase_composite_h = h;
            state->chase_composite_dirty = true;
        } else {
            state->chase_composite_rgba.clear();
            state->chase_composite_w = 0;
            state->chase_composite_h = 0;
            state->chase_composite_texture_id = 0;
        }
        const double _pbms =
            std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - _pb0).count();
        const double budget_ms = 1000.0 / (fps < 1.f ? 1.f : fps);
        if (built && _pbms > budget_ms * 1.25) {
            ImGui::TextColored(ImVec4(0.95f, 0.55f, 0.30f, 1.f),
                "Preview slow: %.1f ms/frame > %.1f ms @ %.0f fps "
                "\xC2\xB7 lower \"Preview thumb px\" in Sources",
                _pbms, budget_ms, fps);
        }
    }

    // ---- Split pane: per-light hit list | preview + centroid map ----
    ImGui::Separator();
    const float pane_h = std::max(160.f, ImGui::GetContentRegionAvail().y - 8.f);
    // Preview pane grows to the chosen resolution; hit list squished
    // to a usable minimum so the whole composite is visible.
    const float avail_x  = ImGui::GetContentRegionAvail().x;
    const float min_left = 240.f;
    float right_w = static_cast<float>(state->thumb_max_width) + 24.f;
    right_w = std::min(right_w, std::max(300.f, avail_x - min_left - 12.f));
    right_w = std::max(right_w, 300.f);
    const float left_w = std::max(min_left, avail_x - right_w - 12.f);

    // Aggregate hits per light (for the table) + active set this frame.
    const int loop_frames = ChaseLoopFrames(cs, *state, fps);
    std::unordered_map<uint32_t, int> hit_count;
    std::unordered_set<uint32_t> active_hashes;
    for (const auto& hit : cs.scatter) {
        hit_count[hit.ref.fnv1a_hash]++;
        if (ScatterHitEnvelope(state->chase_preview_frame, hit.start_frame,
                               loop_frames, cs.timing) > 0.f)
            active_hashes.insert(hit.ref.fnv1a_hash);
    }

    ImGui::BeginChild("scatter_list", ImVec2(left_w, pane_h), false);
    ImGui::TextDisabled("Click a light to pin it in the preview");
    constexpr ImGuiTableFlags kF =
        ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersV |
        ImGuiTableFlags_BordersOuterH | ImGuiTableFlags_ScrollY;
    if (ImGui::BeginTable("scatter_tbl", 3, kF, ImVec2(0.f, pane_h - 8.f))) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("Light", ImGuiTableColumnFlags_WidthStretch, 3.f);
        ImGui::TableSetupColumn("Hits", ImGuiTableColumnFlags_WidthFixed, 44.f);
        ImGui::TableSetupColumn("On", ImGuiTableColumnFlags_WidthFixed, 32.f);
        ImGui::TableHeadersRow();
        // First-occurrence order in the scatter list == source layer
        // order (RegenerateScatter walks src->layers in order).
        std::vector<uint32_t> seen;
        for (const auto& hit : cs.scatter) {
            uint32_t hh = hit.ref.fnv1a_hash;
            bool dup = false;
            for (uint32_t x : seen) if (x == hh) { dup = true; break; }
            if (dup) continue;
            seen.push_back(hh);
            const LayerInfo* L = FindLayerByRef(*state, hit.ref);
            ImGui::TableNextRow();
            if (active_hashes.count(hh))
                ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg0,
                                       IM_COL32(120, 80, 30, 110));
            ImGui::TableNextColumn();
            ImGui::PushID((int)hh);
            bool sel = (state->selected_hash == hh);
            if (ImGui::Selectable(L ? L->display_name.c_str() : "(missing)",
                    sel, ImGuiSelectableFlags_SpanAllColumns)) {
                state->selected_hash = hh;
                state->last_selected_hash = hh;
                state->selected_hashes.clear();
                state->selected_hashes.push_back(hh);
            }
            ImGui::PopID();
            ImGui::TableNextColumn();
            ImGui::Text("%d", hit_count[hh]);
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(active_hashes.count(hh) ? "*" : "");
        }
        ImGui::EndTable();
    }
    ImGui::EndChild();

    ImGui::SameLine();

    ImGui::BeginChild("scatter_preview", ImVec2(right_w, pane_h), false);
    const bool pinned = !state->chase_preview_playing &&
                        state->selected_hash != 0;
    DrawPreviewSizeButtons(state, snap.scanning);
    ImGui::TextDisabled(pinned ? "Preview (pinned \xE2\x80\x94 click "
                                 "elsewhere or Play)" : "Composite preview");
    if (state->chase_composite_texture_id != 0 &&
        state->chase_composite_w > 0 && state->chase_composite_h > 0) {
        const float aspect = float(state->chase_composite_h) /
                             float(state->chase_composite_w);
        float w = static_cast<float>(state->thumb_max_width);
        if (w < 64.f) w = 64.f; else if (w > 2048.f) w = 2048.f;
        float h = w * aspect;
        const ImVec2 img_at = ImGui::GetCursorScreenPos();
        ImGui::Image((ImTextureID)state->chase_composite_texture_id,
                     ImVec2(w, h));
        DrawFpsBadge(img_at, std::max(1.f, state->project_fps.load()));
    } else {
        ImGui::Dummy(ImVec2(ImGui::GetContentRegionAvail().x, 60.f));
        ImGui::TextDisabled("(no composite — wait for thumbs)");
    }
    ImGui::Separator();
    ImGui::TextDisabled("Centroid map  (yellow = on this frame \xC2\xB7 "
                        "ring = selected)");
    {
        std::unordered_set<uint32_t> chase_hashes;
        for (const auto& hit : cs.scatter)
            chase_hashes.insert(hit.ref.fnv1a_hash);
        std::vector<LayerInfo> chase_layers;
        int sel_idx = -1;
        for (const auto& Lsrc : snap.layers) {
            if (!chase_hashes.count(Lsrc.fnv1a_hash)) continue;
            LayerInfo c = Lsrc;
            c.included = active_hashes.count(c.fnv1a_hash) != 0;
            if (c.fnv1a_hash == state->selected_hash)
                sel_idx = static_cast<int>(chase_layers.size());
            chase_layers.push_back(std::move(c));
        }
        DrawCentroidCanvas(chase_layers, snap.active_source_id,
                           snap.position_overrides,
                           snap.image_width, snap.image_height,
                           -1, sel_idx, SortMode::CentroidX,
                           std::max(80.f, ImGui::GetContentRegionAvail().y - 8.f),
                           state, /*allow_drag=*/false);
    }
    ImGui::EndChild();
}

void DrawChaseTab(PanelState* state, FrameSnapshot& snap, int chase_index,
                  float panel_w, float panel_h)
{
    if (snap.chase_in_wizard) {
        DrawWizardForChaseTab(state, snap, chase_index);
    } else if (chase_index >= 0 && chase_index < (int)snap.chases.size() &&
               snap.chases[chase_index].random_scatter) {
        DrawScatterEditor(state, snap, chase_index, panel_w, panel_h);
    } else {
        DrawChaseEditor(state, snap, chase_index, panel_w, panel_h);
    }
}

// ===== Session toolbar ================================================

// One-click generation of the standard chase family — scene-wide
// and/or one family per checked tag (the per-fixture-group sets that
// used to be built a chase at a time through the wizard). Timing is
// fitted to the real light count and loop length by AutoFitTiming, so
// the result is previewable without touching a slider first.
// CountEligibleLights runs the real stage generator, so it is far too
// heavy to call every frame across a session with many tags. Both
// entry points refresh once, as their window opens.
void RefreshPackScopeCounts(PanelState* state)
{
    std::lock_guard<std::mutex> lk(state->mu);
    state->pack_scope_counts.clear();
    state->pack_scope_counts.emplace_back(
        0u, CountEligibleLights(*state, {}));
    for (const auto& t : state->tags) {
        state->pack_scope_counts.emplace_back(
            t.tag_id, CountEligibleLights(*state, { t.tag_id }));
    }
}

// The scope picker, shared by the Sources tab button and the Review
// tab's Include/Exclude. `show_replace` is false in Review, where
// replacing the current set is the whole reason the window is open
// and a checkbox asking about it is a question with one answer.
void DrawPackScopeBody(PanelState* state, const FrameSnapshot& snap,
                       bool show_replace)
{
    auto scope_count = [&](uint32_t id) {
        for (const auto& kv : state->pack_scope_counts) {
            if (kv.first == id) return kv.second;
        }
        return 0;
    };

    ImGui::TextDisabled("Five looping chases: LR (left to right),\n"
                        "BT (bottom to top), CO (center out),\n"
                        "3 Step Chase, Random.");
    ImGui::Separator();
    // The tags choose WHICH LIGHTS the five chases are built from. They
    // are not a multiplier — ticking six of them gives five chases out
    // of those six families, not thirty chases.
    ImGui::Checkbox("Whole scene", &state->pack_scope_all);
    ImGui::SameLine();
    ImGui::TextDisabled("(%d lights)", scope_count(0));

    if (!snap.tags.empty()) {
        ImGui::BeginDisabled(state->pack_scope_all);
        ImGui::TextDisabled("Or just these groups:");
        ImGui::SameLine();
        // A scene with dozens of tags is a lot of ticking either way
        // round, so both directions get a button.
        if (ImGui::SmallButton("All")) {
            state->pack_scope_tags.clear();
            for (const auto& t : snap.tags) {
                // Empty tags drive nothing and are disabled below;
                // checking them would only make empty chases.
                if (scope_count(t.tag_id) > 0) {
                    state->pack_scope_tags.push_back(t.tag_id);
                }
            }
        }
        ImGui::SameLine();
        if (ImGui::SmallButton("None")) state->pack_scope_tags.clear();
        const float rowH = ImGui::GetFrameHeightWithSpacing();
        const int   rows = (int)snap.tags.size() < 8 ? (int)snap.tags.size() : 8;
        ImGui::BeginChild("pack_tags", ImVec2(260.f, rows * rowH + 8.f), true);
        for (const auto& t : snap.tags) {
            bool sel = false;
            for (uint32_t x : state->pack_scope_tags) {
                if (x == t.tag_id) { sel = true; break; }
            }
            const int live = scope_count(t.tag_id);
            ImGui::PushID((int)t.tag_id);
            // A tag can hold members whose source is gone (removed and
            // re-added mints a new id); those drive nothing, so an
            // empty tag is shown greyed rather than silently making
            // five empty chases.
            ImGui::BeginDisabled(live == 0);
            char tag_label[160];
            std::snprintf(tag_label, sizeof(tag_label), "%s (%d)",
                          t.name.c_str(), live);
            if (ImGui::Checkbox(tag_label, &sel)) {
                if (sel) {
                    state->pack_scope_tags.push_back(t.tag_id);
                } else {
                    for (auto it = state->pack_scope_tags.begin();
                         it != state->pack_scope_tags.end(); ++it) {
                        if (*it == t.tag_id) {
                            state->pack_scope_tags.erase(it);
                            break;
                        }
                    }
                }
            }
            ImGui::EndDisabled();
            ImGui::PopID();
        }
        ImGui::EndChild();
        ImGui::EndDisabled();
    }

    // How many lights the five chases will actually be built from.
    // CountEligibleLights runs the real stage generator, so it is only
    // recomputed when the selection changes, not every frame.
    const bool whole = state->pack_scope_all;
    uint64_t sel_sig = whole ? 1ull : 2ull;
    for (uint32_t id : state->pack_scope_tags) {
        sel_sig = sel_sig * 1099511628211ull + id;
    }
    if (sel_sig != state->pack_sel_sig) {
        std::lock_guard<std::mutex> lk(state->mu);
        state->pack_sel_sig = sel_sig;
        state->pack_sel_count = whole
            ? CountEligibleLights(*state, {})
            : CountEligibleLights(*state, state->pack_scope_tags);
    }
    const int in_scope = state->pack_sel_count;

    ImGui::Separator();
    ImGui::Text("5 chases from %d light%s", in_scope,
                in_scope == 1 ? "" : "s");

    if (show_replace && !snap.chases.empty()) {
        char rep[120];
        std::snprintf(rep, sizeof(rep), "Replace the %d chase%s I have",
                      (int)snap.chases.size(),
                      snap.chases.size() == 1 ? "" : "s");
        ImGui::Checkbox(rep, &state->pack_replace);
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip(
                "On: start over with just the new set - what you want\n"
                "after trimming which lights are included.\n"
                "Off: add these alongside the ones you have.\n"
                "Either way Ctrl+Z gets the old set back.");
        }
    } else if (!show_replace && !snap.chases.empty()) {
        // Opened from Review: replacing this set is the reason you are
        // here, so it is stated rather than asked.
        ImGui::TextDisabled("Replaces the %d chase%s you have, keeping "
                            "their timing.",
                            (int)snap.chases.size(),
                            snap.chases.size() == 1 ? "" : "s");
    }

    ImGui::Spacing();
    ImGui::BeginDisabled(in_scope < 1);
    if (ImGui::Button("Generate", ImVec2(140.f, 0.f))) {
        int made = 0;
        {
            std::lock_guard<std::mutex> lk(state->mu);
            const float fps = state->project_fps.load();
            // Replacing keeps the TUNING and throws away only the
            // membership: the whole point of the second pass is that a
            // light shouldn't have been in the set, not that the hits
            // and lengths were wrong. Held by name, since a replaced
            // pack regenerates the same names for the same scopes.
            std::vector<Chase> previous;
            std::vector<std::string> was_unchecked;
            std::vector<std::pair<std::string, float>> was_playhead;
            std::vector<std::string> was_paused;
            if (state->pack_replace) {
                previous = state->chases;
                for (const Chase& c : previous) {
                    for (uint32_t x : state->sheet_unchecked)
                        if (x == c.chase_id) was_unchecked.push_back(c.name);
                    for (uint32_t x : state->sheet_paused_ids)
                        if (x == c.chase_id) was_paused.push_back(c.name);
                    for (const auto& kv : state->sheet_playheads)
                        if (kv.first == c.chase_id)
                            was_playhead.emplace_back(c.name, kv.second);
                }
                state->chases.clear();
                state->active_chase_index = -1;
                state->sheet_playheads.clear();
                state->sheet_paused_ids.clear();
                state->sheet_unchecked.clear();
            }
            const int first = (int)state->chases.size();
            // ONE pack, scoped. The ticked groups say which lights are
            // in it, not how many packs to build.
            const std::vector<uint32_t> scope =
                state->pack_scope_all ? std::vector<uint32_t>{}
                                      : state->pack_scope_tags;
            made = GenerateStandardPack(*state, scope, fps,
                                        state->pack_lights_on);
            int kept = 0;
            if (made > 0 && !previous.empty()) {
                kept = CarryOverChaseTweaks(*state, previous, fps);
                // The per-cell review state rides along on the same
                // name match, so a scrubbed cell stays where it was and
                // an unticked chase stays unticked.
                for (const Chase& c : state->chases) {
                    for (const auto& n : was_unchecked)
                        if (n == c.name) state->sheet_unchecked.push_back(c.chase_id);
                    for (const auto& n : was_paused)
                        if (n == c.name) state->sheet_paused_ids.push_back(c.chase_id);
                    for (const auto& kv : was_playhead)
                        if (kv.first == c.name)
                            state->sheet_playheads.emplace_back(c.chase_id,
                                                                kv.second);
                }
            }
            if (made > 0) {
                state->active_chase_index = first;
                // Straight to the contact sheet. Without this the tab
                // bar's AutoSelectNewTabs drops you on the last new
                // chase's own tab, which is not what you asked to look
                // at — and it closes the Include/Exclude round trip.
                state->want_tab = (int)PanelTab::Review;
                char buf[128];
                if (kept > 0) {
                    std::snprintf(buf, sizeof(buf),
                                  "Generated %d chase%s, keeping the timing "
                                  "on %d.", made, made == 1 ? "" : "s", kept);
                } else {
                    std::snprintf(buf, sizeof(buf),
                                  "Generated %d chase%s.", made,
                                  made == 1 ? "" : "s");
                }
                state->last_status = buf;
            } else {
                state->last_status =
                    "No eligible lights — nothing generated.";
            }
        }
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::Button("Cancel")) ImGui::CloseCurrentPopup();
}

void DrawGeneratePack(PanelState* state, const FrameSnapshot& snap)
{
    ImGui::BeginDisabled(snap.layers.empty());
    // The main action on the setup screen, sized and coloured to say
    // so: everything else on this tab is preparation for it.
    ImGui::PushStyleColor(ImGuiCol_Button,        IM_COL32( 46, 125,  50, 255));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, IM_COL32( 60, 160,  65, 255));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive,  IM_COL32( 36, 100,  40, 255));
    const float gen_h = ImGui::GetFrameHeight() * 2.f;
    const bool gen_clicked =
        ImGui::Button("Generate chases", ImVec2(240.f, gen_h));
    ImGui::PopStyleColor(3);
    if (gen_clicked) {
        RefreshPackScopeCounts(state);
        ImGui::OpenPopup("gen_pack");
    }
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("Create LR, BT, CO, 3 Step and Random in one"
                          " go, all seamless loops.");
    }
    if (!ImGui::BeginPopup("gen_pack")) return;
    DrawPackScopeBody(state, snap, true);
    ImGui::EndPopup();
}


// Every chase previewing at once, on one transport. The whole grid is
// composited into a single buffer (chase_gen::BuildContactSheet) and
// drawn as sub-rectangles of the one composite texture, so nothing here
// touches the renderers' texture lifecycle.
void DrawReviewTab(PanelState* state, const FrameSnapshot& snap,
                   float panel_w)
{
    if (snap.chases.empty()) {
        ImGui::TextDisabled("No chases yet. Generate a set from the Sources "
                            "tab, or add one with the + tab.");
        return;
    }

    auto is_checked = [&](uint32_t id) {
        for (uint32_t x : state->sheet_unchecked) if (x == id) return false;
        return true;
    };

    // ---- Transport ----
    const float fps = std::max(1.f, state->project_fps.load());

    // Per-cell transport helpers. Each chase runs on its own clock —
    // a set holds chases of very different lengths, so one shared
    // position is arbitrary for all but one of them.
    auto playhead_of = [&](uint32_t id) -> float& {
        for (auto& kv : state->sheet_playheads) {
            if (kv.first == id) return kv.second;
        }
        state->sheet_playheads.emplace_back(id, 0.f);
        return state->sheet_playheads.back().second;
    };
    // Playing is the default; only pauses are recorded.
    auto is_playing = [&](uint32_t id) {
        for (uint32_t x : state->sheet_paused_ids) if (x == id) return false;
        return true;
    };
    auto set_playing = [&](uint32_t id, bool on) {
        for (auto it = state->sheet_paused_ids.begin();
             it != state->sheet_paused_ids.end(); ++it) {
            if (*it == id) {
                if (on) state->sheet_paused_ids.erase(it);
                return;
            }
        }
        if (!on) state->sheet_paused_ids.push_back(id);
    };

    // Play-all / pause-all is a convenience over the per-cell state,
    // not a transport of its own.
    if (ImGui::Button(state->sheet_all_paused ? "Play all" : "Pause all",
                      ImVec2(90.f, 0.f))) {
        state->sheet_all_paused = !state->sheet_all_paused;
        state->sheet_paused_ids.clear();
        if (state->sheet_all_paused) {
            for (const auto& c : snap.chases) {
                state->sheet_paused_ids.push_back(c.chase_id);
            }
        }
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("Previews run on their own; stop them here\n"
                          "if they are distracting.");
    }
    ImGui::SameLine();
    if (ImGui::Button("Reset all")) {
        for (auto& kv : state->sheet_playheads) kv.second = 0.f;
    }
    ImGui::SameLine(0.f, 20.f);
    // The second pass: previews reveal a light that shouldn't be in
    // the set, so go back to where lights are included or excluded and
    // generate again. Without this the route is "find the right tab
    // yourself", which is the friction this tab exists to remove.
    // The second pass, without leaving the contact sheet: reopen the
    // scope picker over it, change what is in, regenerate in place.
    if (ImGui::Button("Include/Exclude")) {
        RefreshPackScopeCounts(state);
        state->pack_replace = true;
        ImGui::OpenPopup("review_gen_pack");
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("Change which lights and tags are in the set,\n"
                          "then regenerate right here. Your hits and\n"
                          "lengths carry over.");
    }
    if (ImGui::BeginPopup("review_gen_pack")) {
        DrawPackScopeBody(state, snap, false);
        ImGui::EndPopup();
    }
    ImGui::SameLine(0.f, 20.f);
    ImGui::SetNextItemWidth(110.f);
    // Users read this as zoom, so call it that: more zoom, fewer and
    // bigger cells.
    int zoom = 7 - state->sheet_cols;
    if (IntSlider("Zoom", zoom, 1, 6, 4)) {
        state->sheet_cols = 7 - zoom;
        // A per-person preference, not a per-scene one: importing a
        // new scene to test with must not put it back to a default.
        session_io::SavePrefs(state);
    }

    // Advance whatever is playing, each on its own length.
    {
        const float dt = ImGui::GetIO().DeltaTime * fps;
        std::lock_guard<std::mutex> lk(state->mu);
        for (const auto& c : state->chases) {
            if (!is_playing(c.chase_id)) continue;
            float total = ChaseTotalFrames(c, *state, fps);
            if (total <= 1.f) total = 1.f;
            float& t = playhead_of(c.chase_id);
            t += dt;
            if (t >= total) t = std::fmod(t, total);
        }
    }

    // ---- Composite the grid ----
    const float avail_w = ImGui::GetContentRegionAvail().x;
    int cols = state->sheet_cols < 1 ? 1 : state->sheet_cols;
    // Cell resolution follows the drawn size, capped so a wide panel
    // doesn't ask for a needlessly large buffer.
    int cell_px = static_cast<int>(avail_w / static_cast<float>(cols)) - 8;
    if (cell_px < 64)  cell_px = 64;
    // Capped deliberately: this is a contact sheet, and cost scales
    // with cell pixels times lit lights. The crisp full-size view is
    // one click away in the chase's own tab.
    if (cell_px > 256) cell_px = 256;

    // Recompositing every frame is wasted work while the transport is
    // parked, and on a saturated rig it is not cheap. Rebuild only when
    // something that changes the picture has changed.
    uint64_t sig = static_cast<uint64_t>(cols) * 1315423911u +
                   static_cast<uint64_t>(cell_px) * 2654435761u;
    {
        std::lock_guard<std::mutex> lk(state->mu);
        for (const auto& c : state->chases) {
            sig = sig * 1099511628211ull + c.chase_id;
            sig ^= static_cast<uint64_t>(c.stages.size()) * 31u +
                   static_cast<uint64_t>(c.scatter.size()) * 131u;
            sig += static_cast<uint64_t>(c.timing.duration * 16.f) +
                   static_cast<uint64_t>(c.timing.step_duration * 16.f) * 7u +
                   static_cast<uint64_t>(c.timing.hold * 16.f) * 13u +
                   static_cast<uint64_t>(c.loop_cycles) * 1021u;
        }
    }
    // Every cell's own playhead, in chase order, plus a key over all of
    // them so a scrub or a playing cell triggers a recomposite.
    std::vector<float> playheads;
    int t_key = 0;
    {
        std::lock_guard<std::mutex> lk(state->mu);
        playheads.reserve(state->chases.size());
        for (const auto& c : state->chases) {
            const float t = playhead_of(c.chase_id);
            playheads.push_back(t);
            t_key = t_key * 31 + static_cast<int>(t * 64.f);
        }
    }
    const bool restale = (sig != state->sheet_sig) ||
                         (t_key != state->sheet_t_key);

    if (restale) {
        std::lock_guard<std::mutex> lk(state->mu);
        std::vector<uint8_t> rgba;
        const ContactSheetLayout fresh =
            BuildContactSheet(state->chases, *state, playheads,
                              fps, cell_px, cols, rgba);
        if (fresh.count > 0 && !rgba.empty()) {
            state->chase_composite_rgba = std::move(rgba);
            state->chase_composite_w = fresh.sheet_w;
            state->chase_composite_h = fresh.sheet_h;
            state->chase_composite_dirty = true;
        }
        state->sheet_count     = fresh.count;
        state->sheet_grid_cols = fresh.cols;
        state->sheet_grid_rows = fresh.rows;
        state->sheet_cell_w    = fresh.cell_w;
        state->sheet_cell_h    = fresh.cell_h;
        state->sheet_px_w      = fresh.sheet_w;
        state->sheet_px_h      = fresh.sheet_h;
        state->sheet_sig       = sig;
        state->sheet_t_key     = t_key;
    }
    ContactSheetLayout lay;
    lay.count   = state->sheet_count;
    // The toolbar (Generate chases) draws BEFORE this tab, so a click
    // there appends to state->chases mid-frame while `snap` still holds
    // the list this tab indexes. The sheet is built from state->chases,
    // so its cell count can be larger than the snapshot — and the cell
    // loop below reads snap.chases[k]. That overran the vector and took
    // AE down with it. The extra chases simply get their cells on the
    // next frame, when the snapshot has caught up.
    if (lay.count > (int)snap.chases.size()) {
        lay.count = (int)snap.chases.size();
    }
    lay.cols    = state->sheet_grid_cols;
    lay.rows    = state->sheet_grid_rows;
    lay.cell_w  = state->sheet_cell_w;
    lay.cell_h  = state->sheet_cell_h;
    lay.sheet_w = state->sheet_px_w;
    lay.sheet_h = state->sheet_px_h;

    if (lay.count <= 0 || state->chase_composite_texture_id == 0) {
        ImGui::TextDisabled("(building preview\xE2\x80\xA6 thumbnails may still "
                            "be loading)");
        return;
    }

    // ---- Draw the cells ----
    const float draw_w = (avail_w - 8.f * cols) / static_cast<float>(cols);
    const float draw_h = draw_w * (lay.cell_h / static_cast<float>(lay.cell_w));
    const ImTextureID tex = (ImTextureID)state->chase_composite_texture_id;
    const ImVec2 sheet_origin = ImGui::GetCursorScreenPos();

    for (int k = 0; k < lay.count; ++k) {
        if (k % lay.cols != 0) ImGui::SameLine();
        ImGui::BeginGroup();
        ImGui::PushID(k);

        const float u0 = (k % lay.cols) * lay.cell_w / (float)lay.sheet_w;
        const float v0 = (k / lay.cols) * lay.cell_h / (float)lay.sheet_h;
        const float u1 = u0 + lay.cell_w / (float)lay.sheet_w;
        const float v1 = v0 + lay.cell_h / (float)lay.sheet_h;

        const Chase& c = snap.chases[k];
        const bool checked = is_checked(c.chase_id);
        const ImVec2 cell_min = ImGui::GetCursorScreenPos();
        ImGui::Image(tex, ImVec2(draw_w, draw_h), ImVec2(u0, v0),
                     ImVec2(u1, v1));
        // A cell that won't be built goes fully black and says so. A
        // half-dimmed preview still animates, which reads as "included
        // but darker" at a glance across a grid; black and labelled
        // cannot be misread. (This ImGui build's Image() takes no tint
        // argument, hence the overlay.)
        if (!checked) {
            const ImVec2 cell_max(cell_min.x + draw_w, cell_min.y + draw_h);
            ImDrawList* dl = ImGui::GetWindowDrawList();
            dl->AddRectFilled(cell_min, cell_max, IM_COL32(0, 0, 0, 255));
            const char* label = "DISABLED";
            const ImVec2 tsz = ImGui::CalcTextSize(label);
            dl->AddText(ImVec2(cell_min.x + (draw_w - tsz.x) * 0.5f,
                               cell_min.y + (draw_h - tsz.y) * 0.5f),
                        IM_COL32(150, 150, 155, 255), label);
        }
        if (ImGui::IsItemClicked()) {
            // Jump to that chase's own tab for the full-size view.
            state->active_chase_index = k;
            state->want_focus_chase_index = k;
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("%s\nClick to open this chase.", c.name.c_str());
        }

        // This cell's own transport. Chases in a set run different
        // lengths, so each preview scrubs on its own clock.
        {
            float total = 0.f;
            {
                std::lock_guard<std::mutex> lk(state->mu);
                if (k < (int)state->chases.size()) {
                    total = ChaseTotalFrames(state->chases[k], *state, fps);
                }
            }
            if (total < 1.f) total = 1.f;
            const bool playing = is_playing(c.chase_id);
            if (ImGui::SmallButton(playing ? "||" : "|>")) {
                set_playing(c.chase_id, !playing);
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("%s this preview (%.1f s)",
                                  playing ? "Pause" : "Play",
                                  total / fps);
            }
            ImGui::SameLine();
            float t = playhead_of(c.chase_id);
            const float scrub_w = (draw_w - 34.f > 90.f) ? draw_w - 34.f : 90.f;
            // -/+ step one frame, so a hit can be inspected frame by
            // frame; double-click types an exact frame.
            if (CellSlider("scrub", t, 0.f, total, "%.0f f", 1.f, 0.f,
                           scrub_w)) {
                set_playing(c.chase_id, false);
                playhead_of(c.chase_id) = t;
            }
        }

        bool ck = checked;
        if (ImGui::Checkbox("##build", &ck)) {
            if (ck) {
                for (auto it = state->sheet_unchecked.begin();
                     it != state->sheet_unchecked.end(); ++it) {
                    if (*it == c.chase_id) {
                        state->sheet_unchecked.erase(it);
                        break;
                    }
                }
            } else {
                state->sheet_unchecked.push_back(c.chase_id);
            }
        }
        ImGui::SameLine();
        ImVec4 col = ImColor(ColorForId(c.chase_id)).Value;
        ImGui::TextColored(col, "%s", c.name.c_str());
        // Delete without hunting for the tab's small X: same confirm
        // modal (drawn after the tab bar), armed the same way.
        {
            const char* del = "Delete";
            const float del_w = ImGui::CalcTextSize(del).x +
                                ImGui::GetStyle().FramePadding.x * 2.f;
            ImGui::SameLine();
            const float right = cell_min.x + draw_w - del_w;
            if (ImGui::GetCursorScreenPos().x < right)
                ImGui::SetCursorScreenPos(
                    ImVec2(right, ImGui::GetCursorScreenPos().y));
            ImGui::PushStyleColor(ImGuiCol_Button,
                                  ImVec4(0.62f, 0.16f, 0.16f, 1.f));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered,
                                  ImVec4(0.78f, 0.22f, 0.22f, 1.f));
            ImGui::PushStyleColor(ImGuiCol_ButtonActive,
                                  ImVec4(0.90f, 0.28f, 0.28f, 1.f));
            if (ImGui::SmallButton(del)) state->chase_pending_close_index = k;
            ImGui::PopStyleColor(3);
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("Delete \"%s\" (asks first).", c.name.c_str());
        }

        // Per-chase tweaks, right under the preview, so a pass over a
        // generated set doesn't mean opening each one. Which controls
        // appear depends on the chase: a sweep and a Random scatter
        // don't have the same knobs. Names match the chase editor —
        // this is a shortcut to it, not a second vocabulary.
        {
            int loop_now = 0;
            int hits = 0;
            {
                std::lock_guard<std::mutex> lk(state->mu);
                if (k < (int)state->chases.size()) {
                    const Chase& rc = state->chases[k];
                    loop_now = ChaseLoopFrames(rc, *state, fps);
                    hits = rc.random_scatter ? (int)rc.scatter.size()
                                             : (int)rc.stages.size();
                }
            }
            const float ctl_w = (draw_w - 70.f > 90.f) ? draw_w - 70.f : 90.f;

            // The hit envelope, straight off Noah's Kbar buttons. Same
            // four choices in the same words, so picking a hit here
            // means the same thing it means there.
            const bool chunked = (!c.random_scatter && c.desired_stage_count > 0);
            {
                int hit = NearestHitPreset(c.timing);
                const char* hit_names[kHitPresetCount];
                for (int hi = 0; hi < kHitPresetCount; ++hi) {
                    hit_names[hi] = kHitPresets[hi].name;
                }
                ImGui::SetNextItemWidth(ctl_w);
                if (ImGui::Combo("##hit", &hit, hit_names, kHitPresetCount)) {
                    std::lock_guard<std::mutex> lk(state->mu);
                    if (k < (int)state->chases.size()) {
                        Chase& rc = state->chases[k];
                        ApplyHitPreset(rc.timing, hit);
                        if (IsLoopingSweep(rc) && !SessionAnimates(*state)) {
                            // A sweep's offset always follows the hit:
                            // back to that hit's default (David,
                            // 2026-12-10), so the team stays consistent.
                            rc.timing.step_duration =
                                DefaultSweepOffset(rc.timing);
                        } else if (!rc.random_scatter && rc.desired_stage_count > 0) {
                            // The spacing is its own knob, so a tweaked
                            // one survives a hit change. Only clamp it:
                            // spacing longer than the hit would leave
                            // the scene dark between chunks.
                            if (rc.timing.step_duration > rc.timing.duration)
                                rc.timing.step_duration = rc.timing.duration;
                        }
                        // A longer hit changes how much is lit, so the
                        // density that was right for the old one is not
                        // right for the new one.
                        if (rc.random_scatter) {
                            const int n = CountEligibleLights(*state,
                                                              rc.tag_filter);
                            const float lit = ScatterLightsOn(
                                rc.scatter_density, n, loop_now,
                                kHitPresets[hit].duration);
                            (void)lit;
                            RegenerateScatter(rc, *state, fps);
                        }
                    }
                }
                if (ImGui::IsItemHovered()) {
                    ImGui::SetTooltip(
                        "How long one light stays lit, and its shape.\n"
                        "The short hits punch and decay; the long ones\n"
                        "rise and fall evenly.");
                }
            }

            if (c.random_scatter) {
                // Random's one knob: how many lights are lit at any
                // instant. It sets how many COPIES of each light get
                // scattered across the loop — the arithmetic that used
                // to be done by hand, differently for every scene size.
                const int n_lights = CountEligibleLights(*state, c.tag_filter);
                float want = ScatterLightsOn(c.scatter_density, n_lights,
                                             loop_now, c.timing.duration);
                // This knob is QUANTIZED and the slider has to admit
                // it. What actually gets placed is a whole number of
                // SLOTS across the loop, and one slot is worth
                // hit/loop lights lit — 0.1 at Hit 30 over 10 s, 0.3 at
                // Hit 90. Stepping in tenths regardless just rounded
                // back to where it started on a long hit. Step by the
                // real quantum, so every press moves by exactly one
                // slot.
                const float quantum =
                    (loop_now > 0) ? (c.timing.duration / (float)loop_now)
                                   : 1.f;
                auto on_grid = [&](float lit) {
                    const long m = std::lround(lit / quantum);
                    return quantum * static_cast<float>(m < 1 ? 1 : m);
                };
                float hi_lit = on_grid(quantum * n_lights * 25.f);
                if (hi_lit > 40.f) hi_lit = on_grid(40.f);
                const float lo_lit = on_grid(0.5f);
                if (hi_lit < lo_lit) hi_lit = lo_lit;
                const float def_lit = on_grid(kDefaultLightsOn);
                if (want < lo_lit) want = lo_lit;
                if (CellSlider("lightson", want, lo_lit, hi_lit, "%.1f lit",
                               quantum, def_lit, ctl_w)) {
                    std::lock_guard<std::mutex> lk(state->mu);
                    if (k < (int)state->chases.size()) {
                        Chase& rc = state->chases[k];
                        rc.scatter_density =
                            DensityForLightsOn(want, n_lights, loop_now,
                                               rc.timing.duration);
                        RegenerateScatter(rc, *state, fps);
                    }
                }
                if (ImGui::IsItemHovered()) {
                    // Below one copy of everything, some lights don't
                    // fire at all. Say which, and how many — going that
                    // sparse is a real choice, not a rounding artefact.
                    const long slots = std::lround(
                        (double)n_lights * c.scatter_density);
                    const int firing = (int)((slots < n_lights) ? slots
                                                                : n_lights);
                    if (firing < n_lights) {
                        ImGui::SetTooltip(
                            "How many lights are lit at any instant.\n"
                            "%d of %d lights fire this loop; the rest\n"
                            "stay dark. Steps of %.1f (one slot, at a\n"
                            "%.0f-frame hit over %d frames).",
                            firing, n_lights, quantum,
                            c.timing.duration, loop_now);
                    } else {
                        ImGui::SetTooltip(
                            "How many lights are lit at any instant.\n"
                            "All %d fire, %.2f times each. Steps of %.1f\n"
                            "(one slot, at a %.0f-frame hit over %d\n"
                            "frames).",
                            n_lights, c.scatter_density, quantum,
                            c.timing.duration, loop_now);
                    }
                }
                ImGui::SameLine();
                if (ImGui::SmallButton("Reseed")) {
                    std::random_device rd;
                    std::lock_guard<std::mutex> lk(state->mu);
                    if (k < (int)state->chases.size()) {
                        state->chases[k].random_seed = rd();
                        RegenerateScatter(state->chases[k], *state, fps);
                    }
                }
            } else if (!c.manual_stages) {
                // A sweep's one knob: how long the whole clip runs. The
                // stagger between lights follows from it. A chunked
                // chase has no such knob — its hit is derived from the
                // step so the chunks overlap.
                if (chunked) {
                    // No chunk-count knob here: a 3 Step is three
                    // chunks, always. The Advanced editor still has
                    // Chunks for anything else that groups lights.
                    //
                    // When the next chunk fires, in frames after the
                    // one before. Its own knob, defaulting to
                    // kDefaultChunkStepFrames and independent of the
                    // hit: earlier piles the chunks up, later spreads
                    // them out. The range stops at the end of the hit,
                    // because past that the scene would go dark
                    // between chunks.
                    float trig = c.timing.step_duration;
                    if (CellSlider("trigger", trig, 1.f, c.timing.duration,
                                   "next after %.0f f", 1.f,
                                   kDefaultChunkStepFrames, ctl_w)) {
                        std::lock_guard<std::mutex> lk(state->mu);
                        if (k < (int)state->chases.size()) {
                            state->chases[k].timing.step_duration = trig;
                        }
                    }
                    if (ImGui::IsItemHovered()) {
                        ImGui::SetTooltip(
                            "When the next chunk fires, in frames after\n"
                            "the one before. Earlier piles them up,\n"
                            "later spreads them out. The hit is %.0f f\n"
                            "long, so past that the scene goes dark\n"
                            "between chunks.", c.timing.duration);
                    }
                    // Each tag starts its own 3 Step on a chosen beat;
                    // this rerolls those starts. The choice is balanced
                    // by brightness and position, so a reroll moves
                    // between good answers, not to a random one.
                    if (ImGui::SmallButton("Reseed")) {
                        std::random_device rd;
                        std::lock_guard<std::mutex> lk(state->mu);
                        if (k < (int)state->chases.size()) {
                            Chase& rc = state->chases[k];
                            rc.random_seed = rd();
                            RegenerateChaseStages(rc, *state,
                                                  rc.desired_stage_count);
                        }
                    }
                    if (ImGui::IsItemHovered()) {
                        ImGui::SetTooltip(
                            "Which beat each tag starts its own\n"
                            "3 Step on. Kept balanced either way.");
                    }
                } else if (IsLoopingSweep(c) && !SessionAnimates(*state)) {
                    // A looping sweep's one knob: frames until the next
                    // light fires. The loop is stages * offset, so the
                    // same offset reads the same on 8 lights or 80.
                    // Whole frames, 1 .. 75% of the hit.
                    float off = c.timing.step_duration;
                    const float off_max = SweepOffsetMax(c.timing.duration);
                    const float off_def = DefaultSweepOffset(c.timing);
                    if (CellSlider("offset", off, 1.f, off_max,
                                   "next after %.0f f", 1.f, off_def, ctl_w)) {
                        std::lock_guard<std::mutex> lk(state->mu);
                        if (k < (int)state->chases.size()) {
                            Chase& rc = state->chases[k];
                            rc.timing.step_duration =
                                ClampSweepOffset(off, rc.timing.duration);
                        }
                    }
                    if (ImGui::IsItemHovered()) {
                        const int n_st = (int)c.stages.size();
                        ImGui::SetTooltip(
                            "Frames until the next light fires.\n"
                            "Loop: %d stages x %.0f f = %d f (%.1f s),\n"
                            "seamless. %.0f f is this hit's default;\n"
                            "changing the hit resets it. Max %.0f f.",
                            n_st, c.timing.step_duration, loop_now,
                            loop_now / (fps > 1.f ? fps : 30.f),
                            off_def, off_max);
                    }
                } else if (loop_now <= 0) {
                    const int n_st = (int)c.stages.size();
                    float clip = ((n_st > 1 ? n_st - 1 : 1) *
                                  c.timing.step_duration + c.timing.duration)
                                 / (fps > 1.f ? fps : 30.f);
                    if (CellSlider("clip", clip, 0.5f, 30.f, "%.1f s long",
                                   0.5f, kDefaultSweepSeconds, ctl_w)) {
                        std::lock_guard<std::mutex> lk(state->mu);
                        if (k < (int)state->chases.size()) {
                            Chase& rc = state->chases[k];
                            rc.timing = FitSweepTiming((int)rc.stages.size(),
                                                       0, rc.loop_cycles, fps,
                                                       rc.timing, clip);
                        }
                    }
                    if (ImGui::IsItemHovered()) {
                        ImGui::SetTooltip(
                            "How long the whole chase takes, end to end.\n"
                            "Adding lights tightens the spacing rather\n"
                            "than making the chase longer.");
                    }
                } else {
                    ImGui::TextDisabled("%.1f s (the scene's loop)",
                                        loop_now / (fps > 1.f ? fps : 30.f));
                }

                // Which measure of "where a light is" drives the order.
                const bool y_axis = (c.sort_mode == SortMode::CentroidY ||
                                     c.sort_mode == SortMode::HotspotY ||
                                     c.sort_mode == SortMode::PeakY);
                int basis = 1;
                if (c.sort_mode == SortMode::CentroidX ||
                    c.sort_mode == SortMode::CentroidY) basis = 0;
                else if (c.sort_mode == SortMode::PeakX ||
                         c.sort_mode == SortMode::PeakY) basis = 2;
                static const char* kBasis[] = { "Centroid", "Hotspot", "Peak" };
                const bool spatial =
                    (c.sort_mode == SortMode::CentroidX ||
                     c.sort_mode == SortMode::CentroidY ||
                     c.sort_mode == SortMode::HotspotX ||
                     c.sort_mode == SortMode::HotspotY ||
                     c.sort_mode == SortMode::PeakX ||
                     c.sort_mode == SortMode::PeakY);
                if (spatial) {
                    ImGui::SetNextItemWidth(ctl_w);
                    if (ImGui::Combo("##basis", &basis, kBasis, 3)) {
                        const SortMode want_mode =
                            (basis == 0) ? (y_axis ? SortMode::CentroidY
                                                   : SortMode::CentroidX)
                          : (basis == 1) ? (y_axis ? SortMode::HotspotY
                                                   : SortMode::HotspotX)
                                         : (y_axis ? SortMode::PeakY
                                                   : SortMode::PeakX);
                        std::lock_guard<std::mutex> lk(state->mu);
                        if (k < (int)state->chases.size()) {
                            Chase& rc = state->chases[k];
                            rc.sort_mode = want_mode;
                            RegenerateChaseStages(rc, *state,
                                                  rc.desired_stage_count);
                        }
                    }
                    if (ImGui::IsItemHovered()) {
                        ImGui::SetTooltip(
                            "Where a light counts as being:\n"
                            "its whole spread, its bright core, or\n"
                            "its single brightest pixel.");
                    }
                }
            }
        }

        ImGui::PopID();
        ImGui::EndGroup();
    }

    // Over the first cell, so it sits on the picture itself.
    DrawFpsBadge(sheet_origin, fps);

    ImGui::Spacing();
    ImGui::Separator();
    int n_checked = 0;
    for (const auto& c : snap.chases) if (is_checked(c.chase_id)) ++n_checked;
    ImGui::BeginDisabled(n_checked == 0);
    if (ImGui::Button("Build checked in AE", ImVec2(180.f, 0.f))) {
        std::lock_guard<std::mutex> lk(state->mu);
        state->build_queue.clear();
        for (int i = 0; i < (int)state->chases.size(); ++i) {
            if (is_checked(state->chases[i].chase_id)) {
                state->build_queue.push_back(i);
            }
        }
        state->want_build_queue = !state->build_queue.empty();
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::TextDisabled("%d of %d chase%s selected", n_checked,
                        (int)snap.chases.size(),
                        snap.chases.size() == 1 ? "" : "s");
    (void)panel_w;
}

// The export name prompt. Every route into the builder comes through
// here, so a comp can never be created without the artist seeing the
// name it will get.
void DrawExportPrefixDialog(PanelState* state, const FrameSnapshot& snap)
{
    if (state->export_pending_index == -2) return;

    static char prefix_buf[128];
    if (ImGui::IsPopupOpen("export_prefix") == false) {
        // Opening: prefill with the last prefix used, or the AE project
        // name, which is what it usually wants to be.
        std::string seed = state->export_prefix;
        if (seed.empty()) seed = snap.ae_project_name;
        std::snprintf(prefix_buf, sizeof(prefix_buf), "%s", seed.c_str());
        state->export_focus_field = true;
        ImGui::OpenPopup("export_prefix");
    }
    if (!ImGui::BeginPopupModal("export_prefix", nullptr,
                                ImGuiWindowFlags_AlwaysAutoResize)) {
        return;
    }

    const bool all = (state->export_pending_index == -1);
    ImGui::TextUnformatted("Name prefix for the comps:");
    ImGui::SetNextItemWidth(320.f);
    // Focus the field ONCE, as the dialog opens. Calling this every
    // frame re-grabs focus every frame, which ate the mouse-down on the
    // Export button — the only way out was the Enter key.
    if (state->export_focus_field) {
        ImGui::SetKeyboardFocusHere();
        state->export_focus_field = false;
    }
    const bool entered = ImGui::InputText(
        "##prefix", prefix_buf, sizeof(prefix_buf),
        ImGuiInputTextFlags_EnterReturnsTrue);

    // Show the actual name that will come out, built the same way the
    // builder builds it — a prefix that reads fine can still produce a
    // name the artist didn't expect.
    std::string sample_chase = "LR";
    if (!all && state->export_pending_index >= 0 &&
        state->export_pending_index < (int)snap.chases.size()) {
        sample_chase = CompactExportName(
            snap.chases[state->export_pending_index].name);
    } else if (!snap.chases.empty()) {
        sample_chase = CompactExportName(snap.chases[0].name);
    }
    // No separator between the artist's prefix and the chase: David's
    // convention is "USC_Curtains3StepChase_v1". The prefix already
    // carries whatever underscores it wants.
    std::string base = prefix_buf;
    base += sample_chase;

    ImGui::Spacing();
    ImGui::TextDisabled("Comps will be named:");
    if (state->export_split_groups) {
        ImGui::Text("  %s<Group>_v1", base.c_str());
        ImGui::Text("  %s_v1", base.c_str());
        ImGui::TextDisabled("  (one per lightgroup, plus the assemble comp)");
    } else {
        ImGui::Text("  %s_v1", base.c_str());
    }
    ImGui::TextDisabled("Rebuilding bumps the version; nothing is "
                        "overwritten.");

    ImGui::Spacing();
    ImGui::Checkbox("Split Lightgroups on Export",
                    &state->export_split_groups);

    ImGui::Spacing();
    const bool go = ImGui::Button(all ? "Export all" : "Export",
                                 ImVec2(130.f, 0.f)) || entered;
    if (go) {
        {
            std::lock_guard<std::mutex> lk(state->mu);
            state->export_prefix = prefix_buf;
        }
        if (all) {
            state->want_build_all_chases = true;
        } else {
            state->want_build_chase_index = state->export_pending_index;
        }
        state->export_pending_index = -2;
        ImGui::CloseCurrentPopup();
    }
    ImGui::SameLine();
    if (ImGui::Button("Cancel", ImVec2(130.f, 0.f))) {
        state->export_pending_index = -2;
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
}

void DrawSessionToolbar(PanelState* state, const FrameSnapshot& snap)
{
    // Back to a blank panel. Confirmed, because it throws away every
    // chase and there is no undo across it.
    if (ImGui::Button("New session")) {
        ImGui::OpenPopup("New session?");
    }
    if (ImGui::BeginPopupModal("New session?", nullptr,
                               ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::TextUnformatted("Clear everything and start over?");
        ImGui::Spacing();
        ImGui::TextDisabled("%d source%s, %d chase%s and every tag, bind\n"
                            "and exclusion will be discarded. Undo does\n"
                            "not reach back past this.",
                            (int)snap.source_summaries.size(),
                            snap.source_summaries.size() == 1 ? "" : "s",
                            (int)snap.chases.size(),
                            snap.chases.size() == 1 ? "" : "s");
        if (snap.session_save_path.empty() && !snap.chases.empty()) {
            ImGui::Spacing();
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.f, 0.62f, 0.18f, 1.f));
            ImGui::TextUnformatted("This session has never been saved.");
            ImGui::PopStyleColor();
        }
        ImGui::Spacing();
        if (ImGui::Button("Start over", ImVec2(120.f, 0.f))) {
            session_io::NewSession(state);
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel", ImVec2(120.f, 0.f))) {
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
    ImGui::SameLine();
    // The AE project is the store; these two are export and import.
    if (ImGui::Button("Export file")) state->want_save_session = true;
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("Write a .chasemaker.json. The session already\n"
                          "travels inside the .aep - this is for moving\n"
                          "a setup to another project, or as a backup.");
    }
    ImGui::SameLine();
    if (ImGui::Button("Import file")) state->want_load_session = true;
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("Replace this session with one from a\n"
                          ".chasemaker.json file.");
    }
    ImGui::SameLine();
    if (!snap.project_store_status.empty()) {
        ImGui::TextDisabled("%s", snap.project_store_status.c_str());
    } else if (!snap.session_save_path.empty()) {
        ImGui::TextDisabled("File: %s",
                            Basename(snap.session_save_path).c_str());
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("%s", snap.session_save_path.c_str());
    }
    ImGui::SameLine(0.f, 20.f);
    // Generate chases is deliberately NOT here — it lives in the
    // Sources tab, beside the include/exclude controls it depends on.
    // Two copies also meant generating from a toolbar that draws before
    // the tab bar, mutating the chase list mid-frame under whichever
    // tab was already drawing against the frame's snapshot.
    ImGui::BeginDisabled(snap.chases.empty());
    if (ImGui::Button("Build all chases")) {
        state->export_pending_index = -1;          // -1 = every chase
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("Run the dumb-comps builder for every chase\n"
                          "in this session, except chases unchecked in\n"
                          "the Review tab. One AE undo step covers\n"
                          "the whole build.");
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::Checkbox("Split Lightgroups on Export",
                    &state->export_split_groups);
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip(
            "One comp per lightgroup —\n"
            "  USC_CurtainsLRSpotLights_v1\n"
            "plus an assemble comp that stacks them with Lighten:\n"
            "  USC_CurtainsLR_v1\n"
            "Export only. The chases themselves are unchanged.");
    }
    {
        std::string status;
        bool exrdemux_missing = false;
        {
            std::lock_guard<std::mutex> lk(state->mu);
            status = state->last_build_status;
            exrdemux_missing = state->last_build_exrdemux_missing;
        }
        if (exrdemux_missing) {
            // Comps DID build — but without EXRDemux they render
            // wrong. Loud, actionable, points at the Save button
            // that's right above this line.
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.62f, 0.18f, 1.f));
            ImGui::TextWrapped(
                "EXRDemux not installed: the comps were created, but the "
                "light layers have NO hash-driven selection and will "
                "render wrong. Click \"Save session\" above, install "
                "\"tdcarney EXRDemux\", restart AE, then \"Load session\" "
                "and Build again. (%s)", status.c_str());
            ImGui::PopStyleColor();
        } else if (!status.empty()) {
            ImGui::SameLine();
            ImGui::TextDisabled("%s", status.c_str());
        }
    }
}

} // namespace

void RenderFrame(PanelState* state, float w, float h, void* host_view,
                 const char* backend_label)
{
    if (!state) return;
    (void)host_view;
    if (w < 1.f) w = 1.f;
    if (h < 1.f) h = 1.f;

    // Drain the scan queue (Rescan all, multi-file drops, multi-select
    // Project-panel adds) one source at a time, whatever tab is shown.
    // StartScan refuses re-entry while another scan is in flight, so
    // wait for the current scan to finish before kicking the next.
    if (!state->scanning.load()) {
        PanelState::PendingRescan p;
        bool have = false;
        {
            std::lock_guard<std::mutex> lk(state->mu);
            if (!state->pending_rescans.empty()) {
                p = state->pending_rescans.front();
                state->pending_rescans.erase(
                    state->pending_rescans.begin());
                have = true;
            }
        }
        if (have) {
            exr_scan::AddSourcePath(p.path, state, /*append=*/true,
                                    p.id, p.frame, p.hint);
        }
    }

    // Keyboard shortcuts must run BEFORE we capture the frame's snap
    // so an undo this frame surfaces in the panel immediately. Skip
    // while an InputText has focus so Ctrl+Z inside a text field
    // (where the user expects text-edit undo) isn't hijacked.
    {
        const ImGuiIO& io = ImGui::GetIO();
        const bool typing = io.WantTextInput;
        if (io.KeyCtrl && !typing) {
            std::lock_guard<std::mutex> lk(state->mu);
            if (ImGui::IsKeyPressed(ImGuiKey_Z, false)) {
                if (io.KeyShift) PerformRedo(*state);
                else             PerformUndo(*state);
            } else if (ImGui::IsKeyPressed(ImGuiKey_Y, false)) {
                PerformRedo(*state);
            }
        }
    }

    ImGui::SetNextWindowPos(ImVec2(0, 0));
    ImGui::SetNextWindowSize(ImVec2(w, h));
    ImGui::Begin("ChaseMakerRoot", nullptr,
        ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
        ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse |
        ImGuiWindowFlags_NoBringToFrontOnFocus);

    // Spacebar play/pause — only when our panel hierarchy is focused
    // and no text input is active (so typing a space in a name field
    // doesn't toggle preview). Routes to the staging preview or the
    // chase preview based on the active tab.
    {
        const ImGuiIO& io = ImGui::GetIO();
        const bool window_focused =
            ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);
        if (window_focused && !io.WantTextInput &&
            ImGui::IsKeyPressed(ImGuiKey_Space, false))
        {
            if (state->active_tab == PanelTab::Staging) {
                state->preview_playing = !state->preview_playing;
                state->preview_accum_ms = 0.f;
            } else if (state->active_tab == PanelTab::Chase) {
                state->chase_preview_playing = !state->chase_preview_playing;
            } else if (state->active_tab == PanelTab::Review) {
                // Spacebar is pause-all / play-all; individual cells
                // keep their own buttons.
                state->sheet_all_paused = !state->sheet_all_paused;
                state->sheet_paused_ids.clear();
                if (state->sheet_all_paused) {
                    std::lock_guard<std::mutex> lk(state->mu);
                    for (const auto& c : state->chases) {
                        state->sheet_paused_ids.push_back(c.chase_id);
                    }
                }
            }
        }
    }

    FrameSnapshot snap = TakeSnapshot(state);

    // Team "out of date" check: a full-width red (out of date / kept
    // back) or amber (test build) bar at the very top; when current,
    // just the version in the grey info line below.
    version_check::Begin();
    const version_check::Line ver = version_check::Get();
    if (ver.level != version_check::Level::Quiet) {
        const ImVec4 bg = ver.level == version_check::Level::Alert
            ? ImVec4(0.78f, 0.10f, 0.10f, 1.f)
            : ImVec4(0.85f, 0.55f, 0.05f, 1.f);
        const ImVec2 p0 = ImGui::GetCursorScreenPos();
        const float bar_h = ImGui::GetTextLineHeight() + 10.f;
        ImGui::GetWindowDrawList()->AddRectFilled(
            p0, ImVec2(p0.x + ImGui::GetContentRegionAvail().x, p0.y + bar_h),
            ImGui::GetColorU32(bg), 3.f);
        ImGui::SetCursorScreenPos(ImVec2(p0.x + 8.f, p0.y + 5.f));
        ImGui::TextColored(ImVec4(1.f, 1.f, 1.f, 1.f), "%s", ver.text.c_str());
        ImGui::SetCursorScreenPos(ImVec2(p0.x, p0.y + bar_h + 4.f));
        ImGui::Dummy(ImVec2(0.f, 0.f));
    }

    DrawSessionToolbar(state, snap);
    ImGui::Separator();
    ImGui::TextDisabled("%s  •  Panel: %.0f x %.0f  •  %s",
                        ver.level == version_check::Level::Quiet
                            ? ver.text.c_str() : "ChaseMaker",
                        w, h, backend_label ? backend_label : "");
    ImGui::Spacing();

    // Tab bar: Sources | Staging | chase tabs... | +
    // NOT AutoSelectNewTabs. Generating a pack creates five chase tabs,
    // and auto-select dropped you on the last of them — over the top of
    // the Review tab the generate step explicitly asked for, since the
    // chase tabs are built after it. Easy mode has to work without ever
    // opening a chase tab, so selection is only ever explicit now:
    // want_tab for the fixed tabs, want_focus_chase_index for a chase.
    if (ImGui::BeginTabBar("CMTabBar", ImGuiTabBarFlags_FittingPolicyScroll))
    {
        // A tab another part of the UI asked to open (the Review tab's
        // "Lights & scope" button). ImGui owns tab selection, so it is
        // applied as a flag on the tab itself.
        auto tab_flags = [&](PanelTab which) -> ImGuiTabItemFlags {
            if (state->want_tab != (int)which) return 0;
            state->want_tab = -1;
            return ImGuiTabItemFlags_SetSelected;
        };
        if (ImGui::BeginTabItem("Sources", nullptr,
                                tab_flags(PanelTab::Sources))) {
            state->active_tab = PanelTab::Sources;
            DrawSourcesTab(state, snap);
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Staging", nullptr,
                                tab_flags(PanelTab::Staging))) {
            state->active_tab = PanelTab::Staging;
            DrawStagingTab(state, snap, w, h);
            ImGui::EndTabItem();
        }
        if (!snap.chases.empty()) {
            // Generating asks for this tab. That request can land in
            // the SAME frame the Sources tab generated in, so both tabs
            // draw once — which is exactly why the cell loop below
            // clamps to the snapshot rather than trusting the sheet's
            // own count. If there were no chases at all a moment ago,
            // this tab doesn't exist yet and the request simply waits
            // for the next frame.
            if (ImGui::BeginTabItem("Review", nullptr,
                                    tab_flags(PanelTab::Review))) {
                state->active_tab = PanelTab::Review;
                DrawReviewTab(state, snap, w);
                ImGui::EndTabItem();
            }
        }
        for (int ci = 0; ci < (int)snap.chases.size(); ++ci) {
            char label[160];
            std::snprintf(label, sizeof(label), "%s###chase_%u",
                          snap.chases[ci].name.c_str(),
                          snap.chases[ci].chase_id);
            // Tint each chase tab with its own stable color so the
            // chase tabs read as a distinct group from Sources /
            // Staging (which keep the default theme) and from each
            // other. Same ColorForId palette as binds/tags.
            ImVec4 base = ImColor(ColorForId(snap.chases[ci].chase_id)).Value;
            auto tint = [&](float a) { return ImVec4(base.x, base.y,
                                                     base.z, a); };
            ImGui::PushStyleColor(ImGuiCol_Tab,                tint(0.40f));
            ImGui::PushStyleColor(ImGuiCol_TabHovered,         tint(0.80f));
            ImGui::PushStyleColor(ImGuiCol_TabSelected,        tint(0.70f));
            ImGui::PushStyleColor(ImGuiCol_TabDimmed,          tint(0.28f));
            ImGui::PushStyleColor(ImGuiCol_TabDimmedSelected,  tint(0.50f));
            bool open = true;
            ImGuiTabItemFlags tflags = ImGuiTabItemFlags_None;
            if (state->want_focus_chase_index == ci) {
                tflags |= ImGuiTabItemFlags_SetSelected;
                state->want_focus_chase_index = -1;
            }
            const bool visible = ImGui::BeginTabItem(label, &open, tflags);
            ImGui::PopStyleColor(5);
            if (visible) {
                state->active_tab = PanelTab::Chase;
                state->active_chase_index = ci;
                DrawChaseTab(state, snap, ci, w, h);
                ImGui::EndTabItem();
            }
            // Close (X) doesn't delete outright — it arms the
            // confirmation modal drawn after the tab bar.
            if (!open) state->chase_pending_close_index = ci;
        }
        if (ImGui::TabItemButton("+", ImGuiTabItemFlags_Trailing |
                                       ImGuiTabItemFlags_NoTooltip))
        {
            std::lock_guard<std::mutex> lk(state->mu);
            Chase nc;
            nc.chase_id = state->next_chase_id++;
            nc.name = "New chase";
            nc.timing = state->default_timing;
            state->chases.push_back(nc);
            state->active_chase_index = (int)state->chases.size() - 1;
            // "+" is an explicit request for that chase's tab, and now
            // has to say so: nothing auto-selects a new tab any more.
            state->want_focus_chase_index = state->active_chase_index;
            state->active_tab = PanelTab::Chase;
            state->chase_in_wizard = true;
            // Reset wizard form
            state->wizard_template_index = 0;
            state->wizard_tag_filter.clear();
            state->wizard_step_duration = state->default_timing.step_duration;
            state->wizard_hit_duration = state->default_timing.duration;
        }
        ImGui::EndTabBar();
    }

    // ---- Chase delete confirmation (armed by a tab's close X) ----
    // The export name prompt, drawn after the tab bar so it can be
    // armed from the toolbar or from inside any chase tab.
    DrawExportPrefixDialog(state, snap);

    if (state->chase_pending_close_index >= 0) {
        ImGui::OpenPopup("confirm_delete_chase");
    }
    if (ImGui::BeginPopupModal("confirm_delete_chase", nullptr,
                               ImGuiWindowFlags_AlwaysAutoResize))
    {
        const int idx = state->chase_pending_close_index;
        const char* nm = (idx >= 0 && idx < (int)snap.chases.size())
            ? snap.chases[idx].name.c_str() : "";
        ImGui::Text("Delete chase \"%s\"?\nThis cannot be undone.", nm);
        ImGui::Spacing();
        if (ImGui::Button("Delete", ImVec2(120.f, 0.f))) {
            {
                std::lock_guard<std::mutex> lk(state->mu);
                if (idx >= 0 && idx < (int)state->chases.size()) {
                    state->chases.erase(state->chases.begin() + idx);
                    // Deleting from Review can remove a chase left of
                    // the active one; keep the active chase selected.
                    if (state->active_chase_index > idx)
                        --state->active_chase_index;
                    if (state->active_chase_index >=
                        (int)state->chases.size())
                    {
                        state->active_chase_index = -1;
                    }
                    if (state->chases.empty()) {
                        state->active_tab = PanelTab::Staging;
                    }
                }
            }
            state->chase_pending_close_index = -1;
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel", ImVec2(120.f, 0.f))) {
            state->chase_pending_close_index = -1;
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }

    ImGui::End();

    if (!snap.layers.empty()) {
        PublishInclusionChanges(state, snap.layers);
    }

    // ---- Auto-snapshot for undo ----
    // Once per "no widget actively held" frame, compare the current
    // authoring state to the previous stable snapshot. If something
    // changed (a slider deactivated, a button click resolved, a drag
    // released), push the prior state onto the undo stack so Ctrl+Z
    // takes us back to where we were just before this change.
    if (!ImGui::IsAnyItemActive()) {
        std::lock_guard<std::mutex> lk(state->mu);
        UndoSnapshot cur = CaptureUndoSnapshot(*state);
        if (state->has_last_stable) {
            if (!(state->last_stable == cur)) {
                state->undo_stack.push_back(state->last_stable);
                if (state->undo_stack.size() > kMaxUndoStack) {
                    state->undo_stack.erase(state->undo_stack.begin());
                }
                state->redo_stack.clear();
                // The same signal drives writing the session back into
                // the .aep — one "something the artist authored just
                // changed" detector rather than two that can disagree.
                state->session_dirty = true;
                state->session_dirty_ticks = 0;
            }
        }
        state->last_stable = std::move(cur);
        state->has_last_stable = true;
    }
}

} // namespace panel_ui
