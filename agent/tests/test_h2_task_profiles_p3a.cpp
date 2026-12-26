#include <cmath>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "petit/common/runtime/task_profile.hpp"
#include "petit/nav/bpp_map_rebuild.hpp"
#include "petit/nav/bpp_map_tuning_profile.hpp"
#include "petit/nav/woodcut_orchard.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/task_open_meteors.hpp"
#include "petit/touch_guard.hpp"
#include "petit/woodcutting_tuning_profile.hpp"
#include "tasks/woodcutting/chop_tile_ai.hpp"
#include "test_framework.hpp"

namespace {
namespace fs = std::filesystem;

bool near_eq(double a, double b, double eps = 1e-6) {
    return std::fabs(a - b) <= eps;
}

void write_text_file(const fs::path& path, const std::string& content) {
    fs::create_directories(path.parent_path());
    std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
    ofs << content;
}

struct ScopedTempDir {
    fs::path dir;
    explicit ScopedTempDir(const std::string& tag) {
        dir = fs::temp_directory_path() / ("petit_h2_p3a_" + tag);
        std::error_code ec;
        fs::remove_all(dir, ec);
        fs::create_directories(dir, ec);
    }
    ~ScopedTempDir() {
        std::error_code ec;
        fs::remove_all(dir, ec);
    }
};

class FakeClock final : public petit::IClock {
public:
    double now_s() const override { return now_; }
    void sleep_s(double seconds) override { now_ += seconds; }
    double now_ = 0.0;
};

class FakeTouchBackend final : public petit::ITouchBackend {
public:
    bool touch_down(int, int, int, int) override { return true; }
    bool touch_move(int, int, int, int) override { return true; }
    bool touch_up(int) override { return true; }
    bool click(int x, int y, int, int) override {
        if (on_click) on_click(x, y);
        return true;
    }
    bool swipe(int, int, int, int, int, int, int) override { return true; }
    std::function<void(int, int)> on_click;
};

// 统计同帧 header_roi OCR 调用次数的轻量场景桩：先主 HUD -> 点开背包落入「工具」页签 -> 切换至「消耗品」页签。
class HeaderOcrCountScene final : public petit::IFrameSource, public petit::IOcrProvider {
public:
    enum class Stage { MainHud, BagToolsTab, BagConsumablesTab };

    Stage stage = Stage::MainHud;
    int capture_seq = 0;
    std::map<int, int> header_ocr_calls_per_frame;

    petit::Result<petit::Image> capture() override {
        ++capture_seq;
        petit::Image img(1280, 720, 3);
        img.fill_bgr(40, 45, 52);
        return petit::Result<petit::Image>::success(std::move(img));
    }

    std::vector<petit::OcrHit> recognize(const petit::ImageView&, const petit::Rect& roi) override {
        // bag_header_roi 默认为 720p [840, 0, 270, 82]。
        if (roi.x == 840 && roi.y == 0 && roi.w == 270 && roi.h == 82) {
            ++header_ocr_calls_per_frame[capture_seq];
            if (stage == Stage::BagToolsTab) {
                return {petit::OcrHit{"工具", petit::Rect{860, 20, 80, 30}, 0.99}};
            }
            if (stage == Stage::BagConsumablesTab) {
                return {petit::OcrHit{"消耗品", petit::Rect{860, 20, 80, 30}, 0.99}};
            }
            return {};
        }
        // hud_entry_roi 默认为 720p [1060, 0, 220, 110]。
        if (roi.x == 1060 && roi.y == 0 && roi.w == 220 && roi.h == 110) {
            if (stage == Stage::MainHud) {
                return {petit::OcrHit{"背包", petit::Rect{1180, 36, 60, 36}, 0.99}};
            }
            return {};
        }
        return {};
    }

    void handle_click(int x, int y) {
        if (stage == Stage::MainHud && x >= 1150 && y <= 100) {
            stage = Stage::BagToolsTab;
            return;
        }
        if (stage == Stage::BagToolsTab && x >= 1180 && y >= 170 && y <= 260) {
            stage = Stage::BagConsumablesTab;
            return;
        }
        if (stage == Stage::BagConsumablesTab && x >= 1190 && y <= 60) {
            stage = Stage::MainHud;
        }
    }
};

} // namespace

PETIT_TEST(H2RepoWoodcuttingAndNavProfilesMatchDefaults) {
    using namespace petit;
    using namespace petit::nav::bpp;

    const fs::path res_dir(PETIT_REPO_RESOURCE_DIR);
    ResourceResolver rr(res_dir, fs::path{});

    // 1. 验证仓库自带 woodcutting.json 全部字段与原硬编码常量 100% 一致。
    const auto wc = load_woodcutting_tuning_profile(&rr);
    EXPECT_TRUE(wc != nullptr);
    EXPECT_TRUE(wc->has_data);
    EXPECT_EQ(wc->schema_version, 1);

    const auto& ct = wc->chop_tile;
    EXPECT_EQ(ct.task_min_area_px_720, ChopTileThresholds::kTaskMinAreaPx720);
    EXPECT_EQ(ct.task_partial_min_area_px_720, ChopTileThresholds::kTaskPartialMinAreaPx720);
    EXPECT_EQ(ct.task_partial_min_side_px_720, ChopTileThresholds::kTaskPartialMinSidePx720);
    EXPECT_TRUE(near_eq(ct.task_partial_min_fill, ChopTileThresholds::kTaskPartialMinFill));
    EXPECT_EQ(ct.task_ai_partial_min_area_px_720, ChopTileThresholds::kTaskAiPartialMinAreaPx720);
    EXPECT_EQ(ct.task_ai_partial_min_side_px_720, ChopTileThresholds::kTaskAiPartialMinSidePx720);
    EXPECT_TRUE(near_eq(ct.task_ai_partial_min_fill, ChopTileThresholds::kTaskAiPartialMinFill));
    EXPECT_EQ(ct.task_ai_trust_area_px_720, ChopTileThresholds::kTaskAiTrustAreaPx720);
    EXPECT_TRUE(near_eq(ct.task_partial_max_dy_720, ChopTileThresholds::kTaskPartialMaxDy720));
    EXPECT_TRUE(near_eq(ct.task_max_box_w_720, ChopTileThresholds::kTaskMaxBoxW720));
    EXPECT_TRUE(near_eq(ct.task_max_box_h_720, ChopTileThresholds::kTaskMaxBoxH720));
    EXPECT_TRUE(near_eq(ct.task_side_dx_min_720, ChopTileThresholds::kTaskSideDxMin720));
    EXPECT_TRUE(near_eq(ct.task_side_dx_max_720, ChopTileThresholds::kTaskSideDxMax720));
    EXPECT_EQ(ct.seen_tile_min_hits, ChopTileThresholds::kSeenTileMinHits);
    EXPECT_TRUE(near_eq(ct.opposite_pair_tol_720, ChopTileThresholds::kOppositePairTol720));
    EXPECT_TRUE(near_eq(ct.behind_reveal_min_dy_720, ChopTileThresholds::kBehindRevealMinDy720));
    EXPECT_TRUE(near_eq(ct.behind_reveal_min_dy_720, 85.0));
    EXPECT_TRUE(near_eq(ct.behind_reveal_max_dy_720, ChopTileThresholds::kBehindRevealMaxDy720));
    EXPECT_TRUE(near_eq(ct.behind_reveal_memory_guard_dy_720, ChopTileThresholds::kBehindRevealMemoryGuardDy720));
    EXPECT_TRUE(near_eq(ct.behind_reveal_line_margin_720, ChopTileThresholds::kBehindRevealLineMargin720));
    EXPECT_TRUE(near_eq(ct.behind_reveal_turn_margin_720, ChopTileThresholds::kBehindRevealTurnMargin720));
    EXPECT_TRUE(near_eq(ct.behind_reveal_clear_margin_720, ChopTileThresholds::kBehindRevealClearMargin720));
    EXPECT_TRUE(near_eq(ct.behind_reveal_twin_row_tol_720, ChopTileThresholds::kBehindRevealTwinRowTol720));
    EXPECT_TRUE(near_eq(ct.behind_reveal_max_back_s, ChopTileThresholds::kBehindRevealMaxBackS));
    EXPECT_TRUE(near_eq(ct.chop_memory_forget_ahead_dy_720, ChopTileThresholds::kChopMemoryForgetAheadDy720));
    EXPECT_TRUE(near_eq(ct.chop_memory_forget_behind_dy_720, ChopTileThresholds::kChopMemoryForgetBehindDy720));
    EXPECT_TRUE(near_eq(ct.chop_memory_match_px_720, ChopTileThresholds::kChopMemoryMatchPx720));
    EXPECT_TRUE(near_eq(ct.leg_near_px_720, ChopTileThresholds::kLegNearPx720));
    EXPECT_EQ(ct.leg_min_inlier_rows, ChopTileThresholds::kLegMinInlierRows);
    EXPECT_TRUE(near_eq(ct.leg_inlier_px_720, ChopTileThresholds::kLegInlierPx720));
    EXPECT_TRUE(near_eq(ct.whole_min_fill, 0.30));
    EXPECT_TRUE(near_eq(ct.scan_win_radius_720, 280.0));
    EXPECT_TRUE(near_eq(ct.track_match_tol_720, 48.0));
    EXPECT_EQ(ct.track_max_misses, 3);
    EXPECT_TRUE(near_eq(ct.ready_along_tol_720, 54.0));

    const auto& oc = wc->orchard;
    EXPECT_TRUE(near_eq(oc.spacing_clamp_min, 24.0));
    EXPECT_TRUE(near_eq(oc.spacing_clamp_max, 80.0));
    EXPECT_TRUE(near_eq(oc.near_target_dist, 8.0));
    EXPECT_TRUE(near_eq(oc.correctable_dist, 32.0));
    EXPECT_TRUE(near_eq(oc.fast_lane_speed_px_per_s, 55.0));
    EXPECT_EQ(oc.fast_lane_min_ms, 180);
    EXPECT_EQ(oc.fast_lane_max_ms, 1100);
    EXPECT_TRUE(near_eq(oc.same_col_dx_max, 9.0));
    EXPECT_TRUE(near_eq(oc.same_col_dy_min, 24.0));
    EXPECT_TRUE(near_eq(oc.same_col_dy_max, 46.0));
    EXPECT_TRUE(near_eq(oc.across_dy_max, 13.0));
    EXPECT_TRUE(near_eq(oc.across_dx_min, 28.0));
    EXPECT_TRUE(near_eq(oc.across_dx_max, 50.0));
    EXPECT_TRUE(near_eq(oc.realign_dist, 14.0));
    EXPECT_TRUE(near_eq(oc.brake_dist, 5.0));
    EXPECT_TRUE(near_eq(oc.brake_scale, 0.65));
    EXPECT_TRUE(near_eq(oc.max_waypoint_px, 48.0));
    EXPECT_TRUE(near_eq(oc.visible_foliage_min_score, 0.02));
    EXPECT_TRUE(near_eq(oc.visible_hsv_hue_min, 30.0));
    EXPECT_TRUE(near_eq(oc.visible_hsv_hue_max, 155.0));
    EXPECT_TRUE(near_eq(oc.visible_hsv_sat_min, 0.20));
    EXPECT_TRUE(near_eq(oc.visible_hsv_val_min, 0.15));
    EXPECT_TRUE(near_eq(oc.orange_r_minus_b_min, 26.0));
    EXPECT_TRUE(near_eq(oc.orange_r_over_g_min, 1.24));
    EXPECT_EQ(oc.map_notice_roi_720.x, 840);
    EXPECT_EQ(oc.map_notice_roi_720.y, 108);
    EXPECT_EQ(oc.map_notice_roi_720.w, 332);
    EXPECT_EQ(oc.map_notice_roi_720.h, 172);
    EXPECT_EQ(oc.map_notice_min_area, 8000);
    EXPECT_EQ(oc.nameplate_tophat_min, 55);
    EXPECT_TRUE(near_eq(oc.scene_unchanged_mad, 1.5));
    EXPECT_TRUE(near_eq(oc.scene_restored_mad, 4.0));
    EXPECT_TRUE(near_eq(oc.chop_settle_max_s, 5.0));

    // 2. 验证仓库自带 nav.json 全 8 组字段与原硬编码常量 100% 一致。
    const auto nav = load_bpp_map_tuning_profile(&rr);
    EXPECT_TRUE(nav != nullptr);
    EXPECT_TRUE(nav->has_data);
    EXPECT_EQ(nav->schema_version, 1);

    EXPECT_EQ(nav->deep_ocean.h_min, 95);
    EXPECT_EQ(nav->deep_ocean.h_max, 134);
    EXPECT_EQ(nav->deep_ocean.s_min, 45);
    EXPECT_EQ(nav->deep_ocean.v_min, 22);
    EXPECT_EQ(nav->deep_ocean.b_minus_g_min, -4);
    EXPECT_EQ(nav->deep_ocean.b_minus_r_gt, 18);

    EXPECT_EQ(nav->shallow_water.h_min, 72);
    EXPECT_EQ(nav->shallow_water.h_max, 97);
    EXPECT_EQ(nav->shallow_water.s_min, 45);
    EXPECT_EQ(nav->shallow_water.v_min, 22);
    EXPECT_EQ(nav->shallow_water.b_minus_r_min, 14);

    EXPECT_EQ(nav->edge_sea_sample.h_min, 72);
    EXPECT_EQ(nav->edge_sea_sample.h_max, 134);
    EXPECT_EQ(nav->edge_sea_sample.s_min, 40);

    EXPECT_EQ(nav->adaptive_sea_fallback.h_min, 74);
    EXPECT_EQ(nav->adaptive_sea_fallback.h_max, 136);
    EXPECT_EQ(nav->adaptive_sea_fallback.s_min_strict, 44);
    EXPECT_EQ(nav->adaptive_sea_fallback.s_min_relaxed, 40);
    EXPECT_EQ(nav->adaptive_sea_fallback.v_min, 22);
    EXPECT_EQ(nav->adaptive_sea_fallback.b_minus_r_min, 14);

    EXPECT_EQ(nav->black_bg_max_channel, 10);

    EXPECT_TRUE(near_eq(nav->fusion_costs.bridge_cov_min, 0.15));
    EXPECT_TRUE(near_eq(nav->fusion_costs.walkable_cov_min, 0.19));
    EXPECT_TRUE(near_eq(nav->fusion_costs.walkable_hv_min, -2.0));
    EXPECT_TRUE(near_eq(nav->fusion_costs.cliff_cov_min, 0.45));
    EXPECT_TRUE(near_eq(nav->fusion_costs.cliff_soft_cost, 0.8));
    EXPECT_TRUE(near_eq(nav->fusion_costs.shallow_soft_cost, 0.25));
    EXPECT_TRUE(near_eq(nav->fusion_costs.low_cov_soft_cost, 0.40));
    EXPECT_TRUE(near_eq(nav->fusion_costs.low_cov_thr, 0.50));

    EXPECT_TRUE(near_eq(nav->inland_hole_fill.hole_cov_thr, 0.25));
    EXPECT_EQ(nav->inland_hole_fill.inland_cnt_min, 6);
    EXPECT_TRUE(near_eq(nav->inland_hole_fill.inland_ratio_min, 0.40));
    EXPECT_TRUE(near_eq(nav->inland_hole_fill.dry_ring_ratio_min, 0.25));
    EXPECT_EQ(nav->inland_hole_fill.inland_holes_min, 5);
    EXPECT_TRUE(near_eq(nav->inland_hole_fill.inland_hole_ratio_min, 0.26));

    EXPECT_TRUE(near_eq(nav->chunk_lattice.peak_min_strength, 0.035));
    EXPECT_TRUE(near_eq(nav->chunk_lattice.peak_rel_thr, 0.24));
    EXPECT_TRUE(near_eq(nav->chunk_lattice.lattice_phase_tol_ratio, 0.12));
    EXPECT_TRUE(near_eq(nav->chunk_lattice.period_max, 750.0));
    EXPECT_TRUE(near_eq(nav->chunk_lattice.rim_q65_min, 0.18));
    EXPECT_TRUE(near_eq(nav->chunk_lattice.sea_thr_min, 14.0));
    EXPECT_TRUE(near_eq(nav->chunk_lattice.sea_thr_max, 30.0));
    EXPECT_TRUE(near_eq(nav->chunk_lattice.dry_iou_weight, 0.88));
    EXPECT_TRUE(near_eq(nav->chunk_lattice.nondeep_iou_weight, 0.12));
    EXPECT_TRUE(near_eq(nav->chunk_lattice.dry_iou_weight + nav->chunk_lattice.nondeep_iou_weight, 1.0));

    // 2b. 验证 nav.json 新增赶海真浅滩与沙滩车道偏置默认值与设计规格 100% 一致。
    EXPECT_TRUE(near_eq(nav->coastal_shoal.shoal_nav_y_min, -0.58));
    EXPECT_TRUE(near_eq(nav->coastal_shoal.shoal_deep_sea_inset_cells, 2.0));
    EXPECT_TRUE(near_eq(nav->coastal_shoal.shoal_sweep_lane_spacing_cells, 5.5));
    EXPECT_TRUE(near_eq(nav->coastal_shoal.beach_seaward_offset_px_720, 50.0));
    EXPECT_TRUE(near_eq(nav->coastal_shoal.beach_inland_offset_px_720, 135.0));
    EXPECT_TRUE(near_eq(nav->coastal_shoal.beach_non_preferred_half_penalty, 0.6));
    EXPECT_TRUE(near_eq(nav->coastal_shoal.grass_near_penalty_no_pickup, 2.2));
    EXPECT_TRUE(near_eq(nav->coastal_shoal.grass_deep_penalty_no_pickup, 4.0));
    EXPECT_TRUE(near_eq(nav->coastal_shoal.grass_near_penalty_with_pickup, 1.8));
    EXPECT_TRUE(near_eq(nav->coastal_shoal.grass_deep_penalty_with_pickup, 3.8));
    EXPECT_TRUE(near_eq(nav->coastal_shoal.dock_apron_penalty, 4.0));
}

PETIT_TEST(H2CoastalShoalHotfixParsingBoundsAndInvariants) {
    using namespace petit;
    using namespace petit::common;
    using namespace petit::nav::bpp;

    ScopedTempDir tmp("coastal_shoal_hotfix");
    const fs::path pi_root = tmp.dir / "pi";
    const fs::path base_file = pi_root / "resource/data/task_profiles/nav.json";
    const fs::path hotfix_file = pi_root / "hotfix/resource/data/task_profiles/nav.json";

    write_text_file(pi_root / "interface.json", R"({"interface_version":2})");
    write_text_file(base_file, R"({
        "schema_version": 1,
        "bpp_map_rebuild": {
            "coastal_shoal": {
                "shoal_nav_y_min": -0.58,
                "shoal_deep_sea_inset_cells": 2.0,
                "shoal_sweep_lane_spacing_cells": 5.5,
                "beach_seaward_offset_px_720": 50.0,
                "beach_inland_offset_px_720": 135.0
            }
        }
    })");
    // 热更层注入越界值与倒挂值（inland < seaward、grass_deep < grass_near），验证严格安全钳制与单调不变量。
    write_text_file(hotfix_file, R"({
        "bpp_map_rebuild": {
            "coastal_shoal": {
                "shoal_nav_y_min": -5.0,
                "shoal_deep_sea_inset_cells": 99.0,
                "shoal_sweep_lane_spacing_cells": 0.5,
                "beach_seaward_offset_px_720": 120.0,
                "beach_inland_offset_px_720": 80.0,
                "beach_non_preferred_half_penalty": -1.0,
                "grass_near_penalty_no_pickup": 6.0,
                "grass_deep_penalty_no_pickup": 2.0,
                "grass_near_penalty_with_pickup": 5.0,
                "grass_deep_penalty_with_pickup": 1.0,
                "dock_apron_penalty": 25.0
            }
        }
    })");

    const ResourceResolver rr = ResourceResolver::from_pi_resource_json(pi_root, R"({"path":["./resource"]})");
    const auto clamped = load_bpp_map_tuning_profile(&rr);
    EXPECT_TRUE(clamped != nullptr);
    EXPECT_TRUE(near_eq(clamped->coastal_shoal.shoal_nav_y_min, -1.50));
    EXPECT_TRUE(near_eq(clamped->coastal_shoal.shoal_deep_sea_inset_cells, 6.0));
    EXPECT_TRUE(near_eq(clamped->coastal_shoal.shoal_sweep_lane_spacing_cells, 2.0));
    EXPECT_TRUE(near_eq(clamped->coastal_shoal.beach_seaward_offset_px_720, 120.0));
    EXPECT_TRUE(near_eq(clamped->coastal_shoal.beach_inland_offset_px_720, 135.0)); // >= seaward + 15
    EXPECT_TRUE(near_eq(clamped->coastal_shoal.beach_non_preferred_half_penalty, 0.0));
    EXPECT_TRUE(near_eq(clamped->coastal_shoal.grass_near_penalty_no_pickup, 6.0));
    EXPECT_TRUE(near_eq(clamped->coastal_shoal.grass_deep_penalty_no_pickup, 6.0)); // >= near
    EXPECT_TRUE(near_eq(clamped->coastal_shoal.grass_near_penalty_with_pickup, 5.0));
    EXPECT_TRUE(near_eq(clamped->coastal_shoal.grass_deep_penalty_with_pickup, 5.0)); // >= near
    EXPECT_TRUE(near_eq(clamped->coastal_shoal.dock_apron_penalty, 12.0));

    // 热更回合法定制值（如真机微调水深 -0.48m、内缩 2.5 格、间距 4.8 格），验证指纹失效后即时生效。
    write_text_file(hotfix_file, R"({
        "bpp_map_rebuild": {
            "coastal_shoal": {
                "shoal_nav_y_min": -0.48,
                "shoal_deep_sea_inset_cells": 2.5,
                "shoal_sweep_lane_spacing_cells": 4.8,
                "beach_seaward_offset_px_720": 45.0,
                "beach_inland_offset_px_720": 145.0
            }
        },
        "_rev": "shoal_v2"
    })");
    const auto tuned = load_bpp_map_tuning_profile(&rr);
    EXPECT_TRUE(tuned != nullptr);
    EXPECT_TRUE(near_eq(tuned->coastal_shoal.shoal_nav_y_min, -0.48));
    EXPECT_TRUE(near_eq(tuned->coastal_shoal.shoal_deep_sea_inset_cells, 2.5));
    EXPECT_TRUE(near_eq(tuned->coastal_shoal.shoal_sweep_lane_spacing_cells, 4.8));
    EXPECT_TRUE(near_eq(tuned->coastal_shoal.beach_seaward_offset_px_720, 45.0));
    EXPECT_TRUE(near_eq(tuned->coastal_shoal.beach_inland_offset_px_720, 145.0));
}

PETIT_TEST(H2WoodcuttingProfileHotReloadClampingAndRuntimeHooks) {
    using namespace petit;
    using namespace petit::common;

    ScopedTempDir tmp("woodcutting_hotreload");
    const fs::path pi_root = tmp.dir / "pi";
    const fs::path base_file = pi_root / "resource/data/task_profiles/woodcutting.json";
    const fs::path hotfix_file = pi_root / "hotfix/resource/data/task_profiles/woodcutting.json";
    const fs::path override_file = pi_root / "overrides/data/task_profiles/woodcutting.json";

    write_text_file(pi_root / "interface.json", R"({"interface_version":2})");
    write_text_file(base_file, R"({
        "schema_version": 1,
        "chop_tile": { "task_min_area_px_720": 1350, "ready_along_tol_720": 60.0 },
        "orchard": { "spacing_clamp": [26.0, 76.0], "orange_r_minus_b_min": 30.0 }
    })");
    write_text_file(hotfix_file, R"({
        "chop_tile": { "ready_along_tol_720": 72.0, "track_max_misses": 5 },
        "orchard": { "orange_r_minus_b_min": 42.0, "chop_settle_max_s": 6.5 }
    })");
    write_text_file(override_file, R"({
        "orchard": { "spacing_clamp": [32.0, 64.0] }
    })");

    const ResourceResolver rr = ResourceResolver::from_pi_resource_json(pi_root, R"({"path":["./resource"]})");
    const std::string fp1 = TaskProfile::layer_fingerprint(&rr, "task_profiles/woodcutting.json");
    const auto p1 = load_woodcutting_tuning_profile(&rr);
    EXPECT_EQ(p1->chop_tile.task_min_area_px_720, 1350);
    EXPECT_TRUE(near_eq(p1->chop_tile.ready_along_tol_720, 72.0));
    EXPECT_EQ(p1->chop_tile.track_max_misses, 5);
    EXPECT_TRUE(near_eq(p1->orchard.spacing_clamp_min, 32.0));
    EXPECT_TRUE(near_eq(p1->orchard.spacing_clamp_max, 64.0));
    EXPECT_TRUE(near_eq(p1->orchard.orange_r_minus_b_min, 42.0));
    EXPECT_TRUE(near_eq(p1->orchard.chop_settle_max_s, 6.5));

    // 原地更新 hotfix 层文件后，指纹变化且 FingerprintCache 自动失效刷新。
    write_text_file(hotfix_file, R"({
        "chop_tile": { "ready_along_tol_720": 84.0, "track_max_misses": 7 },
        "orchard": { "orange_r_minus_b_min": 58.0, "chop_settle_max_s": 8.0 },
        "_hotfix_rev": "wc_hotfix_v2_extended_payload"
    })");
    const std::string fp2 = TaskProfile::layer_fingerprint(&rr, "task_profiles/woodcutting.json");
    EXPECT_TRUE(fp1 != fp2);
    const auto p2 = load_woodcutting_tuning_profile(&rr);
    EXPECT_TRUE(near_eq(p2->chop_tile.ready_along_tol_720, 84.0));
    EXPECT_EQ(p2->chop_tile.track_max_misses, 7);
    EXPECT_TRUE(near_eq(p2->orchard.orange_r_minus_b_min, 58.0));

    // 越界与逆序区间安全钳制校验。
    const TaskProfile bad_wc_prof = TaskProfile::from_json_layers({R"({
        "chop_tile": {
            "task_min_area_px_720": 250,
            "task_partial_min_area_px_720": 900,
            "task_ai_partial_min_area_px_720": 800,
            "task_ai_trust_area_px_720": 300,
            "task_side_dx_min_720": 150.0,
            "task_side_dx_max_720": 90.0,
            "behind_reveal_min_dy_720": 170.0,
            "behind_reveal_max_dy_720": 100.0,
            "behind_reveal_line_margin_720": -10.0,
            "behind_reveal_turn_margin_720": 300.0,
            "behind_reveal_clear_margin_720": -5.0,
            "behind_reveal_twin_row_tol_720": 250.0,
            "behind_reveal_max_back_s": 99.0,
            "chop_memory_forget_ahead_dy_720": 10.0,
            "chop_memory_forget_behind_dy_720": 9999.0,
            "chop_memory_match_px_720": 2.0,
            "track_max_misses": -5
        },
        "orchard": {
            "spacing_clamp": [120.0, 18.0],
            "same_col_dy_range": [500.0, -5.0],
            "across_dx_range": [60.0, 20.0],
            "visible_hsv_hue_range": [400.0, -20.0],
            "near_target_dist": 20.0,
            "correctable_dist": 10.0,
            "fast_lane_min_ms": 900,
            "fast_lane_max_ms": 400,
            "realign_dist": 8.0,
            "brake_dist": 18.0,
            "map_notice_roi_720": [1275, 715, 500, 500],
            "scene_unchanged_mad": 10.0,
            "scene_restored_mad": 2.0
        }
    })"});
    const WoodcuttingTuningProfile clamped = WoodcuttingTuningProfile::from_task_profile(bad_wc_prof);
    EXPECT_EQ(clamped.chop_tile.task_min_area_px_720, 250);
    EXPECT_EQ(clamped.chop_tile.task_partial_min_area_px_720, 250);
    EXPECT_EQ(clamped.chop_tile.task_ai_partial_min_area_px_720, 800);
    EXPECT_EQ(clamped.chop_tile.task_ai_trust_area_px_720, 800);
    EXPECT_TRUE(near_eq(clamped.chop_tile.task_side_dx_min_720, 150.0));
    EXPECT_TRUE(near_eq(clamped.chop_tile.task_side_dx_max_720, 160.0));
    EXPECT_TRUE(near_eq(clamped.chop_tile.behind_reveal_min_dy_720, 170.0));
    EXPECT_TRUE(near_eq(clamped.chop_tile.behind_reveal_max_dy_720, 190.0));
    EXPECT_TRUE(near_eq(clamped.chop_tile.behind_reveal_line_margin_720, 0.0));
    EXPECT_TRUE(near_eq(clamped.chop_tile.behind_reveal_turn_margin_720, 160.0));
    EXPECT_TRUE(near_eq(clamped.chop_tile.behind_reveal_clear_margin_720, 0.0));
    EXPECT_TRUE(near_eq(clamped.chop_tile.behind_reveal_twin_row_tol_720, 160.0));
    EXPECT_TRUE(near_eq(clamped.chop_tile.behind_reveal_max_back_s, 4.0));
    EXPECT_TRUE(near_eq(clamped.chop_tile.chop_memory_forget_ahead_dy_720, -60.0));
    EXPECT_TRUE(near_eq(clamped.chop_tile.chop_memory_forget_behind_dy_720, 1200.0));
    EXPECT_TRUE(near_eq(clamped.chop_tile.chop_memory_match_px_720, 15.0));
    EXPECT_EQ(clamped.chop_tile.track_max_misses, 1);

    EXPECT_TRUE(near_eq(clamped.orchard.spacing_clamp_min, 18.0));
    EXPECT_TRUE(near_eq(clamped.orchard.spacing_clamp_max, 120.0));
    EXPECT_TRUE(near_eq(clamped.orchard.same_col_dy_min, 8.0));
    EXPECT_TRUE(near_eq(clamped.orchard.same_col_dy_max, 120.0));
    EXPECT_TRUE(near_eq(clamped.orchard.across_dx_min, 20.0));
    EXPECT_TRUE(near_eq(clamped.orchard.across_dx_max, 60.0));
    EXPECT_TRUE(near_eq(clamped.orchard.visible_hsv_hue_min, 0.0));
    EXPECT_TRUE(near_eq(clamped.orchard.visible_hsv_hue_max, 360.0));
    EXPECT_TRUE(near_eq(clamped.orchard.correctable_dist, 20.0));
    EXPECT_EQ(clamped.orchard.fast_lane_min_ms, 900);
    EXPECT_EQ(clamped.orchard.fast_lane_max_ms, 900);
    EXPECT_TRUE(near_eq(clamped.orchard.brake_dist, 8.0));
    EXPECT_TRUE(clamped.orchard.map_notice_roi_720.x + clamped.orchard.map_notice_roi_720.w <= 1280);
    EXPECT_TRUE(clamped.orchard.map_notice_roi_720.y + clamped.orchard.map_notice_roi_720.h <= 720);
    EXPECT_TRUE(near_eq(clamped.orchard.scene_restored_mad, 10.0));

    // 运行期作用域注入实效验证：果园橙色中心判定与间距钳制即时响应热更，退出作用域自动恢复默认。
    Image orange_img(16, 16, 3);
    orange_img.fill_bgr(100, 100, 140); // R-B=40（默认>=26 为 true；热更 58 下应为 false）
    EXPECT_TRUE(!has_active_woodcutting_profile());
    EXPECT_TRUE(nav::orchard_has_orange_center(orange_img.view(), 8, 8));
    const std::vector<nav::OrchardPoint> close_trees = {{100.0, 100.0}, {120.0, 100.0}}; // dist=20 -> 默认钳至 24
    EXPECT_TRUE(near_eq(nav::OrchardRoute::estimate_spacing(close_trees), 24.0));
    {
        ScopedWoodcuttingProfile scope(&rr);
        EXPECT_TRUE(has_active_woodcutting_profile());
        EXPECT_TRUE(!nav::orchard_has_orange_center(orange_img.view(), 8, 8));
        EXPECT_TRUE(near_eq(nav::OrchardRoute::estimate_spacing(close_trees), 32.0));
    }
    EXPECT_TRUE(!has_active_woodcutting_profile());
    EXPECT_TRUE(nav::orchard_has_orange_center(orange_img.view(), 8, 8));
    EXPECT_TRUE(near_eq(nav::OrchardRoute::estimate_spacing(close_trees), 24.0));
}

PETIT_TEST(H2NavBppProfileHotReloadClampingWeightNormAndRuntimeHooks) {
    using namespace petit;
    using namespace petit::common;
    using namespace petit::nav;
    using namespace petit::nav::bpp;

    ScopedTempDir tmp("nav_bpp_hotreload");
    const fs::path pi_root = tmp.dir / "pi";
    const fs::path base_file = pi_root / "resource/data/task_profiles/nav.json";
    const fs::path hotfix_file = pi_root / "hotfix/resource/data/task_profiles/nav.json";

    write_text_file(pi_root / "interface.json", R"({"interface_version":2})");
    write_text_file(base_file, R"({
        "schema_version": 1,
        "bpp_map_rebuild": {
            "black_bg_max_channel": 12,
            "fusion_costs": { "shallow_soft_cost": 0.35, "low_cov_soft_cost": 0.55 },
            "chunk_lattice": { "dry_iou_weight": 0.75, "nondeep_iou_weight": 0.25 }
        }
    })");
    write_text_file(hotfix_file, R"({
        "bpp_map_rebuild": {
            "fusion_costs": { "shallow_soft_cost": 0.62 }
        }
    })");

    const ResourceResolver rr = ResourceResolver::from_pi_resource_json(pi_root, R"({"path":["./resource"]})");
    const std::string fp1 = TaskProfile::layer_fingerprint(&rr, "task_profiles/nav.json");
    const auto n1 = load_bpp_map_tuning_profile(&rr);
    EXPECT_EQ(n1->black_bg_max_channel, 12);
    EXPECT_TRUE(near_eq(n1->fusion_costs.shallow_soft_cost, 0.62));
    EXPECT_TRUE(near_eq(n1->fusion_costs.low_cov_soft_cost, 0.55));
    EXPECT_TRUE(near_eq(n1->chunk_lattice.dry_iou_weight, 0.75));
    EXPECT_TRUE(near_eq(n1->chunk_lattice.nondeep_iou_weight, 0.25));

    // 原地更新 hotfix 层文件后，指纹刷新并生效。
    write_text_file(hotfix_file, R"({
        "bpp_map_rebuild": {
            "fusion_costs": { "shallow_soft_cost": 0.91 },
            "black_bg_max_channel": 18
        },
        "_hotfix_rev": "nav_hotfix_v2_extended_payload"
    })");
    const std::string fp2 = TaskProfile::layer_fingerprint(&rr, "task_profiles/nav.json");
    EXPECT_TRUE(fp1 != fp2);
    const auto n2 = load_bpp_map_tuning_profile(&rr);
    EXPECT_EQ(n2->black_bg_max_channel, 18);
    EXPECT_TRUE(near_eq(n2->fusion_costs.shallow_soft_cost, 0.91));

    // 越界钳制 + 逆序保护 + 权重归一化（非零归一化 & 全 0 回退 0.88/0.12）。
    const TaskProfile norm_prof = TaskProfile::from_json_layers({R"({
        "bpp_map_rebuild": {
            "deep_ocean": { "h_min": 140, "h_max": 90, "s_min": -10, "b_minus_r_gt": 999 },
            "shallow_water": { "h_min": 100, "h_max": 50 },
            "edge_sea_sample": { "h_min": 120, "h_max": 60, "s_min": 999 },
            "adaptive_sea_fallback": { "h_min": 150, "h_max": 80 },
            "black_bg_max_channel": 999,
            "fusion_costs": { "bridge_cov_min": -1.0, "cliff_soft_cost": 99.0 },
            "inland_hole_fill": { "inland_cnt_min": 0, "inland_hole_ratio_min": 2.0 },
            "chunk_lattice": {
                "sea_thr_min": 45.0,
                "sea_thr_max": 20.0,
                "dry_iou_weight": 0.30,
                "nondeep_iou_weight": 0.10
            }
        }
    })"});
    const BppMapTuningProfile np = BppMapTuningProfile::from_task_profile(norm_prof);
    EXPECT_EQ(np.deep_ocean.h_min, 140);
    EXPECT_EQ(np.deep_ocean.h_max, 140);
    EXPECT_EQ(np.deep_ocean.s_min, 0);
    EXPECT_EQ(np.deep_ocean.b_minus_r_gt, 128);
    EXPECT_EQ(np.shallow_water.h_min, 100);
    EXPECT_EQ(np.shallow_water.h_max, 100);
    EXPECT_EQ(np.edge_sea_sample.h_min, 120);
    EXPECT_EQ(np.edge_sea_sample.h_max, 120);
    EXPECT_EQ(np.edge_sea_sample.s_min, 255);
    EXPECT_EQ(np.adaptive_sea_fallback.h_min, 150);
    EXPECT_EQ(np.adaptive_sea_fallback.h_max, 150);
    EXPECT_EQ(np.black_bg_max_channel, 64);
    EXPECT_TRUE(near_eq(np.fusion_costs.bridge_cov_min, 0.01));
    EXPECT_TRUE(near_eq(np.fusion_costs.cliff_soft_cost, 10.0));
    EXPECT_EQ(np.inland_hole_fill.inland_cnt_min, 1);
    EXPECT_TRUE(near_eq(np.inland_hole_fill.inland_hole_ratio_min, 0.99));
    EXPECT_TRUE(near_eq(np.chunk_lattice.sea_thr_min, 45.0));
    EXPECT_TRUE(near_eq(np.chunk_lattice.sea_thr_max, 45.0));
    EXPECT_TRUE(near_eq(np.chunk_lattice.dry_iou_weight, 0.75));
    EXPECT_TRUE(near_eq(np.chunk_lattice.nondeep_iou_weight, 0.25));
    EXPECT_TRUE(near_eq(np.chunk_lattice.dry_iou_weight + np.chunk_lattice.nondeep_iou_weight, 1.0));

    // 全 0 权重安全回退默认 0.88 / 0.12。
    const TaskProfile zero_w_prof = TaskProfile::from_json_layers({R"({
        "bpp_map_rebuild": {
            "chunk_lattice": { "dry_iou_weight": 0.0, "nondeep_iou_weight": 0.0 }
        }
    })"});
    const BppMapTuningProfile zp = BppMapTuningProfile::from_task_profile(zero_w_prof);
    EXPECT_TRUE(near_eq(zp.chunk_lattice.dry_iou_weight, 0.88));
    EXPECT_TRUE(near_eq(zp.chunk_lattice.nondeep_iou_weight, 0.12));

    // 运行期注入实效验证：apply_exact_cache_nav_fusion 实时应用热更 shallow_soft_cost，退出后还原默认 0.25。
    CacheFusion fusion{};
    fusion.nav.width = 4;
    fusion.nav.height = 4;
    fusion.nav.heights.assign(16, 0.1f);
    fusion.nav.flags.assign(16, 1u);
    fusion.nav.coverage.assign(16, 0.80f);
    for (std::size_t i = 0; i < kLayerCount; ++i) {
        fusion.layers.masks[i] = LayerMask::filled(4, 4, false);
        fusion.layers.present[i] = true;
    }
    fusion.layers.masks[static_cast<std::size_t>(Layer::SeaCatchingArea)].set(1, 1, true);
    GridData g_def{};
    g_def.width = 4;
    g_def.height = 4;
    g_def.cells.assign(16, 0u);
    apply_exact_cache_nav_fusion(g_def, fusion, nullptr);
    EXPECT_TRUE(near_eq(g_def.soft_cost[1 * 4 + 1], 0.25));

    {
        ScopedBppMapTuningProfile scope(&rr);
        EXPECT_TRUE(has_active_bpp_map_tuning_profile());
        GridData g_hot{};
        g_hot.width = 4;
        g_hot.height = 4;
        g_hot.cells.assign(16, 0u);
        apply_exact_cache_nav_fusion(g_hot, fusion, nullptr);
        EXPECT_TRUE(near_eq(g_hot.soft_cost[1 * 4 + 1], 0.91));
    }
    EXPECT_TRUE(!has_active_bpp_map_tuning_profile());
    GridData g_after{};
    g_after.width = 4;
    g_after.height = 4;
    g_after.cells.assign(16, 0u);
    apply_exact_cache_nav_fusion(g_after, fusion, nullptr);
    EXPECT_TRUE(near_eq(g_after.soft_cost[1 * 4 + 1], 0.25));
}

PETIT_TEST(H2OpenMeteorsSameFrameHeaderOcrCachedOnce) {
    using namespace petit;

    HeaderOcrCountScene scene;
    FakeClock clk;
    FakeTouchBackend backend;
    backend.on_click = [&](int x, int y) { scene.handle_click(x, y); };
    TouchGuard guard(backend, capability_for_backend(BackendMode::Shizuku));

    Image dummy_tpl(24, 24, 3);
    dummy_tpl.fill_bgr(200, 120, 40);

    TaskContext ctx;
    ctx.frames = &scene;
    ctx.ocr = &scene;
    ctx.touch = &guard;
    ctx.clock = &clk;

    OpenMeteorsConfig cfg;
    cfg.meteor_types = MeteorFilter::All;
    cfg.max_open = 1;

    const auto res = run_open_meteors(ctx, cfg, &dummy_tpl, &dummy_tpl);
    EXPECT_TRUE(res.succeeded);
    EXPECT_EQ(res.stop_reason, std::string("completed"));
    // Frame 1（主 HUD，is_consumables_tab_active + is_bag_open 均查 header_roi）与
    // Frame 2（背包「工具」页签，is_consumables_tab_active 失败后 is_bag_open 复用同帧 header_roi）
    // 每帧对 header_roi 均只允许触发 1 次 OCR 推理，严禁同帧重复推理。
    EXPECT_TRUE(scene.header_ocr_calls_per_frame.count(1) == 1u);
    EXPECT_TRUE(scene.header_ocr_calls_per_frame.count(2) == 1u);
    EXPECT_EQ(scene.header_ocr_calls_per_frame[1], 1);
    EXPECT_EQ(scene.header_ocr_calls_per_frame[2], 1);
    for (const auto& [frame_no, calls] : scene.header_ocr_calls_per_frame) {
        (void)frame_no;
        EXPECT_EQ(calls, 1);
    }
}

PETIT_TEST(H2ScopedProfileNestedRefreshAndLifecycleSafety) {
    using namespace petit;
    using namespace petit::nav::bpp;

    ScopedTempDir tmp("scoped_nested_refresh");
    const fs::path pi_root = tmp.dir / "pi";
    const fs::path wc_base = pi_root / "resource/data/task_profiles/woodcutting.json";
    const fs::path wc_hotfix = pi_root / "hotfix/resource/data/task_profiles/woodcutting.json";
    const fs::path nav_base = pi_root / "resource/data/task_profiles/nav.json";
    const fs::path nav_hotfix = pi_root / "hotfix/resource/data/task_profiles/nav.json";

    write_text_file(pi_root / "interface.json", R"({"interface_version":2})");
    write_text_file(wc_base, R"({"schema_version":1,"chop_tile":{"task_min_area_px_720":1111}})");
    write_text_file(wc_hotfix, R"({"chop_tile":{"task_min_area_px_720":1222}})");
    write_text_file(nav_base, R"({"schema_version":1,"bpp_map_rebuild":{"black_bg_max_channel":11}})");
    write_text_file(nav_hotfix, R"({"bpp_map_rebuild":{"black_bg_max_channel":15}})");
    const ResourceResolver rr = ResourceResolver::from_pi_resource_json(pi_root, R"({"path":["./resource"]})");

    // 1. Woodcutting 嵌套异配置 scope + 外层 refresh()：严禁销毁旧 owned_ 或覆盖内层 TLS，内层析构后 prev_ 零悬空。
    EXPECT_TRUE(!has_active_woodcutting_profile());
    {
        ScopedWoodcuttingProfile outer(&rr);
        EXPECT_EQ(active_chop_tile_profile().task_min_area_px_720, 1222);

        write_text_file(wc_hotfix, R"({"chop_tile":{"task_min_area_px_720":1444},"_rev":"wc_v2_pad"})");
        WoodcuttingTuningProfile custom{};
        custom.chop_tile.task_min_area_px_720 = 1888;
        {
            ScopedWoodcuttingProfile inner(&custom);
            EXPECT_EQ(active_chop_tile_profile().task_min_area_px_720, 1888);
            // 内层活跃期外层 refresh 必须安全跳过，防止释放 v1 快照导致 inner.prev_ 悬空 UAF。
            EXPECT_TRUE(!outer.refresh(&rr));
            EXPECT_EQ(active_chop_tile_profile().task_min_area_px_720, 1888);
        }
        // 内层析构后，TLS 安全回退到外层存活的 v1 快照（1222），此时外层重新回到栈顶可正常刷新至 v2（1444）。
        EXPECT_EQ(active_chop_tile_profile().task_min_area_px_720, 1222);
        EXPECT_TRUE(outer.refresh(&rr));
        EXPECT_EQ(active_chop_tile_profile().task_min_area_px_720, 1444);

        // 同地址缓存命中嵌套（outer 与 inner_same 均指向同一 FingerprintCache 快照）同样禁止内层期刷新外层。
        write_text_file(wc_hotfix, R"({"chop_tile":{"task_min_area_px_720":1666},"_rev":"wc_v3_longer_pad"})");
        {
            ScopedWoodcuttingProfile inner_same(&rr);
            EXPECT_EQ(active_chop_tile_profile().task_min_area_px_720, 1666);
            EXPECT_TRUE(!outer.refresh(&rr));
            EXPECT_EQ(active_chop_tile_profile().task_min_area_px_720, 1666);
        }
        EXPECT_EQ(active_chop_tile_profile().task_min_area_px_720, 1444);
        EXPECT_TRUE(outer.refresh(&rr));
        EXPECT_EQ(active_chop_tile_profile().task_min_area_px_720, 1666);
    }
    EXPECT_TRUE(!has_active_woodcutting_profile());

    // 2. Nav/BPP 嵌套异配置 scope + 外层 refresh() + 非 LIFO 乱序析构与跨线程析构防破坏校验。
    EXPECT_TRUE(!has_active_bpp_map_tuning_profile());
    {
        ScopedBppMapTuningProfile outer(&rr);
        EXPECT_EQ(active_bpp_map_tuning_profile().black_bg_max_channel, 15);

        write_text_file(nav_hotfix, R"({"bpp_map_rebuild":{"black_bg_max_channel":23},"_rev":"nav_v2_pad"})");
        BppMapTuningProfile custom{};
        custom.black_bg_max_channel = 31;
        {
            ScopedBppMapTuningProfile inner(&custom);
            EXPECT_EQ(active_bpp_map_tuning_profile().black_bg_max_channel, 31);
            EXPECT_TRUE(!outer.refresh(&rr));
            EXPECT_EQ(active_bpp_map_tuning_profile().black_bg_max_channel, 31);
        }
        EXPECT_EQ(active_bpp_map_tuning_profile().black_bg_max_channel, 15);
        EXPECT_TRUE(outer.refresh(&rr));
        EXPECT_EQ(active_bpp_map_tuning_profile().black_bg_max_channel, 23);
    }
    EXPECT_TRUE(!has_active_bpp_map_tuning_profile());

    // 非 LIFO 乱序析构外层时：不得篡改内层活动 TLS，且内层后续析构时应直接缝合回到空态（无悬空无残留）。
    BppMapTuningProfile p_a{};
    p_a.black_bg_max_channel = 21;
    BppMapTuningProfile p_b{};
    p_b.black_bg_max_channel = 29;
    auto s1 = std::make_unique<ScopedBppMapTuningProfile>(&p_a);
    auto s2 = std::make_unique<ScopedBppMapTuningProfile>(&p_b);
    s1.reset(); // 乱序先销毁外层：栈顶仍是 s2，TLS 不应被回退。
    EXPECT_TRUE(has_active_bpp_map_tuning_profile());
    EXPECT_EQ(active_bpp_map_tuning_profile().black_bg_max_channel, 29);
    s2.reset(); // 缝合后直接还原为 s1 之前的空态，既不悬空也不残留。
    EXPECT_TRUE(!has_active_bpp_map_tuning_profile());

    // 跨线程销毁不得污染另一线程 TLS。
    std::thread worker([&]() {
        BppMapTuningProfile worker_p{};
        worker_p.black_bg_max_channel = 41;
        ScopedBppMapTuningProfile worker_scope(&worker_p);
        EXPECT_EQ(active_bpp_map_tuning_profile().black_bg_max_channel, 41);
        std::unique_ptr<ScopedBppMapTuningProfile> foreign;
        std::thread creator([&]() {
            foreign = std::make_unique<ScopedBppMapTuningProfile>(&p_a);
        });
        creator.join();
        // 在 worker 线程销毁由 creator 线程创建的 scope：必须忽略跨线程析构，worker 自身 TLS 保持 41 不变。
        foreign.reset();
        EXPECT_EQ(active_bpp_map_tuning_profile().black_bg_max_channel, 41);
    });
    worker.join();
    EXPECT_TRUE(!has_active_bpp_map_tuning_profile());
}

PETIT_TEST(H2ChopTileTrackerDefaultTrustMinAreaUsesHotProfile) {
    using namespace petit;

    ChopTileCandidate cand{};
    cand.side = 1;
    cand.center = {760, 360};
    cand.along_720 = 0.0;
    cand.across_720 = 120.0;
    cand.area_px_720 = 900.0;
    cand.bbox_w_720 = 32.0;
    cand.bbox_h_720 = 32.0;
    cand.fill_ratio = 0.85;
    cand.is_partial = true;

    // 默认 task_min_area_px_720 = 1200：省略第 4 参数时，area=900 的半块砖第 1 帧不会单帧放行。
    ChopTileTrustTracker tracker_def;
    EXPECT_TRUE(tracker_def.update_and_filter({cand}).empty());

    // 挂载热更配置将 task_min_area_px_720 下调至 800：省略第 4 参数时必须命中热更值并单帧放行。
    WoodcuttingTuningProfile hot{};
    hot.chop_tile.task_min_area_px_720 = 800;
    {
        ScopedWoodcuttingProfile scope(&hot);
        ChopTileTrustTracker tracker_hot;
        const auto trusted = tracker_hot.update_and_filter({cand});
        EXPECT_EQ(trusted.size(), std::size_t{1});
    }

    // 退出作用域后自动恢复默认行为。
    ChopTileTrustTracker tracker_after;
    EXPECT_TRUE(tracker_after.update_and_filter({cand}).empty());
}
