#include "petit/six_pond.hpp"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <limits>
#include <optional>
#include <string>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/cast_calibration.hpp"
#include "petit/fishing_tuning_profile.hpp"
#include "petit/pond.hpp"
#include "petit/tasks.hpp"
#include "petit/touch_guard.hpp"
#include "tasks/fishing/six_pond/six_pond_internal.hpp"

namespace {

int g_failures = 0;

void expect_true(bool cond, const char* msg, int line) {
    if (!cond) {
        std::cerr << "[FAIL] line " << line << ": " << msg << "\n";
        ++g_failures;
    }
}

#define EXPECT_TRUE(cond) expect_true((cond), #cond, __LINE__)

class FakeClock final : public petit::IClock {
public:
    double now_s() const override { return now_; }
    void sleep_s(double seconds) override {
        if (std::isfinite(seconds) && seconds > 0.0) {
            now_ += seconds;
        }
    }
    void set_now(double t) { now_ = t; }

private:
    double now_ = 100.0;
};

class RecordingTouchBackend final : public petit::ITouchBackend {
public:
    int total_calls = 0;
    int downs = 0;
    int moves = 0;
    int ups = 0;
    int clicks = 0;
    int swipes = 0;

    bool touch_down(int, int, int, int) override {
        ++total_calls;
        ++downs;
        return true;
    }
    bool touch_move(int, int, int, int) override {
        ++total_calls;
        ++moves;
        return true;
    }
    bool touch_up(int) override {
        ++total_calls;
        ++ups;
        return true;
    }
    bool click(int, int, int, int) override {
        ++total_calls;
        ++clicks;
        return true;
    }
    bool swipe(int, int, int, int, int, int, int) override {
        ++total_calls;
        ++swipes;
        return true;
    }
};

class SequenceFrameSource final : public petit::IFrameSource {
public:
    std::vector<petit::Image> frames;
    int captures = 0;
    std::function<void(int)> on_capture;

    petit::Result<petit::Image> capture() override {
        ++captures;
        if (on_capture) {
            on_capture(captures);
        }
        if (frames.empty()) {
            return petit::Result<petit::Image>::failure("no_frames");
        }
        const std::size_t idx = std::min<std::size_t>(static_cast<std::size_t>(captures - 1), frames.size() - 1u);
        return petit::Result<petit::Image>::success(frames[idx].clone());
    }
};

class FakeHudProbe final : public petit::IHudProbe {
public:
    bool idle = true;
    bool rod = true;

    bool is_idle_hud(const petit::ImageView&, const petit::CoordMapper&) override { return idle; }
    bool is_rod_equipped(const petit::ImageView&, const petit::CoordMapper&) override { return rod; }
};

// 1. 默认参数解析与策略映射测试（免校准开箱即用 + route_only 支持多圈压测）
void test_default_config_and_parsing() {
    using namespace petit::six_pond;
    const auto def = SixPondFishingConfig::from_json("");
    EXPECT_TRUE(def.error.empty());
    EXPECT_TRUE(def.six_pond_turbo_v4);
    EXPECT_TRUE(def.cast_strategy == petit::CastStrategy::V040Adaptive);
    EXPECT_TRUE(def.laps == 0);
    EXPECT_TRUE(def.max_catches == 0);
    EXPECT_TRUE(!def.route_only);
    EXPECT_TRUE(def.auto_eat);
    EXPECT_TRUE(def.travel_food);
    EXPECT_TRUE(def.fast_aim);
    EXPECT_TRUE(def.fast_bite);
    EXPECT_TRUE(std::abs(def.bite_timeout_s - 20.0) < 1e-9);
    EXPECT_TRUE(std::abs(def.reel_timeout_s - 60.0) < 1e-9);
    EXPECT_TRUE(def.max_stalled_retries == 5);
    EXPECT_TRUE(def.target_quality == "all");

    const auto parsed = SixPondFishingConfig::from_json(R"({
        "laps": "3",
        "max_catches": 999,
        "cast_strategy": "predictive_flick",
        "target_quality": "GOLD_ONLY",
        "bite_timeout_s": 2.0,
        "reel_timeout_s": 999.0,
        "auto_eat": false,
        "travel_food": false,
        "fast_bite": false,
        "six_debug": true
    })");
    EXPECT_TRUE(parsed.error.empty());
    EXPECT_TRUE(parsed.laps == 3);
    EXPECT_TRUE(parsed.effective_max_catches() == 500);
    EXPECT_TRUE(parsed.cast_strategy == petit::CastStrategy::FlickCast);
    EXPECT_TRUE(parsed.target_quality == "gold_only");
    EXPECT_TRUE(std::abs(parsed.bite_timeout_s - 8.0) < 1e-9);
    EXPECT_TRUE(std::abs(parsed.reel_timeout_s - 120.0) < 1e-9);
    EXPECT_TRUE(!parsed.auto_eat && !parsed.travel_food && !parsed.fast_bite && parsed.six_debug);

    // route_only 默认 1 圈；显式传 laps=5 允许 5 圈走线压测，且始终不钓获
    const auto route_1 = SixPondFishingConfig::from_json(R"({"route_only": true, "laps": 0, "max_catches": 50})");
    EXPECT_TRUE(route_1.effective_laps() == 1);
    EXPECT_TRUE(route_1.effective_max_catches() == 0);
    const auto route_5 = SixPondFishingConfig::from_json(R"({"route_only": true, "laps": 5})");
    EXPECT_TRUE(route_5.effective_laps() == 5);
    EXPECT_TRUE(route_5.effective_max_duration_s() >= 600.0);

    // 非法 JSON 显式报错
    EXPECT_TRUE(!SixPondFishingConfig::from_json("not_json").error.empty());
    EXPECT_TRUE(!SixPondFishingConfig::from_json("[1,2,3]").error.empty());

    // 校验六池与鱼塘新增高频选项：NoCatchNotify、SixPond_AutoAcceptVisit (#1853) 与 PondFish_LineModel="cv"
    const auto sp_def = SixPondFishingConfig::from_json("{}");
    EXPECT_TRUE(sp_def.no_catch_notify);
    EXPECT_TRUE(!sp_def.auto_accept_visit);
    EXPECT_TRUE(sp_def.visit_whitelist.empty());

    const auto sp_visit = SixPondFishingConfig::from_json(
        R"({"no_catch_notify": false, "auto_accept_visit": true, "visit_whitelist": "好友甲；好友乙"})");
    EXPECT_TRUE(sp_visit.error.empty());
    EXPECT_TRUE(!sp_visit.no_catch_notify);
    EXPECT_TRUE(sp_visit.auto_accept_visit);
    EXPECT_TRUE(sp_visit.visit_whitelist == "好友甲；好友乙");

    const auto pond_cv = petit::PondFishingConfig::from_json(
        R"({"line_model": "cv", "use_onnx": false, "no_catch_notify": false})");
    EXPECT_TRUE(pond_cv.error.empty());
    EXPECT_TRUE(pond_cv.line_model == "cv");
    EXPECT_TRUE(!pond_cv.fishing.use_onnx);
    EXPECT_TRUE(!pond_cv.no_catch_notify);
}

// 2. 全天候零固定色值 360° 有向水岸法向、正交航向与多光照一致性测试
void test_directed_water_heading_all_weather_zero_color() {
    using namespace petit::six_pond;

    // 16:9 画面比例门控
    EXPECT_TRUE(is_supported_aspect(1280, 720));
    EXPECT_TRUE(is_supported_aspect(1920, 1080));
    EXPECT_TRUE(is_supported_aspect(1366, 768));
    EXPECT_TRUE(!is_supported_aspect(1920, 1200));
    EXPECT_TRUE(!is_supported_aspect(2560, 1080));
    EXPECT_TRUE(!is_supported_aspect(0, 720));

    // (a) 360° 有向水岸法向四象限严格无 90° 混叠（前 0° / 右 +90° / 左 -90° / 后 ±180°）
    auto make_quadrant_mask = [](int x0, int y0, int x1, int y1) {
        petit::Image m(320, 180, petit::PixelFormat::Gray8, 0u);
        for (int y = y0; y < y1; ++y) {
            std::uint8_t* row = m.row(y);
            for (int x = x0; x < x1; ++x) row[x] = 255u;
        }
        return m;
    };
    const auto m_front = make_quadrant_mask(100, 30, 220, 90);
    const auto m_right = make_quadrant_mask(210, 82, 285, 142);
    const auto m_left = make_quadrant_mask(35, 82, 110, 142);
    const auto m_back = make_quadrant_mask(100, 130, 220, 165);

    const auto h_front = estimate_directed_water_heading(m_front.view());
    const auto h_right = estimate_directed_water_heading(m_right.view());
    const auto h_left = estimate_directed_water_heading(m_left.view());
    const auto h_back = estimate_directed_water_heading(m_back.view());

    EXPECT_TRUE(h_front.water_normal_deg.has_value() && std::abs(*h_front.water_normal_deg) < 12.0);
    EXPECT_TRUE(h_right.water_normal_deg.has_value() && *h_right.water_normal_deg > 60.0 && *h_right.water_normal_deg < 120.0);
    EXPECT_TRUE(h_left.water_normal_deg.has_value() && *h_left.water_normal_deg < -60.0 && *h_left.water_normal_deg > -120.0);
    EXPECT_TRUE(h_back.water_normal_deg.has_value() && std::abs(*h_back.water_normal_deg) > 155.0);

    // (b) 语义掩膜主控航向：在纯白雪地（245,245,245）、极暗夜（12,14,16）、暖黄昏（60,120,200）背景上完全零色值漂移
    petit::Image dbl_mask(320, 180, petit::PixelFormat::Gray8, 0u);
    for (int y = 32; y < 106; ++y) {
        for (int x = 35; x < 142; ++x) dbl_mask.row(y)[x] = 255u;
        for (int x = 158; x < 285; ++x) dbl_mask.row(y)[x] = 255u;
    }
    petit::Image white_line_mask(320, 180, petit::PixelFormat::Gray8, 0u);
    for (int x = 40; x < 280; ++x) {
        for (int y = 110; y < 114; ++y) white_line_mask.row(y)[x] = 255u;
    }

    petit::Image bg_snow(1280, 720, 3, 245u);
    petit::Image bg_night(1280, 720, 3, 14u);
    petit::Image bg_dusk(1280, 720, 3, 0u);
    bg_dusk.fill_rect_bgr(petit::Rect{0, 0, 1280, 720}, 60, 120, 200);

    const auto hs = estimate_directed_water_heading(dbl_mask.view(), white_line_mask.view(), bg_snow.view());
    const auto hn = estimate_directed_water_heading(dbl_mask.view(), {}, bg_night.view());
    const auto hd = estimate_directed_water_heading(dbl_mask.view(), white_line_mask.view(), bg_dusk.view());
    EXPECT_TRUE(hs.fine_yaw_deg.has_value() && std::abs(*hs.fine_yaw_deg) < 2.0 && hs.source == HeadingSource::WaterMask);
    EXPECT_TRUE(hn.fine_yaw_deg.has_value() && std::abs(*hn.fine_yaw_deg) < 2.0 && hn.source == HeadingSource::WaterMask);
    EXPECT_TRUE(hd.fine_yaw_deg.has_value() && std::abs(*hd.fine_yaw_deg) < 2.0 && hd.source == HeadingSource::WaterMask);
    EXPECT_TRUE(std::abs(*hs.fine_yaw_deg - *hd.fine_yaw_deg) < 1e-6);

    // (c) 仅 white_line_mask（走廊无水瞬态）仍可精准定航向
    const auto h_wl = estimate_directed_water_heading({}, white_line_mask.view(), bg_snow.view());
    EXPECT_TRUE(h_wl.fine_yaw_deg.has_value() && std::abs(*h_wl.fine_yaw_deg) < 2.0 &&
                h_wl.source == HeadingSource::WhiteLine);

    // (d) 暗夜低对比自适应分位数灰度兜底（旧版 mag<28 会直接失明，新版自适应 P85 稳定通过）
    petit::Image dark_grid(1280, 720, 3, 20u);
    for (int y : {220, 340, 460}) {
        dark_grid.fill_rect_bgr(petit::Rect{240, y, 800, 12}, 36, 36, 36); // 仅 16 级微弱暗夜对比
    }
    for (int x : {420, 640, 860}) {
        dark_grid.fill_rect_bgr(petit::Rect{x, 150, 12, 420}, 36, 36, 36);
    }
    const auto h_dark = estimate_directed_water_heading({}, {}, dark_grid.view());
    EXPECT_TRUE(h_dark.fine_yaw_deg.has_value() && std::abs(*h_dark.fine_yaw_deg) < 1.5 &&
                h_dark.source == HeadingSource::AdaptiveLumaGradient);

    // 720p 与 1080p 航向一致
    const auto dark_1080 = petit::resize(dark_grid.view(), 1920, 1080, petit::InterpMode::Bilinear);
    const auto y720 = estimate_six_pond_yaw(dark_grid.view());
    const auto y1080 = estimate_six_pond_yaw(dark_1080.view());
    EXPECT_TRUE(y720.has_value() && y1080.has_value() && std::abs(*y720 - *y1080) < 1.2);
}

// 3. 纯水体掩膜拓扑、320x180 水体 SDF 距离场与多边形归属测试
void test_pure_water_mask_topology_and_sdf() {
    using namespace petit::six_pond;

    // 覆盖率与池边界隔离
    petit::Image mask(1280, 720, petit::PixelFormat::Gray8, 0u);
    for (int y = 150; y < 415; ++y) {
        std::uint8_t* row = mask.row(y);
        for (int x = 220; x < 600; ++x) row[x] = 255u;
    }
    const auto& st_double = kSixPondRoute[0];
    const auto& st_single = kSixPondRoute[1];
    EXPECT_TRUE(is_valid_station_water(st_single, compute_station_water_fractions(mask.view(), st_single)));
    EXPECT_TRUE(!is_valid_station_water(st_double, compute_station_water_fractions(mask.view(), st_double)));

    for (int y = 218; y < 415; ++y) {
        std::uint8_t* row = mask.row(y);
        for (int x = 726; x < 982; ++x) row[x] = 255u;
    }
    EXPECT_TRUE(is_valid_station_water(st_double, compute_station_water_fractions(mask.view(), st_double)));
    EXPECT_TRUE(!is_valid_station_water(st_single, compute_station_water_fractions(mask.view(), st_single)));

    const petit::Image mask_small = petit::resize(mask.view(), 320, 180, petit::InterpMode::Nearest);
    EXPECT_TRUE(is_valid_station_water(st_double, compute_station_water_fractions(mask_small.view(), st_double)));

    // 池归属边界
    EXPECT_TRUE(fish_belongs_to_pond("A3", 599.0, 260.0));
    EXPECT_TRUE(!fish_belongs_to_pond("A2", 599.0, 260.0));
    EXPECT_TRUE(!fish_belongs_to_pond("A3", 600.0, 260.0));
    EXPECT_TRUE(fish_belongs_to_pond("A2", 600.0, 260.0));
    EXPECT_TRUE(fish_belongs_to_pond("A1", 400.0, 260.0));
    EXPECT_TRUE(!fish_belongs_to_pond("A1", 800.0, 260.0));
    EXPECT_TRUE(fish_belongs_to_pond("B3", 377.0, 411.0));
    EXPECT_TRUE(fish_belongs_to_pond("B3", 230.0, 355.0));
    EXPECT_TRUE(fish_belongs_to_pond_with_bias("A2", 415.0, 159.0, 37.0));
    EXPECT_TRUE(fish_belongs_to_pond_with_bias("A2", 563.0, 108.0, 37.0));
    EXPECT_TRUE(!fish_belongs_to_pond_with_bias("A2", 460.0, 364.0, 37.0));
    EXPECT_TRUE(!fish_belongs_to_pond_with_bias("B2", 850.0, 120.0, 37.0));

    // 水体 SDF 距离场：双池池心远距 vs 池沿近距 + 隔堤干谷 + 左侧岸沿 + 最近干撤点
    petit::Image dbl_small(320, 180, petit::PixelFormat::Gray8, 0u);
    for (int y = 32; y < 106; ++y) {
        for (int x = 35; x < 142; ++x) dbl_small.row(y)[x] = 255u; // x_720 ∈ [140..568]
        for (int x = 158; x < 285; ++x) dbl_small.row(y)[x] = 255u; // x_720 ∈ [632..1140]
    }
    const SixPondWaterSdf sdf = compute_water_sdf_small(dbl_small.view());
    EXPECT_TRUE(sdf.valid());
    // 池心 (350, 276) 距所有岸壁 >= 120px；贴右隔堤 (564, 276) < 12px；隔堤干陆 (600, 276) == 0
    EXPECT_TRUE(sdf.dist_720(350.0, 276.0) > 100.0);
    EXPECT_TRUE(sdf.dist_720(564.0, 276.0) < 14.0);
    EXPECT_TRUE(sdf.dist_720(600.0, 276.0) < 1e-6);

    const auto div_x = sdf.find_double_divider_x_720();
    EXPECT_TRUE(div_x.has_value() && std::abs(*div_x - 600.0) <= 14.0);

    const auto left_edge = sdf.measure_left_bank_edge_x_720();
    EXPECT_TRUE(left_edge.has_value() && std::abs(*left_edge - 568.0) <= 10.0);

    const auto dry_cancel = sdf.find_nearest_dry_cancel_target_720(petit::Point{420, 340}, petit::Point{640, 480}, 16);
    EXPECT_TRUE(dry_cancel.has_value());
    if (dry_cancel.has_value()) {
        EXPECT_TRUE(sdf.dist_720(static_cast<double>(dry_cancel->x), static_cast<double>(dry_cancel->y)) < 1e-6);
    }

    // SDF 梯度向池心内缩护栏：贴壁目标自动向开阔水面内缩 <=18px，池心安全目标 0px 偏移
    const auto [nx_curb, ny_curb] = sdf.nudge_point_inward_720(560.0, 276.0, 26.0, 18.0);
    EXPECT_TRUE(nx_curb < 556.0 && (560.0 - nx_curb) <= 18.1);
    EXPECT_TRUE(sdf.dist_720(nx_curb, ny_curb) > sdf.dist_720(560.0, 276.0) + 6.0);
    const auto [nx_mid, ny_mid] = sdf.nudge_point_inward_720(350.0, 276.0, 26.0, 18.0);
    EXPECT_TRUE(std::abs(nx_mid - 350.0) < 1e-6 && std::abs(ny_mid - 276.0) < 1e-6);

    // 活动池稳健包围盒与水心 + 归一化 (u,v) 映射 + 桥接中隔堤防落水干撤掩膜
    const auto left_box = sdf.compute_pool_water_box_720(-1, 0.0, div_x);
    EXPECT_TRUE(left_box.valid && left_box.cx > 300.0 && left_box.cx < 420.0);
    const auto [lu, lv] = left_box.to_uv(left_box.cx, left_box.cy);
    EXPECT_TRUE(lu > 0.35 && lu < 0.65 && lv > 0.35 && lv < 0.65);

    const auto cancel_mask = build_six_pond_cancel_mask_small(dbl_small.view(), -1, 0.0);
    EXPECT_TRUE(!cancel_mask.empty() && cancel_mask.width() == 320 && cancel_mask.height() == 180);
    // 中隔堤干缝 (x_small=150, y_small=68) 必须被拓扑闭运算封死（255），而脚下宽干步道 (160, 140) 保持可撤干地（0）
    EXPECT_TRUE(cancel_mask.row(68)[150] == 255u);
    EXPECT_TRUE(cancel_mask.row(140)[160] == 0u);

            // 单池严格下沿识别（包含真实双层上下池布局：上池 A1/B1 y∈[140..344] -> 横墙断层 y∈[344..440] -> 下池 A2/B2 y∈[440..719]）
    petit::Image sgl_small(320, 180, petit::PixelFormat::Gray8, 0u);
    for (int y = 35; y < 102; ++y) { // y_720 ∈ [140..408]
        for (int x = 35; x < 165; ++x) sgl_small.row(y)[x] = 255u;
    }
    const auto sgl_mark = detect_water_topology_pose(st_single, sgl_small.view(), 0.2, false);
    EXPECT_TRUE(sgl_mark.has_value() && *sgl_mark >= 370 && *sgl_mark <= 430);

    petit::Image double_tier_sgl(320, 180, petit::PixelFormat::Gray8, 0u);
    for (int y = 35; y < 86; ++y) { // 上池 y_720 ∈ [140..344]
        for (int x = 35; x < 165; ++x) double_tier_sgl.row(y)[x] = 255u;
    }
    for (int y = 112; y < 179; ++y) { // 下池 y_720 ∈ [448..716]，全实心充满左下
        for (int x = 15; x < 140; ++x) double_tier_sgl.row(y)[x] = 255u;
    }
    const auto tier_mark = detect_water_topology_pose(st_single, double_tier_sgl.view(), 0.0, false);
    EXPECT_TRUE(tier_mark.has_value() && *tier_mark >= 340 && *tier_mark <= 450);

    // 远望单池（水沿仍在上方 y_720 = 260）严格模式必须拒绝，防止过早停步
    petit::Image far_sgl(320, 180, petit::PixelFormat::Gray8, 0u);
    for (int y = 25; y < 65; ++y) {
        for (int x = 35; x < 165; ++x) far_sgl.row(y)[x] = 255u;
    }
    EXPECT_TRUE(!detect_water_topology_pose(st_single, far_sgl.view(), 0.0, false).has_value());

    // 窄横唇宽单池（实机 v2_r2 a2 cov_left=99%，横唇仅 ~16px 在 320x180 掩膜中被轻微桥接，但北岸干道与脚前干台清晰）
    petit::Image tight_lip_sgl(320, 180, petit::PixelFormat::Gray8, 0u);
    for (int y = 24; y < 176; ++y) {
        for (int x = 45; x < 168; ++x) tight_lip_sgl.row(y)[x] = 255u;
    }
    // 脚前干台与脚下步道必须保持无水
    for (int y = 96; y < 176; ++y) {
        for (int x = 138; x < 185; ++x) tight_lip_sgl.row(y)[x] = 0u;
    }
    const auto tight_mark = detect_water_topology_pose(st_single, tight_lip_sgl.view(), 0.3, false);
    EXPECT_TRUE(tight_mark.has_value() && *tight_mark >= 340 && *tight_mark <= 485);

    // 窄抬高单池（实机 a2 cov_left ≈ 70%，右侧为宽白高台，下沿延伸过 480 且北岸干道/脚前干台清晰）
    petit::Image narrow_a2_sgl(320, 180, petit::PixelFormat::Gray8, 0u);
    for (int y = 26; y < 176; ++y) {
        for (int x = 35; x < 134; ++x) narrow_a2_sgl.row(y)[x] = 255u;
    }
    const auto narrow_a2_mark = detect_water_topology_pose(st_single, narrow_a2_sgl.view(), -2.8, false);
    EXPECT_TRUE(narrow_a2_mark.has_value() && *narrow_a2_mark >= 340 && *narrow_a2_mark <= 485);

    // Stage A9a 回归防错（a8f_stew_clean A1 0/6 实录）：上池北沿仅至 y_720=64px（y_small=16，横瀑布墙仍在角色脚位上方）时，
    // 严格模式必须拒绝早停，推动角色继续向北走过横墙，防止 A1 抛竿圈生入下池 y=486..532 跨墙撞红。
    petit::Image early_waterfall_a2(320, 180, petit::PixelFormat::Gray8, 0u);
    for (int y = 16; y < 176; ++y) {
        for (int x = 35; x < 145; ++x) early_waterfall_a2.row(y)[x] = 255u;
    }
    EXPECT_TRUE(!detect_water_topology_pose(st_single, early_waterfall_a2.view(), -0.3, false).has_value());
}

// 4. 光照不变极坐标签名、ZNCC 进度检测、水域自适应拉伸与相对疾跑判定测试
void test_illumination_invariant_polar_zncc_adaptive_and_sprint() {
    using namespace petit::six_pond;

    EXPECT_TRUE(std::abs(unwrap_grid_angle(2.0, -3.0, 95.0, 90.0) - 95.0) < 1e-6);
    EXPECT_TRUE(std::abs(unwrap_grid_angle(-26.0, 0.0, 64.0, 90.0) - 64.0) < 1e-6);

    // (a) 极坐标签名对乘性变暗（0.35x）+ 偏移（+18）严格不变
    petit::Image base(1280, 720, 3, 60u);
    for (int y : {220, 340, 460}) {
        base.fill_rect_bgr(petit::Rect{240, y, 800, 14}, 210, 195, 180);
    }
    for (int x : {380, 640, 900}) {
        base.fill_rect_bgr(petit::Rect{x, 150, 14, 420}, 190, 210, 220);
    }
    petit::Image darkened(1280, 720, 3, 0u);
    for (int y = 0; y < 720; ++y) {
        const std::uint8_t* src = base.row(y);
        std::uint8_t* dst = darkened.row(y);
        for (int i = 0; i < 1280 * 3; ++i) {
            dst[i] = static_cast<std::uint8_t>(std::clamp(static_cast<int>(src[i] * 0.35 + 18.0), 0, 255));
        }
    }
    const auto p_base = compute_polar_signature(base.view());
    const auto p_dark = compute_polar_signature(darkened.view());
    EXPECT_TRUE(p_base.valid() && p_dark.valid());
    const auto ps_same = estimate_polar_rotation_shift(p_base, p_dark);
    EXPECT_TRUE(ps_same.delta_deg == 0 && ps_same.quality > 0.98);

    // (b) ZNCC 对光照缩放静止返回 >0.99，对真实前进位移返回显著下降 (<0.65)
    petit::Image roi_a(1280, 720, 3, 30u);
    petit::Image roi_b(1280, 720, 3, 30u);
    for (int y = 160; y < 330; ++y) {
        for (int x = 720; x < 930; ++x) {
            const std::uint8_t v = static_cast<std::uint8_t>(40 + ((x / 18 + y / 18) % 2) * 80);
            roi_a.ptr(x, y)[0] = v;
            roi_a.ptr(x, y)[1] = v;
            roi_a.ptr(x, y)[2] = v;
            // 仅移动半个周期，模拟跑步推进
            const std::uint8_t v2 = static_cast<std::uint8_t>(40 + ((x / 18 + (y + 18) / 18) % 2) * 80);
            roi_b.ptr(x, y)[0] = v2;
            roi_b.ptr(x, y)[1] = v2;
            roi_b.ptr(x, y)[2] = v2;
        }
    }
    petit::Image roi_a_dim(1280, 720, 3, 0u);
    for (int y = 0; y < 720; ++y) {
        for (int i = 0; i < 1280 * 3; ++i) {
            roi_a_dim.row(y)[i] = static_cast<std::uint8_t>(roi_a.row(y)[i] / 3 + 10);
        }
    }
    EXPECT_TRUE(compute_roi_zncc(roi_a.view(), roi_a_dim.view()) > 0.99);
    EXPECT_TRUE(compute_roi_zncc(roi_a.view(), roi_b.view()) < 0.0);

    // (c) 水域自适应分位数对比度拉伸：暗夜低动态范围拉伸激活；明亮常规水体直通返回空
    petit::Image wmask(320, 180, petit::PixelFormat::Gray8, 0u);
    for (int y = 40; y < 110; ++y) {
        for (int x = 60; x < 240; ++x) wmask.row(y)[x] = 255u;
    }
    petit::Image night_water(1280, 720, 3, 28u);
    night_water.fill_rect_bgr(petit::Rect{360, 220, 180, 120}, 58, 52, 42);
    const auto stretched = normalize_six_pond_frame_adaptive(night_water.view(), wmask.view());
    EXPECT_TRUE(!stretched.empty());
    EXPECT_TRUE(stretched.ptr(420, 260)[1] > night_water.ptr(420, 260)[1] + 50);

    petit::Image bright_water(1280, 720, 3, 180u);
    bright_water.fill_rect_bgr(petit::Rect{360, 220, 180, 120}, 70, 80, 90);
    EXPECT_TRUE(normalize_six_pond_frame_adaptive(bright_water.view(), wmask.view()).empty());

    // (d) 相对对比度疾跑光环判定：暗夜激活光环=true，纯白雪地与无光环灰钮=false
    petit::CoordMapper mapper(1280, 720);
    const petit::Point sp = mapper.point("sprint_button");
    petit::Image sprint_night(1280, 720, 3, 28u);
    for (int y = sp.y - 60; y <= sp.y + 60; ++y) {
        if (y < 0 || y >= 720) continue;
        for (int x = sp.x - 60; x <= sp.x + 60; ++x) {
            if (x < 0 || x >= 1280) continue;
            const double d = std::hypot(static_cast<double>(x - sp.x), static_cast<double>(y - sp.y));
            if (d >= 31.0 && d <= 46.0) {
                // 暗夜降亮度暖环（V 仅 118，旧版 V>=165 会漏检，相对对比度必须检出）
                sprint_night.ptr(x, y)[0] = 36;
                sprint_night.ptr(x, y)[1] = 112;
                sprint_night.ptr(x, y)[2] = 118;
            }
        }
    }
    EXPECT_TRUE(detect_six_pond_sprinting_relative(sprint_night.view(), mapper));
    // 回归校验（v3_r5 实录根因）：按钮中心偏移 y+15（960,590）、内圆含高亮白色跑步小人（luma~160）
    // 且外背景为暖色地毯时，激活黄环仍须稳定检出，无黄环纯白小人仍须判 false。
    petit::Image sprint_carpet(1280, 720, 3, 0u);
    sprint_carpet.fill_rect_bgr(petit::Rect{0, 0, 1280, 720}, 85, 118, 126); // 暖色地毯背景
    petit::Image idle_carpet = sprint_carpet;
    const int cy_real = sp.y + 15;
    for (int y = cy_real - 60; y <= cy_real + 60; ++y) {
        if (y < 0 || y >= 720) continue;
        for (int x = sp.x - 60; x <= sp.x + 60; ++x) {
            if (x < 0 || x >= 1280) continue;
            const double d = std::hypot(static_cast<double>(x - sp.x), static_cast<double>(y - cy_real));
            if (d <= 28.0) {
                // 内圆含亮白小人，均值亮度 ~150
                for (petit::Image* im : {&sprint_carpet, &idle_carpet}) {
                    im->ptr(x, y)[0] = 148;
                    im->ptr(x, y)[1] = 152;
                    im->ptr(x, y)[2] = 156;
                }
            } else if (d >= 35.0 && d <= 44.0) {
                // 激活黄环（luma ~175, warm ~+0.19）
                sprint_carpet.ptr(x, y)[0] = 70;
                sprint_carpet.ptr(x, y)[1] = 185;
                sprint_carpet.ptr(x, y)[2] = 200;
            }
        }
    }
    EXPECT_TRUE(detect_six_pond_sprinting_relative(sprint_carpet.view(), mapper));
    EXPECT_TRUE(!detect_six_pond_sprinting_relative(idle_carpet.view(), mapper));
    // 回归校验（Stage A8a 晴朗暖光雪地实测）：亮暖雪/红毯背景 (ol≈149, ow≈+0.13) 下激活黄环 (rl≈180, rw≈+0.19)
    // 仍须稳定检出，防止 keep_moving_forward 误关疾跑；同背景无环灰钮必须判 false。
    petit::Image sprint_sunny_snow(1280, 720, 3, 0u);
    sprint_sunny_snow.fill_rect_bgr(petit::Rect{0, 0, 1280, 720}, 95, 152, 168);
    petit::Image idle_sunny_snow = sprint_sunny_snow;
    for (int y = cy_real - 60; y <= cy_real + 60; ++y) {
        if (y < 0 || y >= 720) continue;
        for (int x = sp.x - 60; x <= sp.x + 60; ++x) {
            if (x < 0 || x >= 1280) continue;
            const double d = std::hypot(static_cast<double>(x - sp.x), static_cast<double>(y - cy_real));
            if (d <= 28.0) {
                for (petit::Image* im : {&sprint_sunny_snow, &idle_sunny_snow}) {
                    im->ptr(x, y)[0] = 110;
                    im->ptr(x, y)[1] = 158;
                    im->ptr(x, y)[2] = 170;
                }
            } else if (d >= 35.0 && d <= 44.0) {
                sprint_sunny_snow.ptr(x, y)[0] = 90;
                sprint_sunny_snow.ptr(x, y)[1] = 186;
                sprint_sunny_snow.ptr(x, y)[2] = 205;
            }
        }
    }
    EXPECT_TRUE(detect_six_pond_sprinting_relative(sprint_sunny_snow.view(), mapper));
    EXPECT_TRUE(!detect_six_pond_sprinting_relative(idle_sunny_snow.view(), mapper));
    petit::Image pure_snow(1280, 720, 3, 240u);
    EXPECT_TRUE(!detect_six_pond_sprinting_relative(pure_snow.view(), mapper));
    petit::Image dark_idle(1280, 720, 3, 45u);
    EXPECT_TRUE(!detect_six_pond_sprinting_relative(dark_idle.view(), mapper));
}

// 5. 六池巡回状态机、效率计量器与日切键测试
void test_route_state_machine_and_efficiency_meter() {
    using namespace petit::six_pond;

    SixPondRouteStateMachine sm(/*start_index=*/0, /*target_laps=*/1, /*max_catches=*/0, /*max_stalled_retries=*/5);
    std::vector<std::string> visited_ponds;
    int total_catches = 0;
    while (!sm.reached_lap_limit()) {
        const auto& st = sm.current_station();
        for (int i = 0; i < st.pond_count; ++i) {
            const auto pond = st.ponds[static_cast<std::size_t>(i)];
            sm.begin_visit(pond, total_catches);
            visited_ponds.emplace_back(pond);
        }
        (void)sm.advance_leg();
    }
    EXPECT_TRUE(sm.completed_laps() == 1);
    EXPECT_TRUE(sm.current_station().name == "a1");
    EXPECT_TRUE(visited_ponds == std::vector<std::string>({"A3", "A2", "A1", "B3", "B2", "B1"}));

    SixPondRouteStateMachine cap_sm(0, 0, 10, 5);
    cap_sm.begin_visit("A3", 0);
    EXPECT_TRUE(cap_sm.remaining_room(0) == 2);
    EXPECT_TRUE(!cap_sm.limit_reason(1).has_value());
    EXPECT_TRUE(cap_sm.limit_reason(2) == std::optional<std::string_view>("pond"));
    cap_sm.begin_visit("A2", 2);
    EXPECT_TRUE(cap_sm.remaining_room(2) == 2);
    EXPECT_TRUE(cap_sm.limit_reason(4) == std::optional<std::string_view>("side"));
    (void)cap_sm.advance_leg();
    cap_sm.begin_visit("A1", 4);
    EXPECT_TRUE(cap_sm.remaining_room(4) == 0);
    EXPECT_TRUE(cap_sm.limit_reason(4) == std::optional<std::string_view>("side"));

    SixPondRouteStateMachine turbo_sm(0, 0, 20, 5);
    turbo_sm.set_catch_caps(4, 8);
    turbo_sm.begin_visit("B3", 0);
    EXPECT_TRUE(turbo_sm.remaining_room(0) == 4);
    EXPECT_TRUE(!turbo_sm.limit_reason(3).has_value());
    EXPECT_TRUE(turbo_sm.limit_reason(4) == std::optional<std::string_view>("pond"));
    turbo_sm.begin_visit("B2", 3);
    (void)turbo_sm.advance_leg();
    turbo_sm.begin_visit("B1", 5);
    EXPECT_TRUE(turbo_sm.remaining_room(5) == 3);
    EXPECT_TRUE(!turbo_sm.limit_reason(7).has_value());
    EXPECT_TRUE(turbo_sm.limit_reason(8) == std::optional<std::string_view>("side"));

    SixPondRouteStateMachine rec_sm(0, 0, 0, 5);
    for (int i = 1; i <= 5; ++i) {
        EXPECT_TRUE(rec_sm.record_recovery_failure(0));
        EXPECT_TRUE(rec_sm.stalled_failures() == i);
    }
    EXPECT_TRUE(!rec_sm.record_recovery_failure(0));
    EXPECT_TRUE(rec_sm.record_recovery_failure(1));
    EXPECT_TRUE(rec_sm.stalled_failures() == 1);

    SixPondEfficiencyMeter meter(0.0);
    meter.record_cast_result("A2", 2, 1, 0.0);
    meter.begin_recovery(10.0);
    meter.begin_recovery(15.0);
    meter.end_recovery(20.0);
    meter.record_cast_result("B2", 1, 1, 1799.0);
    meter.record_meal(1, true);
    EXPECT_TRUE(!meter.should_report(1799.0));
    EXPECT_TRUE(meter.should_report(1800.0));
    const auto snap = meter.take_report(1800.0, 3, 2, false);
    EXPECT_TRUE(snap.recent_30m_catches == 1);
    EXPECT_TRUE(snap.pool_casts[1] == 3 && snap.pool_hits[1] == 2);
    EXPECT_TRUE(snap.recasts == 1 && snap.recoveries == 1 && std::abs(snap.recovery_s - 10.0) < 1e-6);
    EXPECT_TRUE(snap.meal_events == 1 && snap.meal_resumes == 1);
    const std::string line = SixPondEfficiencyMeter::format_report_cn(snap);
    EXPECT_TRUE(line.find("【六池效率】") != std::string::npos && line.find("2池 66.7%") != std::string::npos);

    EXPECT_TRUE(server_day_key_utc8_06(1767218400) == server_day_key_utc8_06(1767218399) + 1);
}

// 6. 停步/取消响应与非 16:9 画面零触控拦截测试
void test_stop_cancellation_and_aspect_guard() {
    using namespace petit;
    using namespace petit::six_pond;

    {
        FakeClock clock;
        RecordingTouchBackend backend;
        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku), &clock);
        CoordMapper mapper(1920, 1200);
        SequenceFrameSource frames;
        frames.frames.emplace_back(1920, 1200, 3, 120u);
        FakeHudProbe hud;

        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;

        const auto f_res = run_six_pond_fishing(ctx, SixPondFishingConfig::from_json("{}"));
        EXPECT_TRUE(!f_res.ok && f_res.error_code == "SIX_POND_UNSUPPORTED_ASPECT");
        EXPECT_TRUE(backend.total_calls == 0);
    }

    {
        FakeClock clock;
        RecordingTouchBackend backend;
        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku), &clock);
        CoordMapper mapper(1280, 720);
        SequenceFrameSource frames;
        frames.frames.emplace_back(1280, 720, 3, 120u);
        FakeHudProbe hud;

        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.is_stopping = []() { return true; };

        const auto f_res = run_six_pond_fishing(ctx, SixPondFishingConfig::from_json("{}"));
        EXPECT_TRUE(!f_res.ok && f_res.stopped_by_user && f_res.error_code == "TASK_CANCELLED");
        EXPECT_TRUE(backend.total_calls == 0 && frames.captures == 0);
    }

    {
        FakeClock clock;
        RecordingTouchBackend backend;
        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku), &clock);
        CoordMapper mapper(1280, 720);
        SequenceFrameSource frames;
        frames.frames.emplace_back(1280, 720, 3, 128u);
        FakeHudProbe hud;
        std::atomic<bool> stop_flag{false};
        frames.on_capture = [&](int n) {
            if (n >= 2) {
                stop_flag.store(true);
            }
        };

        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.is_stopping = [&]() { return stop_flag.load(); };

        const auto f_res = run_six_pond_fishing(ctx, SixPondFishingConfig::from_json(R"({"route_only":true})"));
        EXPECT_TRUE(!f_res.ok && f_res.stopped_by_user && f_res.error_code == "TASK_CANCELLED");
        EXPECT_TRUE(touch.active_count() == 0);
        EXPECT_TRUE(frames.captures <= 6);
    }
}

// 7. SixPond_TurboCastV4 隔离与雪地纯水掩膜防错锁回归测试
void test_turbo_cast_v4_config_and_isolation() {
    using namespace petit::six_pond;
    const auto def = SixPondFishingConfig::from_json("{}");
    EXPECT_TRUE(def.six_pond_turbo_v4);
    const auto off = SixPondFishingConfig::from_json(R"({"six_pond_turbo_v4": false})");
    EXPECT_TRUE(off.error.empty() && !off.six_pond_turbo_v4);
    const auto on = SixPondFishingConfig::from_json(
        R"({"six_pond_turbo_v4": true, "cast_strategy": "v034_classic"})");
    EXPECT_TRUE(on.error.empty() && on.six_pond_turbo_v4 && on.cast_strategy == petit::CastStrategy::V034Classic);

    // 全局 PondHotTuningProfile 默认值保持 0.0，确保其他钓鱼任务零变化
    const auto hot_def = petit::active_pond_hot_tuning();
    EXPECT_TRUE(std::abs(hot_def.aim_min_loop_period_ms) < 1e-9);
    EXPECT_TRUE(std::abs(hot_def.cold_gain_prior_cap) < 1e-9);

    // 雪地无真水时绝不误判为任何站点
    petit::Image dry_mask(320, 180, petit::PixelFormat::Gray8, 0u);
    EXPECT_TRUE(!classify_visible_water_station(dry_mask.view()).has_value());
    EXPECT_TRUE(!detect_water_topology_pose(kSixPondRoute[0], dry_mask.view(), 0.0, true).has_value());
    EXPECT_TRUE(!detect_water_topology_pose(kSixPondRoute[1], dry_mask.view(), 0.0, true).has_value());

    // 雪地双池与单池纯掩膜起跑与顺时针闭环
    petit::Image dbl_mask(320, 180, petit::PixelFormat::Gray8, 0u);
    for (int y = 32; y < 106; ++y) {
        for (int x = 35; x < 142; ++x) dbl_mask.row(y)[x] = 255u;
        for (int x = 158; x < 285; ++x) dbl_mask.row(y)[x] = 255u;
    }
    EXPECT_TRUE(classify_visible_water_station(dbl_mask.view()) == std::optional<int>(0));
    const auto dbl_mark = detect_water_topology_pose(kSixPondRoute[0], dbl_mask.view(), 0.0, false);
    EXPECT_TRUE(dbl_mark.has_value() && *dbl_mark >= 540 && *dbl_mark <= 660);

    petit::Image sgl_mask(320, 180, petit::PixelFormat::Gray8, 0u);
    for (int y = 25; y < 95; ++y) {
        for (int x = 30; x < 150; ++x) sgl_mask.row(y)[x] = 255u;
    }
    EXPECT_TRUE(classify_visible_water_station(sgl_mask.view()) == std::optional<int>(1));
    EXPECT_TRUE(detect_water_topology_pose(kSixPondRoute[1], sgl_mask.view(), 0.0, true).has_value());

    SixPondRouteStateMachine a2_sm(/*start_index=*/1, /*target_laps=*/1);
    std::vector<std::string> a2_order;
    while (!a2_sm.reached_lap_limit()) {
        const auto& st = a2_sm.current_station();
        for (int i = 0; i < st.pond_count; ++i) {
            a2_order.emplace_back(st.ponds[static_cast<std::size_t>(i)]);
        }
        (void)a2_sm.advance_leg();
    }
    EXPECT_TRUE(a2_order == std::vector<std::string>({"A1", "B3", "B2", "B1", "A3", "A2"}));

    // R19 回归防错：偏位抬高双池 b1 必须正常锁 b1 且绝不被单池 a2 误吞
    petit::Image shifted_b1_mask(320, 180, petit::PixelFormat::Gray8, 0u);
    for (int y = 32; y < 106; ++y) {
        for (int x = 35; x < 170; ++x) shifted_b1_mask.row(y)[x] = 255u;
    }
    for (int y = 46; y < 84; ++y) {
        for (int x = 178; x < 285; ++x) shifted_b1_mask.row(y)[x] = 255u;
    }
    const auto shifted_b1_mark = detect_water_topology_pose(kSixPondRoute[2], shifted_b1_mask.view(), 0.3, false);
    EXPECT_TRUE(shifted_b1_mark.has_value() && *shifted_b1_mark >= 680 && *shifted_b1_mark <= 712);
    EXPECT_TRUE(!detect_water_topology_pose(kSixPondRoute[1], shifted_b1_mask.view(), 0.3, true).has_value());

    {
        FakeClock clock;
        RecordingTouchBackend backend;
        petit::TouchGuard touch(backend, petit::capability_for_backend(petit::BackendMode::Shizuku), &clock);
        petit::CoordMapper mapper(1280, 720);
        petit::TaskContext ctx{};
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        petit::VirtualJoystick stick(touch, mapper, clock);
        internal::SixPondAiModels ai{};
        internal::SixPondNavigator nav(ctx, stick, ai, false, false, false);

        petit::Image dual_raw(1280, 720, 3, 0u);
        dual_raw.fill_rect_bgr(petit::Rect{0, 0, 1280, 720}, 126, 132, 138);
        dual_raw.fill_rect_bgr(petit::Rect{160, 140, 520, 288}, 175, 148, 52);
        dual_raw.fill_rect_bgr(petit::Rect{720, 185, 320, 160}, 175, 148, 52);
        dual_raw.fill_rect_bgr(petit::Rect{670, 140, 60, 64}, 175, 148, 52);

        internal::LandingSnapshot snap{};
        EXPECT_TRUE(!nav.verify_station(kSixPondRoute[1], 1, dual_raw.view(), dual_raw.view(), &snap, false, 0.2, true));
        EXPECT_TRUE(nav.verify_station(kSixPondRoute[2], 2, dual_raw.view(), dual_raw.view(), &snap, false, 0.2, false));
    }
}

// 8. 双排六池空手自动切竿守卫测试
void test_empty_hand_auto_equips_rod() {
    using namespace petit;
    using namespace petit::six_pond;

    struct FakeOcr final : public IOcrProvider {
        std::vector<OcrHit> recognize(const ImageView&, const Rect&) override {
            return {OcrHit{"钓竿", {1010, 50, 80, 28}, 0.99}};
        }
    };

    {
        FakeClock clock;
        struct ClickHookTouch final : public ITouchBackend {
            std::function<void(int, int)> on_click;
            bool touch_down(int, int, int, int) override { return true; }
            bool touch_move(int, int, int, int) override { return true; }
            bool touch_up(int) override { return true; }
            bool click(int x, int y, int, int) override {
                if (on_click) on_click(x, y);
                return true;
            }
            bool swipe(int, int, int, int, int, int, int) override { return true; }
        } backend;
        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku), &clock);
        CoordMapper mapper(1280, 720);
        SequenceFrameSource frames;
        frames.frames.emplace_back(1280, 720, 3, 120u);
        FakeHudProbe hud;
        hud.rod = false;
        FakeOcr ocr;
        std::vector<std::string> logs;
        int rod_clicks = 0;

        backend.on_click = [&](int x, int y) {
            if (x >= 960 && x <= 1120 && y >= 20 && y <= 140) {
                ++rod_clicks;
                if (rod_clicks >= 2) {
                    hud.rod = true;
                }
            }
        };

        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.ocr = &ocr;
        ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

        bool stopped = false;
        const bool ok = internal::ensure_six_pond_rod_equipped(ctx, "开局", 1e18, 2, &stopped);
        EXPECT_TRUE(ok && !stopped && hud.rod && rod_clicks == 2);
    }

    {
        FakeClock clock;
        RecordingTouchBackend backend;
        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku), &clock);
        CoordMapper mapper(1280, 720);
        SequenceFrameSource frames;
        frames.frames.emplace_back(1280, 720, 3, 120u);
        FakeHudProbe hud;
        hud.rod = false;
        FakeOcr ocr;

        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.ocr = &ocr;

        bool stopped = false;
        const bool ok = internal::ensure_six_pond_rod_equipped(ctx, "开局", 1e18, 2, &stopped);
        EXPECT_TRUE(!ok && !stopped);
    }
}

// 9. 雪地极速复位找线：旋转寻水 + 回转向心推进锁站测试
void test_fast_snow_reacquire_rotates_to_best_water_and_walks() {
    using namespace petit;
    using namespace petit::six_pond;

    struct DirectionalSnowFrameSource final : public IFrameSource {
        int heading_dir = 0;
        int walk_steps_toward_water = 0;
        bool move_active = false;

        static Image make_snow_wall_frame() {
            Image img(1280, 720, 3, 0u);
            img.fill_rect_bgr(Rect{0, 0, 1280, 720}, 126, 132, 138);
            for (int y : {170, 260, 350, 455, 515, 580}) {
                img.fill_rect_bgr(Rect{80, y, 1120, 10}, 192, 195, 198);
            }
            img.fill_rect_bgr(Rect{463, 140, 10, 470}, 192, 195, 198);
            return img;
        }

        static Image make_corridor_water_frame(bool close_to_bank, int step_idx) {
            Image img = make_snow_wall_frame();
            const int y0 = close_to_bank ? 140 : 92;
            const int y1 = close_to_bank ? 428 : 196;
            img.fill_rect_bgr(Rect{160, y0, 445, y1 - y0}, 175, 148, 52);
            img.fill_rect_bgr(Rect{715, close_to_bank ? 205 : y0, 320, y1 - (close_to_bank ? 205 : y0)}, 175, 148, 52);
            img.fill_rect_bgr(Rect{600, y0, 120, close_to_bank ? 72 : 28}, 175, 148, 52);
            const int shift_y = 535 + (step_idx % 5) * 24;
            img.fill_rect_bgr(Rect{415, shift_y, 600, 18}, 74, 80, 88);
            return img;
        }

        Result<Image> capture() override {
            if (heading_dir == 1) {
                if (move_active) {
                    ++walk_steps_toward_water;
                }
                const bool arrived = (walk_steps_toward_water >= 2);
                return Result<Image>::success(make_corridor_water_frame(arrived, walk_steps_toward_water));
            }
            return Result<Image>::success(make_snow_wall_frame());
        }
    } frames;

    FakeClock clock;
    struct TrackingTouch final : public ITouchBackend {
        DirectionalSnowFrameSource* fs = nullptr;
        int cam_last_x = 0;
        int cam_last_y = 0;
        bool cam_down = false;
        double cam_dx_sum = 0.0;

        void sync_dir() const {
            if (fs != nullptr) {
                const int q = static_cast<int>(std::lround(cam_dx_sum / 360.0));
                fs->heading_dir = ((q % 4) + 4) % 4;
            }
        }

        bool touch_down(int contact, int x, int y, int) override {
            if (contact == 0 && fs != nullptr) {
                fs->move_active = true;
            } else if (contact == 1) {
                cam_down = true;
                cam_last_x = x;
                cam_last_y = y;
            }
            return true;
        }
        bool touch_move(int contact, int x, int y, int) override {
            if (contact == 1 && cam_down) {
                const int dx = x - cam_last_x;
                const int dy = y - cam_last_y;
                if (std::abs(dx) >= std::abs(dy)) {
                    cam_dx_sum += static_cast<double>(dx);
                    sync_dir();
                }
                cam_last_x = x;
                cam_last_y = y;
            }
            return true;
        }
        bool touch_up(int contact) override {
            if (contact == 0 && fs != nullptr) {
                fs->move_active = false;
            } else if (contact == 1) {
                cam_down = false;
            }
            return true;
        }
        bool click(int, int, int, int) override { return true; }
        bool swipe(int x1, int y1, int x2, int y2, int, int, int) override {
            const int dx = x2 - x1;
            const int dy = y2 - y1;
            if (std::abs(dx) > std::abs(dy)) {
                cam_dx_sum += static_cast<double>(dx);
                sync_dir();
            }
            return true;
        }
    } backend;
    backend.fs = &frames;

    TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku), &clock);
    CoordMapper mapper(1280, 720);
    FakeHudProbe hud;
    TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &touch;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.hud_probe = &hud;

    VirtualJoystick stick(touch, mapper, clock);
    internal::SixPondAiModels ai{};
    internal::SixPondNavigator nav(ctx, stick, ai, /*use_onnx=*/false, /*enable_sprint=*/false, /*six_debug=*/false);
    nav.set_ppd(4.0, /*mark_converged=*/true);

    const auto res = nav.fast_reacquire_station_on_snow(kSixPondRoute[3], kSixPondRoute[0], /*current_leg=*/3);
    EXPECT_TRUE(!res.stopped);
    EXPECT_TRUE(frames.heading_dir == 1);
    EXPECT_TRUE(res.found);
    EXPECT_TRUE(res.advance_step == 1);
}

// 10. 六池专属去盲区 HUD 掩膜与鱼影精滤测试（验证半透明任务文字下 A1/B1/A3/B3 真鱼零误杀）
void test_six_pond_hud_mask_unblinds_transparent_quest_water() {
    using namespace petit;
    using namespace petit::six_pond;

    CoordMapper mapper(1280, 720);
    const Image mask = build_six_pond_hud_valid_mask_small(320, 180, &mapper);
    auto at_720 = [&](int x, int y) -> std::uint8_t {
        const int mx = std::clamp((x * 320) / 1280, 0, 319);
        const int my = std::clamp((y * 180) / 720, 0, 179);
        return mask.row(my)[mx];
    };
    // 真实不透明按钮与摇杆必须保持遮挡
    EXPECT_TRUE(at_720(640, 40) == 0u);
    EXPECT_TRUE(at_720(120, 120) == 0u);
    EXPECT_TRUE(at_720(266, 523) == 0u);
    EXPECT_TRUE(at_720(1150, 560) == 0u);

    // 此前被共享 build_pond_hud_valid_mask_small (x<335, y<245) 误杀的 5 条真实 B1 鱼影必须全部放行
    const std::vector<Point> previously_blinded = {
        {329, 195}, {256, 147}, {231, 230}, {317, 147}, {165, 236},
    };
    for (const Point& p : previously_blinded) {
        EXPECT_TRUE(at_720(p.x, p.y) == 255u);
    }

    Image frame(1280, 720, 3, 80u);
    Image water(320, 180, PixelFormat::Gray8, 0u);
    for (int y = 25; y < 95; ++y) {
        for (int x = 30; x < 145; ++x) water.row(y)[x] = 255u;
    }
    std::vector<FishDetBox> boxes;
    for (const Point& p : previously_blinded) {
        FishDetBox b{};
        b.x1 = static_cast<double>(p.x - 18);
        b.y1 = static_cast<double>(p.y - 12);
        b.x2 = static_cast<double>(p.x + 18);
        b.y2 = static_cast<double>(p.y + 12);
        b.score = 0.85;
        b.is_gold = false;
        boxes.push_back(b);
    }
    const auto kept = filter_six_pond_onnx_fish_boxes(frame.view(), mapper, boxes, water.view(), "all", 65.0, 470.0, 28.0);
    EXPECT_TRUE(kept.size() == previously_blinded.size());
}

// 11. 显式两级物理状态机、过道前右脱困方向、镜头震荡熔断与满速双池提前刹停测试
void test_physical_state_machine_and_anti_stall() {
    using namespace petit::six_pond;
    constexpr double kPi = 3.14159265358979323846;

    // (a) 宏观行次与路段分类 + 过道脱困必须向右前方（粉红地毯），严禁倒退角 (> +0.10π)
    EXPECT_TRUE(row_side_for_station(kSixPondRoute[0]) == SixPondRowSide::RowA);
    EXPECT_TRUE(row_side_for_station(kSixPondRoute[1]) == SixPondRowSide::RowA);
    EXPECT_TRUE(row_side_for_station(kSixPondRoute[2]) == SixPondRowSide::RowB);
    EXPECT_TRUE(row_side_for_station(kSixPondRoute[3]) == SixPondRowSide::RowB);

    const SixPondLegKind long_a = classify_leg_kind(kSixPondRoute[3], kSixPondRoute[0]);  // b2 -> a1
    const SixPondLegKind long_b = classify_leg_kind(kSixPondRoute[1], kSixPondRoute[2]);  // a2 -> b1
    const SixPondLegKind short_a = classify_leg_kind(kSixPondRoute[0], kSixPondRoute[1]); // a1 -> a2
    EXPECT_TRUE(long_a == SixPondLegKind::CorridorLong && long_b == SixPondLegKind::CorridorLong);
    EXPECT_TRUE(short_a == SixPondLegKind::EdgeShort);

    const double esc_corridor = corridor_escape_stick_rad(SixPondLegKind::CorridorLong, true);
    EXPECT_TRUE(esc_corridor <= 0.05 * kPi && esc_corridor >= -0.25 * kPi);

    // (b) 站内池侧状态免冗余微转判定
    // LeftPool 续钓同左池零微转；强重试永不跳过
    EXPECT_TRUE(should_skip_same_pond_pivot(SixPondPondSideState::LeftPool, "A3", 0.0, false, -2.4, -2.4, 380.0, 420.0));
    EXPECT_TRUE(!should_skip_same_pond_pivot(SixPondPondSideState::LeftPool, "A3", 0.0, true, -2.4, -2.4, 380.0, 420.0));
    // LeftPool 切到 RightPool 必须微转
    EXPECT_TRUE(!should_skip_same_pond_pivot(SixPondPondSideState::LeftPool, "A2", 0.0, false, -0.9, -2.4, 780.0, 420.0));
    // RightPool37 同侧近鱼跳过、大跨距 (>16°) 必须微转防 206px 拖红
    EXPECT_TRUE(should_skip_same_pond_pivot(SixPondPondSideState::RightPool37, "B2", 37.0, false, -1.25, -1.18, 700.0, 680.0));
    EXPECT_TRUE(!should_skip_same_pond_pivot(SixPondPondSideState::RightPool37, "B2", 37.0, false, -1.55, -1.18, 575.0, 680.0));
    // SinglePool 同半区跳过，西切东必转
    EXPECT_TRUE(should_skip_same_pond_pivot(SixPondPondSideState::SinglePool, "A1", 0.0, false, -2.42, -2.40, 320.0, 350.0));
    EXPECT_TRUE(!should_skip_same_pond_pivot(SixPondPondSideState::SinglePool, "A1", 0.0, false, -2.10, -2.40, 520.0, 350.0));

    // (c) turn_degrees 震荡熔断：复现 v3_r7 石坎边 -8° <-> +27° 跳变，第 2 次翻转立即熔断
    double prev_sign = 0.0;
    int flips = 0;
    EXPECT_TRUE(!detect_turn_oscillation_flip(-8.1, -35.4, prev_sign, flips));  // rem -> +27.3 (第 1 次翻转)
    EXPECT_TRUE(detect_turn_oscillation_flip(27.3, 35.2, prev_sign, flips));    // rem -> -7.9  (第 2 次翻转 -> 熔断!)
    // 单调收敛绝不误熔断
    double prev_mono = 0.0;
    int flips_mono = 0;
    EXPECT_TRUE(!detect_turn_oscillation_flip(-30.0, -15.0, prev_mono, flips_mono));
    EXPECT_TRUE(!detect_turn_oscillation_flip(-15.0, -12.0, prev_mono, flips_mono));
    EXPECT_TRUE(!detect_turn_oscillation_flip(-3.0, -2.5, prev_mono, flips_mono));
    EXPECT_TRUE(flips_mono == 0);
}

// 12. 六池专属甩狙 2.0：3 通道镜头平移抵消增益（kx / ky_up / ky_dn）与直达矢量单测
void test_six_pond_flick_cast_v2_gain_and_step() {
    using namespace petit::six_pond;

    // (a) 四场景映射准确
    EXPECT_TRUE(resolve_six_pond_flick_scene(-1, 0.0) == SixPondFlickScene::Left);
    EXPECT_TRUE(resolve_six_pond_flick_scene(1, 0.0) == SixPondFlickScene::Right0);
    EXPECT_TRUE(resolve_six_pond_flick_scene(1, 37.0) == SixPondFlickScene::Right37);
    EXPECT_TRUE(resolve_six_pond_flick_scene(0, 0.0) == SixPondFlickScene::Single);
    EXPECT_TRUE(resolve_six_pond_flick_scene(std::nullopt, 0.0) == SixPondFlickScene::Single);

    // (b) 3 通道冷启动先验体现真实 3/4 俯视与镜头平移不对称性（ky_up < kx），并按 DPI 等比缩放
    SixPondFlickGainStore store;
    const auto g720 = store.get(SixPondFlickScene::Right37, 1.0);
    EXPECT_TRUE(g720.ky_up < g720.kx);
    EXPECT_TRUE(g720.ky_up < g720.ky_dn);
    const auto g1080 = store.get(SixPondFlickScene::Right37, 1.29);
    EXPECT_TRUE(g1080.kx > g720.kx * 1.2);
    EXPECT_TRUE(g1080.ky_up > g720.ky_up * 1.2);

    // (c) 分轴滑动中位数收敛 + 硬底防毒化（0.46/0.54 异常低样本拒收）+ 离群值（>2.2x）过滤
    EXPECT_TRUE(!store.observe_x(SixPondFlickScene::Right0, 0.46)); // 硬底 0.95 拦截 v3_r12 毒化样本
    EXPECT_TRUE(!store.observe_y(SixPondFlickScene::Right0, -100.0, 0.40));
    EXPECT_TRUE(store.observe_x(SixPondFlickScene::Left, 1.60));
    EXPECT_TRUE(store.observe_x(SixPondFlickScene::Left, 1.70));
    EXPECT_TRUE(!store.observe_x(SixPondFlickScene::Left, 3.50)); // 超上限 (kMaxGain=3.00) 过滤
    EXPECT_TRUE(store.observe_y(SixPondFlickScene::Left, -120.0, 0.80));
    EXPECT_TRUE(store.observe_y(SixPondFlickScene::Left, -150.0, 0.84));
    EXPECT_TRUE(store.observe_y(SixPondFlickScene::Left, 80.0, 1.48));
    EXPECT_TRUE(store.observe_y(SixPondFlickScene::Left, 70.0, 1.52));
    const auto gl = store.get(SixPondFlickScene::Left, 1.0);
    EXPECT_TRUE(gl.calibrated_x());
    EXPECT_TRUE(gl.calibrated_y(-50.0));
    EXPECT_TRUE(gl.calibrated_y(50.0));
    EXPECT_TRUE(std::abs(gl.kx - 1.65) < 0.02);
    EXPECT_TRUE(std::abs(gl.ky_up - 0.82) < 0.02);
    EXPECT_TRUE(std::abs(gl.ky_dn - 1.50) < 0.02);

    // (d) 向上抛与向下抛采用不同纵向增益，且单步上限 <=240px 与超限圆盘保向射线裁剪
    const auto step_up = compute_six_pond_flick_step(0.0, 0.0, 0.0, -80.0, gl, /*step_idx=*/0, 420.0);
    const auto step_dn = compute_six_pond_flick_step(0.0, 0.0, 0.0, 80.0, gl, /*step_idx=*/0, 420.0);
    EXPECT_TRUE(std::abs(step_up.next_sy) > std::abs(step_dn.next_sy) * 1.7);
    EXPECT_TRUE(!step_up.boundary_clipped);

    const auto step_far = compute_six_pond_flick_step(0.0, 0.0, 400.0, -400.0, gl, /*step_idx=*/0, 420.0);
    EXPECT_TRUE(std::hypot(step_far.delta_sx, step_far.delta_sy) <= 240.5);
    const auto step_clip = compute_six_pond_flick_step(350.0, 0.0, 300.0, 0.0, gl, /*step_idx=*/0, 420.0);
    EXPECT_TRUE(step_clip.boundary_clipped);
    EXPECT_TRUE(std::hypot(step_clip.next_sx, step_clip.next_sy) <= 420.5);
}

// 13. 方案 A Stage A2：基于 pool_box 与 divider_x_720 的视觉闭环岸位规划器单测
void test_closed_loop_pivot_planner_stage_a2() {
    using namespace petit::six_pond;
    constexpr double kPi = 3.14159265358979323846;

    SixPondPoolBox left_box{true, 180.0, 140.0, 560.0, 380.0, 360.0, 260.0};
    SixPondPoolBox right_box{true, 650.0, 140.0, 1080.0, 380.0, 860.0, 250.0};

    // (a) Stage A8f（171 竿全历史 A3/B3 控制变量统计）：
    // 脚位重偏隔堤右侧（div_x=560 -> offset=+80px）时在 [-141.3°, -139.0°] 甜区跨步 195..250ms（避开 310..375ms 撞块陷阱）；
    // 未重偏（div_x=626 -> offset=+14px）使用 175ms@0.60 甜区角直入左池。
    const auto cross_left = plan_six_pond_body_pivot(
        SixPondPondSideState::Center, "B3", 0.0, /*force_strong=*/false,
        /*station_pivoted=*/false, /*pool_changed=*/true, -1.57, 640.0,
        420.0, 220.0, 640.0, 450.0, left_box, /*divider_x_720=*/560.0);
    EXPECT_TRUE(cross_left.should_pivot);
    EXPECT_TRUE(cross_left.dur_s >= 0.23 && cross_left.dur_s <= 0.255 && cross_left.mag >= 0.64);
    EXPECT_TRUE(cross_left.angle_rad <= -0.772 * kPi && cross_left.angle_rad >= -0.785 * kPi);

    const auto cross_left_near_div = plan_six_pond_body_pivot(
        SixPondPondSideState::Center, "A3", 0.0, /*force_strong=*/false,
        /*station_pivoted=*/false, /*pool_changed=*/true, -1.57, 640.0,
        428.0, 239.0, 640.0, 450.0, left_box, /*divider_x_720=*/626.0);
    EXPECT_TRUE(cross_left_near_div.should_pivot);
    EXPECT_TRUE(cross_left_near_div.dur_s >= 0.17 && cross_left_near_div.dur_s <= 0.18 && cross_left_near_div.mag <= 0.61);
    EXPECT_TRUE(cross_left_near_div.angle_rad <= -0.772 * kPi && cross_left_near_div.angle_rad >= -0.785 * kPi);

    // 若已在左池同池续钓且未重偏（div_x=635），必须 0ms 跳过微转
    const auto skip_left = plan_six_pond_body_pivot(
        SixPondPondSideState::LeftPool, "B3", 0.0, /*force_strong=*/false,
        /*station_pivoted=*/true, /*pool_changed=*/false, -2.45, 420.0,
        390.0, 260.0, 640.0, 450.0, left_box, /*divider_x_720=*/635.0);
    EXPECT_TRUE(!skip_left.should_pivot);

    // (b) 复现 v3_r17 外墙连红 vs a1_v040 Fail #4 左偏砖角：
    // 脚位已在右池正前（div_x=580 -> offset=+60px）：严禁 -45° 大角横跨外墙，改为朝右池水心正北偏东轻微对正
    const auto right_already_clear = plan_six_pond_body_pivot(
        SixPondPondSideState::Center, "A2", 0.0, /*force_strong=*/false,
        /*station_pivoted=*/false, /*pool_changed=*/true, -1.57, 640.0,
        920.0, 260.0, 640.0, 450.0, right_box, /*divider_x_720=*/580.0);
    EXPECT_TRUE(right_already_clear.should_pivot);
    EXPECT_TRUE(right_already_clear.angle_rad <= -0.34 * kPi && right_already_clear.angle_rad >= -0.46 * kPi);
    EXPECT_TRUE(right_already_clear.dur_s <= 0.145);

    // 脚位偏在隔堤左侧（div_x=645 -> offset=-5px）：必须以更长步距右跨隔堤防砖角红球
    const auto right_need_cross = plan_six_pond_body_pivot(
        SixPondPondSideState::LeftPool, "A2", 0.0, /*force_strong=*/false,
        /*station_pivoted=*/true, /*pool_changed=*/true, -2.45, 400.0,
        743.0, 365.0, 640.0, 450.0, right_box, /*divider_x_720=*/645.0);
    EXPECT_TRUE(right_need_cross.should_pivot);
    EXPECT_TRUE(right_need_cross.angle_rad >= -0.34 * kPi && right_need_cross.angle_rad <= -0.25 * kPi);
    EXPECT_TRUE(right_need_cross.dur_s >= 0.195);

    // (c) 右池同池续钓免冗余微转；R25 验证右池 +37° 三态分流 + 两段式 L 型微转与 bias=0° 隔离
    const auto skip_right = plan_six_pond_body_pivot(
        SixPondPondSideState::RightPool, "A2", 0.0, /*force_strong=*/false,
        /*station_pivoted=*/true, /*pool_changed=*/false, right_already_clear.angle_rad, 860.0,
        820.0, 280.0, 640.0, 450.0, right_box, /*divider_x_720=*/580.0);
    EXPECT_TRUE(!skip_right.should_pivot);
    EXPECT_TRUE(!skip_right.has_face_tap);

    // 态 1a：Center -> B2 +37°（R26：一段 -0.25π 顺步道右滑 0.72/215ms + 二段原地转正面水 [-0.65π,-0.58π] 0.56/95ms）
    const auto right_bias37 = plan_six_pond_body_pivot(
        SixPondPondSideState::Center, "B2", 37.0, /*force_strong=*/false,
        /*station_pivoted=*/false, /*pool_changed=*/true, -1.57, 640.0,
        750.0, 236.0, 640.0, 450.0, right_box, std::nullopt);
    EXPECT_TRUE(right_bias37.should_pivot);
    EXPECT_TRUE(right_bias37.has_face_tap);
    EXPECT_TRUE(std::abs(right_bias37.angle_rad - (-0.25 * kPi)) < 1e-6);
    EXPECT_TRUE(std::abs(right_bias37.mag - 0.72) < 1e-6);
    EXPECT_TRUE(std::abs(right_bias37.dur_s - 0.215) < 1e-6);
    EXPECT_TRUE(std::abs(right_bias37.settle_s - 0.040) < 1e-6);
    EXPECT_TRUE(right_bias37.face_angle_rad >= -0.58 * kPi - 1e-6 &&
                right_bias37.face_angle_rad <= -0.50 * kPi + 1e-6);
    EXPECT_TRUE(std::abs(right_bias37.face_mag - 0.60) < 1e-6);
    EXPECT_TRUE(std::abs(right_bias37.face_dur_s - 0.145) < 1e-6);

    // 态 1b：LeftPool / LeftPool37 -> B2/A2 +37° 换池走顺步道 L 型两段微转（R42: 一段 245ms 落南岸中段防顶东角）
    const auto right_bias37_from_left = plan_six_pond_body_pivot(
        SixPondPondSideState::LeftPool, "B2", 37.0, /*force_strong=*/false,
        /*station_pivoted=*/true, /*pool_changed=*/true, -2.45, 420.0,
        580.0, 236.0, 640.0, 450.0, right_box, std::nullopt);
    EXPECT_TRUE(right_bias37_from_left.should_pivot);
    EXPECT_TRUE(right_bias37_from_left.has_face_tap);
    EXPECT_TRUE(std::abs(right_bias37_from_left.angle_rad - (-0.25 * kPi)) < 1e-6);
    EXPECT_TRUE(std::abs(right_bias37_from_left.mag - 0.72) < 1e-6);
    EXPECT_TRUE(std::abs(right_bias37_from_left.dur_s - 0.245) < 1e-6);
    const auto right_bias37_from_left37 = plan_six_pond_body_pivot(
        SixPondPondSideState::LeftPool37, "A2", 37.0, /*force_strong=*/false,
        /*station_pivoted=*/true, /*pool_changed=*/true, -1.75, 420.0,
        580.0, 236.0, 640.0, 450.0, right_box, std::nullopt);
    EXPECT_TRUE(right_bias37_from_left37.should_pivot && right_bias37_from_left37.has_face_tap);
    EXPECT_TRUE(std::abs(right_bias37_from_left37.dur_s - 0.245) < 1e-6);
    EXPECT_TRUE(right_bias37_from_left.face_angle_rad >= -0.58 * kPi - 1e-6 &&
                right_bias37_from_left.face_angle_rad <= -0.50 * kPi + 1e-6);
    EXPECT_TRUE(std::abs(right_bias37_from_left.face_mag - 0.60) < 1e-6);
    EXPECT_TRUE(std::abs(right_bias37_from_left.face_dur_s - 0.145) < 1e-6);

    // 态 1c（R42）：已在 RightPool37 + force_strong 严禁再按 -45° 右滑撞东墙（防东墙红球与镜头防穿墙自动右甩），
    // 直接原地偏左 -0.58π (-104.4°) 0.64/165ms 正对池心！
    const auto right_bias37_strong = plan_six_pond_body_pivot(
        SixPondPondSideState::RightPool37, "B2", 37.0, /*force_strong=*/true,
        /*station_pivoted=*/true, /*pool_changed=*/false, -0.40 * kPi, 640.0,
        640.0, 200.0, 640.0, 450.0,
        SixPondPoolBox{true, 540.0, 140.0, 740.0, 320.0, 640.0, 220.0}, std::nullopt);
    EXPECT_TRUE(right_bias37_strong.should_pivot);
    EXPECT_TRUE(!right_bias37_strong.has_face_tap);
    EXPECT_TRUE(std::abs(right_bias37_strong.angle_rad - (-0.58 * kPi)) < 1e-6);
    EXPECT_TRUE(std::abs(right_bias37_strong.mag - 0.64) < 1e-6);
    EXPECT_TRUE(std::abs(right_bias37_strong.dur_s - 0.165) < 1e-6);
    EXPECT_TRUE(std::abs(right_bias37_strong.settle_s - 0.036) < 1e-6);

    const auto right_bias37_strong_clear = plan_six_pond_body_pivot(
        SixPondPondSideState::RightPool37, "B2", 37.0, /*force_strong=*/true,
        /*station_pivoted=*/true, /*pool_changed=*/false, -0.40 * kPi, 640.0,
        640.0, 200.0, 640.0, 450.0,
        SixPondPoolBox{true, 540.0, 140.0, 740.0, 320.0, 640.0, 220.0}, std::nullopt,
        SixPondShoreMargins{true, 20.0, 88.0});
    EXPECT_TRUE(right_bias37_strong_clear.should_pivot && !right_bias37_strong_clear.has_face_tap);
    EXPECT_TRUE(std::abs(right_bias37_strong_clear.angle_rad - (-0.58 * kPi)) < 1e-6);
    EXPECT_TRUE(std::abs(right_bias37_strong_clear.dur_s - 0.165) < 1e-6);

    // 态 2：RightPool37 刚钓获后（station_pivoted=false, !pool_changed, !force_strong）原地 135ms 彻底转正角平分线不右移
    const auto right_bias37_post_catch = plan_six_pond_body_pivot(
        SixPondPondSideState::RightPool37, "A2", 37.0, /*force_strong=*/false,
        /*station_pivoted=*/false, /*pool_changed=*/false, -0.60 * kPi, 720.0,
        750.0, 236.0, 640.0, 450.0, right_box, std::nullopt);
    EXPECT_TRUE(right_bias37_post_catch.should_pivot);
    EXPECT_TRUE(!right_bias37_post_catch.has_face_tap);
    EXPECT_TRUE(right_bias37_post_catch.angle_rad >= -0.58 * kPi - 1e-6 &&
                right_bias37_post_catch.angle_rad <= -0.50 * kPi + 1e-6);
    EXPECT_TRUE(std::abs(right_bias37_post_catch.mag - 0.60) < 1e-6);
    EXPECT_TRUE(std::abs(right_bias37_post_catch.dur_s - 0.135) < 1e-6);
    EXPECT_TRUE(std::abs(right_bias37_post_catch.settle_s - 0.036) < 1e-6);

    // 态 3a：RightPool37 同池已对正续钓（station_pivoted=true，角度差 <=0.42）直接 0ms 跳过
    const auto right_bias37_skip = plan_six_pond_body_pivot(
        SixPondPondSideState::RightPool37, "A2", 37.0, /*force_strong=*/false,
        /*station_pivoted=*/true, /*pool_changed=*/false, -0.55 * kPi, 720.0,
        600.0, 230.0, 640.0, 450.0, right_box, std::nullopt);
    EXPECT_TRUE(!right_bias37_skip.should_pivot);
    EXPECT_TRUE(!right_bias37_skip.has_face_tap);

    // 态 3b：RightPool37 同池已对正但角度差 >0.42 时轻微转正（115ms，无二段）
    const auto right_bias37_adjust = plan_six_pond_body_pivot(
        SixPondPondSideState::RightPool37, "A2", 37.0, /*force_strong=*/false,
        /*station_pivoted=*/true, /*pool_changed=*/false, -0.35 * kPi, 720.0,
        520.0, 230.0, 640.0, 450.0, right_box, std::nullopt);
    EXPECT_TRUE(right_bias37_adjust.should_pivot);
    EXPECT_TRUE(!right_bias37_adjust.has_face_tap);
    EXPECT_TRUE(right_bias37_adjust.angle_rad >= -0.58 * kPi - 1e-6 &&
                right_bias37_adjust.angle_rad <= -0.50 * kPi + 1e-6);
    EXPECT_TRUE(std::abs(right_bias37_adjust.mag - 0.58) < 1e-6);
    EXPECT_TRUE(std::abs(right_bias37_adjust.dur_s - 0.115) < 1e-6);
    EXPECT_TRUE(std::abs(right_bias37_adjust.settle_s - 0.032) < 1e-6);

    // R37：already_right_of_div 在 force_strong 失败重试（非贴坎）时朝右池水心对正 [-0.46π, -0.36π] 0.60/165ms，禁止正北撞入 curb=12px
    const auto right_clear_strong = plan_six_pond_body_pivot(
        SixPondPondSideState::RightPool, "A2", 0.0, /*force_strong=*/true,
        /*station_pivoted=*/true, /*pool_changed=*/false, -0.40 * kPi, 860.0,
        920.0, 260.0, 640.0, 450.0, right_box, /*divider_x_720=*/580.0);
    EXPECT_TRUE(right_clear_strong.should_pivot);
    EXPECT_TRUE(!right_clear_strong.has_face_tap);
    EXPECT_TRUE(std::abs(right_clear_strong.mag - 0.60) < 1e-6);
    EXPECT_TRUE(std::abs(right_clear_strong.dur_s - 0.165) < 1e-6);
    EXPECT_TRUE(right_clear_strong.angle_rad >= -0.46 * kPi - 1e-6 &&
                right_clear_strong.angle_rad <= -0.36 * kPi + 1e-6);

    // (d) Stage A6b+A8b：左抬高池（A3/B3）远北隔堤凹角物理死区精滤（cx>=460,cy<=135）；
    // 南半区 cy>=298 经红十字实景核查确认为真实鱼影，放行交由 L 型绕块步进主动钓起。
    EXPECT_TRUE(is_unreachable_six_pond_left_dead_zone(-1, 0.0, 518.0, 126.0));
    EXPECT_TRUE(is_unreachable_six_pond_left_dead_zone(-1, 0.0, 465.0, 130.0));
    EXPECT_TRUE(is_unreachable_six_pond_left_dead_zone(-1, 0.0, 512.0, 132.0));
    EXPECT_TRUE(is_unreachable_six_pond_left_dead_zone(-1, 0.0, 539.0, 121.0));
    EXPECT_TRUE(!is_unreachable_six_pond_left_dead_zone(-1, 0.0, 445.0, 299.0));
    EXPECT_TRUE(!is_unreachable_six_pond_left_dead_zone(-1, 0.0, 434.0, 319.0));
    EXPECT_TRUE(!is_unreachable_six_pond_left_dead_zone(-1, 0.0, 390.0, 336.0));
    EXPECT_TRUE(!is_unreachable_six_pond_left_dead_zone(-1, 0.0, 488.0, 376.0));
    EXPECT_TRUE(!is_unreachable_six_pond_left_dead_zone(-1, 0.0, 497.0, 149.0));
    EXPECT_TRUE(!is_unreachable_six_pond_left_dead_zone(-1, 0.0, 456.0, 151.0));
    EXPECT_TRUE(!is_unreachable_six_pond_left_dead_zone(-1, 0.0, 417.0, 257.0));
    EXPECT_TRUE(!is_unreachable_six_pond_left_dead_zone(-1, 0.0, 420.0, 126.0));
    EXPECT_TRUE(!is_unreachable_six_pond_left_dead_zone(1, 0.0, 518.0, 126.0));
    EXPECT_TRUE(!is_unreachable_six_pond_left_dead_zone(1, 0.0, 750.0, 350.0));
    EXPECT_TRUE(!is_unreachable_six_pond_left_dead_zone(0, 0.0, 518.0, 126.0));
    EXPECT_TRUE(!is_unreachable_six_pond_left_dead_zone(0, 0.0, 350.0, 340.0));
    EXPECT_TRUE(!is_unreachable_six_pond_left_dead_zone(-1, 37.0, 518.0, 320.0));
}

void test_six_pond_aim_judgements_config_parsing() {
    using petit::six_pond::SixPondFishingConfig;
    const auto def_cfg = SixPondFishingConfig::from_json("{}");
    EXPECT_TRUE(def_cfg.six_pond_aim_judgements == 2);
    EXPECT_TRUE(def_cfg.six_pond_turbo_v4);

    EXPECT_TRUE(SixPondFishingConfig::from_json(R"({"six_pond_aim_judgements":2})").six_pond_aim_judgements == 2);
    EXPECT_TRUE(SixPondFishingConfig::from_json(R"({"six_pond_aim_judgements":3})").six_pond_aim_judgements == 3);
    EXPECT_TRUE(SixPondFishingConfig::from_json(R"({"six_pond_aim_judgements":4})").six_pond_aim_judgements == 4);
    EXPECT_TRUE(SixPondFishingConfig::from_json(R"({"six_pond_aim_judgements":0})").six_pond_aim_judgements == 0);
    EXPECT_TRUE(SixPondFishingConfig::from_json(R"({"six_pond_aim_judgements":"auto"})").six_pond_aim_judgements == 0);
    EXPECT_TRUE(SixPondFishingConfig::from_json(R"({"six_pond_aim_judgements":"3"})").six_pond_aim_judgements == 3);
    // 非法取值保持默认 2
    EXPECT_TRUE(SixPondFishingConfig::from_json(R"({"six_pond_aim_judgements":99})").six_pond_aim_judgements == 2);
    EXPECT_TRUE(SixPondFishingConfig::from_json(R"({"six_pond_aim_judgements":1})").six_pond_aim_judgements == 2);
}

// ----------------------------------------------------------------------------
// 15. 六池 4.0 极速抛竿端到端行为单测（合成帧 + FakeClock + TouchEvent 轨迹）
// ----------------------------------------------------------------------------
struct TurboCastTouchEvent {
    double ts = 0.0;
    std::string op;
    int contact = 0;
    int x = 0;
    int y = 0;
};

class TurboCastRecordingTouch final : public petit::ITouchBackend {
public:
    FakeClock* clock = nullptr;
    std::vector<TurboCastTouchEvent> events;

    bool touch_down(int contact, int x, int y, int) override {
        events.push_back({clock ? clock->now_s() : 0.0, "down", contact, x, y});
        return true;
    }
    bool touch_move(int contact, int x, int y, int) override {
        events.push_back({clock ? clock->now_s() : 0.0, "move", contact, x, y});
        return true;
    }
    bool touch_up(int contact) override {
        events.push_back({clock ? clock->now_s() : 0.0, "up", contact, 0, 0});
        return true;
    }
    bool click(int x, int y, int contact, int) override {
        events.push_back({clock ? clock->now_s() : 0.0, "click", contact, x, y});
        return true;
    }
    bool swipe(int, int, int, int, int, int, int) override { return true; }
};

class TurboCastLambdaFrames final : public petit::IFrameSource {
public:
    explicit TurboCastLambdaFrames(std::function<petit::Image(int)> fn) : fn_(std::move(fn)) {}
    petit::Result<petit::Image> capture() override {
        ++captures;
        return petit::Result<petit::Image>::success(fn_(captures));
    }
    int captures = 0;

private:
    std::function<petit::Image(int)> fn_;
};

petit::Image make_water_bg_frame(int variant_id) {
    petit::Image img(1280, 720, 3);
    img.fill_bgr(155, 110, 40);
    // 随 variant_id 变动可见区域像素，用于可控区分「同帧缓存重读」与「真实新渲染帧」。
    const std::uint8_t v = static_cast<std::uint8_t>(40 + (variant_id * 37) % 180);
    img.fill_rect_bgr(petit::Rect{200, 120, 420, 260}, v, static_cast<std::uint8_t>(255 - v), 120);
    return img;
}

void draw_red_knob_circle(petit::Image& img, petit::Point c, int r) {
    const int y0 = std::max(0, c.y - r);
    const int y1 = std::min(img.height() - 1, c.y + r);
    const int x0 = std::max(0, c.x - r);
    const int x1 = std::min(img.width() - 1, c.x + r);
    for (int y = y0; y <= y1; ++y) {
        std::uint8_t* row = img.row(y);
        for (int x = x0; x <= x1; ++x) {
            const int dx = x - c.x;
            const int dy = y - c.y;
            if (dx * dx + dy * dy <= r * r) {
                row[x * 3 + 0] = 25;
                row[x * 3 + 1] = 30;
                row[x * 3 + 2] = 235;
            }
        }
    }
}

petit::BobberHit make_turbo_bobber(petit::BobberState st, petit::Point center, double conf = 0.92) {
    petit::BobberHit bh{};
    bh.state = st;
    bh.center = center;
    bh.scale = 1.0;
    bh.ai_used = true;
    bh.ai_confidence = conf;
    if (st == petit::BobberState::Hit) {
        bh.ai_label = petit::ReticleClass::Solid;
        bh.ai_probs = {0.01, std::max(0.0, 0.98 - conf), conf, 0.01};
    } else if (st == petit::BobberState::Miss) {
        bh.ai_label = petit::ReticleClass::Miss;
        bh.ai_probs = {0.02, conf, 0.03, 0.03};
    } else if (st == petit::BobberState::Red) {
        bh.ai_label = petit::ReticleClass::Red;
        bh.ai_probs = {0.01, 0.02, 0.02, conf};
    }
    return bh;
}

double test_720p_dpi_ratio() {
    const int phys_short = petit::resolve_display_short_side(720, 0);
    const int eff_dpi = petit::resolve_display_dpi(phys_short, 0);
    return std::clamp(petit::reticle_radial_gain_720(phys_short, eff_dpi) / 1.72, 0.55, 2.20);
}

// 15A. 近靶 err_px<=3 未触边绝不误判 Clamped/edge_saturated，且真触边饱和必报 Clamped
void test_turbo_cast_v4_near_target_not_clamped_vs_real_edge_saturated() {
    using namespace petit;
    using namespace petit::six_pond;
    const double dpi_r = test_720p_dpi_ratio();

    // (a) j=1 落到距鱼 2px（仍虚线），进入 j=2 原位复核转实线 -> HitCast（非 Clamped）
    {
        FakeClock clock;
        TurboCastRecordingTouch backend;
        backend.clock = &clock;
        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku), &clock);
        CoordMapper mapper(1280, 720);
        FakeHudProbe hud;
        VisionBundle vision;
        SixPondFishingConfig cfg = SixPondFishingConfig::from_json("{}");
        cfg.use_onnx = false;
        internal::SixPondAiModels ai{};
        FishingFunnel funnel;
        SixPondFlickGainStore gains;
        (void)gains.observe_x(SixPondFlickScene::Single, 1.35 * dpi_r, dpi_r);
        (void)gains.observe_y(SixPondFlickScene::Single, -50.0, 0.90 * dpi_r, dpi_r);
        std::uint64_t fseq = 0;

        int cap_idx = 0;
        int j1_settle_calls = 0;
        TurboCastLambdaFrames frames([&](int n) {
            cap_idx = n;
            return make_water_bg_frame(n);
        });
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.vision = &vision;

        internal::SixPondTurboCastParams p{};
        p.ctx = &ctx;
        p.cfg = &cfg;
        p.ai = &ai;
        p.funnel = &funnel;
        p.flick_gains = &gains;
        p.frame_seq = &fseq;
        p.pond_id = "A1";
        p.target_xy = Point{640, 260};
        p.feet_pt = Point{640, 450};
        p.scene = SixPondFlickScene::Single;
        p.max_judgements = 2;
        p.live_fish_detect_fn = [](const ImageView&) {
            FishShadow f{};
            f.cx = 640;
            f.cy = 260;
            f.score = 0.90;
            return std::vector<FishShadow>{f};
        };
        p.bobber_detect_fn = [&](const ImageView&, std::optional<Point>) {
            int moves = 0;
            for (const auto& ev : backend.events) {
                if (ev.op == "move") ++moves;
            }
            if (moves == 0) {
                return make_turbo_bobber(BobberState::Miss, Point{580, 260});
            }
            ++j1_settle_calls;
            // R27：j=1 稳态 2 帧（seen_frames=1 + 16ms）保持距鱼 2px 虚线；第 3 帧（j=2 原位复核）转实线并稳住
            if (j1_settle_calls <= 2) {
                return make_turbo_bobber(BobberState::Miss, Point{638, 260});
            }
            return make_turbo_bobber(BobberState::Hit, Point{639, 260}, 0.93);
        };

        const AimCastOutcome res = internal::run_six_pond_turbo_cast_v4(p);
        EXPECT_TRUE(res.status == AimCastStatus::HitCast);
        EXPECT_TRUE(res.cast_released && res.hit_fish);
        EXPECT_TRUE(!res.clamped);
        EXPECT_TRUE(cap_idx >= 5);
    }

    // (b) j=1 落到距鱼 2px 且全程保持虚线 -> 退出为 Cancelled，严禁误标 Clamped
    {
        FakeClock clock;
        TurboCastRecordingTouch backend;
        backend.clock = &clock;
        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku), &clock);
        CoordMapper mapper(1280, 720);
        FakeHudProbe hud;
        VisionBundle vision;
        SixPondFishingConfig cfg = SixPondFishingConfig::from_json("{}");
        cfg.use_onnx = false;
        internal::SixPondAiModels ai{};
        FishingFunnel funnel;
        SixPondFlickGainStore gains;
        (void)gains.observe_x(SixPondFlickScene::Single, 1.35 * dpi_r, dpi_r);
        std::uint64_t fseq = 0;

        TurboCastLambdaFrames frames([&](int n) { return make_water_bg_frame(n); });
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.vision = &vision;

        internal::SixPondTurboCastParams p{};
        p.ctx = &ctx;
        p.cfg = &cfg;
        p.ai = &ai;
        p.funnel = &funnel;
        p.flick_gains = &gains;
        p.frame_seq = &fseq;
        p.pond_id = "B2";
        p.target_xy = Point{640, 260};
        p.feet_pt = Point{640, 450};
        p.scene = SixPondFlickScene::Right0;
        p.max_judgements = 2;
        p.live_fish_detect_fn = [](const ImageView&) {
            FishShadow f{};
            f.cx = 640;
            f.cy = 260;
            f.score = 0.90;
            return std::vector<FishShadow>{f};
        };
        p.bobber_detect_fn = [&](const ImageView&, std::optional<Point>) {
            int moves = 0;
            for (const auto& ev : backend.events) {
                if (ev.op == "move") ++moves;
            }
            if (moves == 0) return make_turbo_bobber(BobberState::Miss, Point{580, 260});
            return make_turbo_bobber(BobberState::Miss, Point{638, 260});
        };

        const AimCastOutcome res = internal::run_six_pond_turbo_cast_v4(p);
        EXPECT_TRUE(res.status == AimCastStatus::Cancelled);
        EXPECT_TRUE(!res.clamped);
        EXPECT_TRUE(!res.cast_released);
    }

    // (c) 真触边饱和：j=1 顶满 drag_x1=1267 且落点距鱼 40px (15 < d_after <= 55，绕开 out_of_range)，
    // 真实走入 j=2 的 edge_saturated 分支（step_clipped && cur_err_d > 15 && move_dist < 2）-> 必报 Clamped
    {
        FakeClock clock;
        TurboCastRecordingTouch backend;
        backend.clock = &clock;
        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku), &clock);
        CoordMapper mapper(1280, 720);
        FakeHudProbe hud;
        VisionBundle vision;
        SixPondFishingConfig cfg = SixPondFishingConfig::from_json("{}");
        cfg.use_onnx = false;
        internal::SixPondAiModels ai{};
        FishingFunnel funnel;
        SixPondFlickGainStore gains;
        (void)gains.observe_x(SixPondFlickScene::Right0, 1.00 * dpi_r, dpi_r);
        std::uint64_t fseq = 0;

        TurboCastLambdaFrames frames([&](int n) { return make_water_bg_frame(n); });
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.vision = &vision;

        internal::SixPondTurboCastParams p{};
        p.ctx = &ctx;
        p.cfg = &cfg;
        p.ai = &ai;
        p.funnel = &funnel;
        p.flick_gains = &gains;
        p.frame_seq = &fseq;
        p.pond_id = "B2";
        p.target_xy = Point{900, 260};
        p.feet_pt = Point{640, 450};
        p.scene = SixPondFlickScene::Right0;
        p.max_judgements = 2;
        p.live_fish_detect_fn = [](const ImageView&) {
            FishShadow f{};
            f.cx = 900;
            f.cy = 260;
            f.score = 0.90;
            return std::vector<FishShadow>{f};
        };
        int detect_after_j1 = 0;
        p.bobber_detect_fn = [&](const ImageView&, std::optional<Point>) {
            int moves = 0;
            for (const auto& ev : backend.events) {
                if (ev.op == "move") ++moves;
            }
            if (moves == 0) {
                return make_turbo_bobber(BobberState::Miss, Point{700, 260});
            }
            ++detect_after_j1;
            // j=1 顶满右边界 drag_x1=1267 后浮漂停在 860（距鱼 40px <= 55px，不触发 out_of_range，真实进入 j=2 edge_saturated）
            return make_turbo_bobber(BobberState::Miss, Point{860, 260});
        };

        const AimCastOutcome res = internal::run_six_pond_turbo_cast_v4(p);
        EXPECT_TRUE(res.status == AimCastStatus::Clamped);
        EXPECT_TRUE(res.clamped);
        EXPECT_TRUE(res.final_bobber.x == 860 && detect_after_j1 >= 2);
    }
}

// 15B. start_red_rescue 脱红后，confirm_red / red_ring 绝不读取过期红球值误走 strong_red_exempt
void test_turbo_cast_v4_no_stale_knob_red_exempt() {
    using namespace petit;
    using namespace petit::six_pond;

    for (bool test_confirm_red : {true, false}) {
        FakeClock clock;
        TurboCastRecordingTouch backend;
        backend.clock = &clock;
        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku), &clock);
        CoordMapper mapper(1280, 720);
        const Point cast_pt = mapper.cast_stick_center();
        FakeHudProbe hud;
        VisionBundle vision;
        SixPondFishingConfig cfg = SixPondFishingConfig::from_json("{}");
        cfg.use_onnx = false;
        internal::SixPondAiModels ai{};
        FishingFunnel funnel;
        SixPondFlickGainStore gains;
        std::uint64_t fseq = 0;

        bool rescue_done = false;
        int phase0_nonred_seen = 0;
        TurboCastLambdaFrames frames([&](int n) {
            // 让首帧落在 kCastInvalidEarlyCheckS (0.28s) 之后触发 start_red_rescue
            if (n == 1) {
                clock.sleep_s(0.20);
                Image img = make_water_bg_frame(n);
                draw_red_knob_circle(img, cast_pt, 28);
                return img;
            }
            Image img = make_water_bg_frame(n);
            // 一旦进入干撤拉回原点（最后一次 move 回到 cast_pt 附近），点亮红球让干撤快速确认
            if (rescue_done && !backend.events.empty()) {
                for (auto it = backend.events.rbegin(); it != backend.events.rend(); ++it) {
                    if (it->op == "move") {
                        if (std::hypot(static_cast<double>(it->x - cast_pt.x),
                                       static_cast<double>(it->y - cast_pt.y)) <= 4.0) {
                            draw_red_knob_circle(img, cast_pt, 28);
                        }
                        break;
                    }
                }
            }
            return img;
        });

        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.vision = &vision;

        internal::SixPondTurboCastParams p{};
        p.ctx = &ctx;
        p.cfg = &cfg;
        p.ai = &ai;
        p.funnel = &funnel;
        p.flick_gains = &gains;
        p.frame_seq = &fseq;
        p.pond_id = "A3";
        p.target_xy = Point{520, 260};
        p.feet_pt = Point{640, 450};
        p.scene = SixPondFlickScene::Left;
        p.max_judgements = 2;
        p.live_fish_detect_fn = [](const ImageView&) {
            FishShadow f{};
            f.cx = 520;
            f.cy = 260;
            f.score = 0.90;
            return std::vector<FishShadow>{f};
        };
        p.bobber_detect_fn = [&](const ImageView&, std::optional<Point>) {
            int moves = 0;
            for (const auto& ev : backend.events) {
                if (ev.op == "move") ++moves;
            }
            if (moves == 0) {
                return make_turbo_bobber(BobberState::None, Point{0, 0}, 0.0);
            }
            rescue_done = true;
            ++phase0_nonred_seen;
            if (test_confirm_red) {
                // 脱红后起手实线进 confirm_and_release，确认帧突红 -> confirm_red
                if (phase0_nonred_seen == 1) {
                    return make_turbo_bobber(BobberState::Hit, Point{520, 260}, 0.95);
                }
                return make_turbo_bobber(BobberState::Red, Point{520, 260}, 0.95);
            }
            // 脱红后 j=0 出 Miss，j=1 拖后连红 -> red_ring
            if (phase0_nonred_seen == 1) {
                return make_turbo_bobber(BobberState::Miss, Point{600, 260});
            }
            return make_turbo_bobber(BobberState::Red, Point{520, 260}, 0.95);
        };

        const AimCastOutcome res = internal::run_six_pond_turbo_cast_v4(p);
        EXPECT_TRUE(res.status == AimCastStatus::CastRejected);
        EXPECT_TRUE(!res.cast_released);

        // 核验：在 up(0) 之前必须执行了干撤回原点（cast_pt）的 move，绝非 0 拖拽直抬豁免
        std::vector<TurboCastTouchEvent> pre_up_moves;
        for (const auto& ev : backend.events) {
            if (ev.op == "up") break;
            if (ev.op == "move") pre_up_moves.push_back(ev);
        }
        EXPECT_TRUE(pre_up_moves.size() >= 6u);
        const auto& last_m = pre_up_moves.back();
        EXPECT_TRUE(std::hypot(static_cast<double>(last_m.x - cast_pt.x),
                               static_cast<double>(last_m.y - cast_pt.y)) <= 3.0);
    }
}

// 15C. confirm_and_release 增益回写扣除 Phase 0 偏移 (stick_x0, stick_y0) 且拦截 <1.15*dpi_ratio 毒化样本
void test_turbo_cast_v4_confirm_gain_offset_and_anti_poison() {
    using namespace petit;
    using namespace petit::six_pond;
    const double dpi_r = test_720p_dpi_ratio();

    // (a) Phase 0 经 start_red_rescue 产生非零 stick_x0 后，j=1 实线放竿须按 delta_sx = stick_x - stick_x0 算增益
    {
        FakeClock clock;
        TurboCastRecordingTouch backend;
        backend.clock = &clock;
        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku), &clock);
        CoordMapper mapper(1280, 720);
        const Point cast_pt = mapper.cast_stick_center();
        FakeHudProbe hud;
        VisionBundle vision;
        SixPondFishingConfig cfg = SixPondFishingConfig::from_json("{}");
        cfg.use_onnx = false;
        internal::SixPondAiModels ai{};
        FishingFunnel funnel;
        SixPondFlickGainStore gains;
        std::uint64_t fseq = 0;

        TurboCastLambdaFrames frames([&](int n) {
            if (n == 1) {
                clock.sleep_s(0.20);
                Image img = make_water_bg_frame(n);
                draw_red_knob_circle(img, cast_pt, 28);
                return img;
            }
            return make_water_bg_frame(n);
        });
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.vision = &vision;

        internal::SixPondTurboCastParams p{};
        p.ctx = &ctx;
        p.cfg = &cfg;
        p.ai = &ai;
        p.funnel = &funnel;
        p.flick_gains = &gains;
        p.frame_seq = &fseq;
        p.pond_id = "A1";
        p.target_xy = Point{760, 260};
        p.feet_pt = Point{640, 450};
        p.scene = SixPondFlickScene::Single;
        p.max_judgements = 2;
        p.live_fish_detect_fn = [](const ImageView&) {
            FishShadow f{};
            f.cx = 760;
            f.cy = 260;
            f.score = 0.90;
            return std::vector<FishShadow>{f};
        };
        p.bobber_detect_fn = [&](const ImageView&, std::optional<Point>) {
            int moves = 0;
            for (const auto& ev : backend.events) {
                if (ev.op == "move") ++moves;
            }
            if (moves == 0) return make_turbo_bobber(BobberState::None, Point{0, 0}, 0.0);
            if (moves <= 3) return make_turbo_bobber(BobberState::Miss, Point{600, 260});
            // j=1 拖完直接实线正中鱼影（cl_x = 160px）
            return make_turbo_bobber(BobberState::Hit, Point{760, 260}, 0.94);
        };

        const AimCastOutcome res = internal::run_six_pond_turbo_cast_v4(p);
        EXPECT_TRUE(res.status == AimCastStatus::HitCast);

        // 取出 Phase 0 rescue 终点（第 3 次 move）与 j=1 终点（最后一次 move）
        std::vector<TurboCastTouchEvent> moves;
        for (const auto& ev : backend.events) {
            if (ev.op == "move") moves.push_back(ev);
        }
        EXPECT_TRUE(moves.size() >= 5u);
        const double sx0 = static_cast<double>(moves[2].x - cast_pt.x);
        const double sx1 = static_cast<double>(moves.back().x - cast_pt.x);
        const double delta_sx = sx1 - sx0;
        EXPECT_TRUE(sx0 > 20.0 && delta_sx >= 26.0);
        const double expected_obs_kx = 160.0 / delta_sx;
        const double wrong_uncorrected_kx = 160.0 / sx1;
        EXPECT_TRUE(std::abs(expected_obs_kx - wrong_uncorrected_kx) > 0.30);

        const auto g_after = gains.get(SixPondFlickScene::Single, dpi_r);
        const auto g_prior = SixPondFlickGainStore::default_gain(SixPondFlickScene::Single, dpi_r);
        EXPECT_TRUE(g_after.samples_x == 1);
        const double expected_blended = std::clamp(0.5 * expected_obs_kx + 0.5 * g_prior.kx,
                                                   SixPondFlickGainStore::kMinKxBase * dpi_r,
                                                   SixPondFlickGainStore::kMaxGain);
        EXPECT_TRUE(std::abs(g_after.kx - expected_blended) < 0.03);
    }

    // (b) confirm_and_release 遇异常低闭合增益 (< 1.15 * dpi_ratio) 必须拒收防毒化
    {
        FakeClock clock;
        TurboCastRecordingTouch backend;
        backend.clock = &clock;
        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku), &clock);
        CoordMapper mapper(1280, 720);
        FakeHudProbe hud;
        VisionBundle vision;
        SixPondFishingConfig cfg = SixPondFishingConfig::from_json("{}");
        cfg.use_onnx = false;
        internal::SixPondAiModels ai{};
        FishingFunnel funnel;
        SixPondFlickGainStore gains;
        // 预先标记 y 已标定以进入 Warm (scale_x=0.90)，聚焦验证 confirm_and_release 对低 obs_kx (<1.15*dpi_r) 的防毒化拦截
        (void)gains.observe_y(SixPondFlickScene::Single, -50.0, 0.90 * dpi_r, dpi_r);
        std::uint64_t fseq = 0;

        TurboCastLambdaFrames frames([&](int n) { return make_water_bg_frame(n); });
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.vision = &vision;

        internal::SixPondTurboCastParams p{};
        p.ctx = &ctx;
        p.cfg = &cfg;
        p.ai = &ai;
        p.funnel = &funnel;
        p.flick_gains = &gains;
        p.frame_seq = &fseq;
        p.pond_id = "A1";
        p.target_xy = Point{760, 260};
        p.feet_pt = Point{640, 450};
        p.scene = SixPondFlickScene::Single;
        p.max_judgements = 2;
        p.live_fish_detect_fn = [](const ImageView&) {
            FishShadow f{};
            f.cx = 760;
            f.cy = 260;
            f.score = 0.90;
            return std::vector<FishShadow>{f};
        };
        p.bobber_detect_fn = [&](const ImageView&, std::optional<Point>) {
            int moves = 0;
            for (const auto& ev : backend.events) {
                if (ev.op == "move") ++moves;
            }
            if (moves == 0) return make_turbo_bobber(BobberState::Miss, Point{696, 260});
            // j=1 拖出 ~39px 后仅闭合 43px（obs_kx ≈ 1.106*dpi_r < 1.15*dpi_r），落入鱼中心 21px 实线直放但不污染 kx 存储
            return make_turbo_bobber(BobberState::Hit, Point{739, 260}, 0.88);
        };

        const AimCastOutcome res = internal::run_six_pond_turbo_cast_v4(p);
        EXPECT_TRUE(res.status == AimCastStatus::HitCast);
        EXPECT_TRUE(gains.get(SixPondFlickScene::Single, dpi_r).samples_x == 0);
    }
}

// 15D. cancel_flick_cast 移除西南角默认点且不再盲拖北角入水
void test_turbo_cast_v4_cancel_no_southwest_and_no_blind_north() {
    using namespace petit;
    using namespace petit::six_pond;

    // 构造典型双池水掩膜（中上部 y∈[32..106] 为水，南侧步道为干）
    Image dbl_small(320, 180, PixelFormat::Gray8, 0u);
    for (int y = 32; y < 106; ++y) {
        for (int x = 35; x < 142; ++x) dbl_small.row(y)[x] = 255u;
        for (int x = 158; x < 285; ++x) dbl_small.row(y)[x] = 255u;
    }
    const Image cancel_mask = build_six_pond_cancel_mask_small(dbl_small.view(), 1, 0.0);

    for (bool with_mask : {false, true}) {
        FakeClock clock;
        TurboCastRecordingTouch backend;
        backend.clock = &clock;
        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku), &clock);
        CoordMapper mapper(1280, 720);
        const Point cast_pt = mapper.cast_stick_center();
        FakeHudProbe hud;
        VisionBundle vision;
        SixPondFishingConfig cfg = SixPondFishingConfig::from_json("{}");
        cfg.use_onnx = false;
        internal::SixPondAiModels ai{};
        FishingFunnel funnel;
        SixPondFlickGainStore gains;
        std::uint64_t fseq = 0;

        TurboCastLambdaFrames frames([&](int n) { return make_water_bg_frame(n); });
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.vision = &vision;

        internal::SixPondTurboCastParams p{};
        p.ctx = &ctx;
        p.cfg = &cfg;
        p.ai = &ai;
        p.funnel = &funnel;
        p.flick_gains = &gains;
        p.frame_seq = &fseq;
        p.pond_id = "B2";
        p.target_xy = Point{560, 260};
        p.feet_pt = Point{640, 450};
        p.scene = SixPondFlickScene::Right0;
        p.max_judgements = 2;
        if (with_mask) {
            p.cancel_mask_small = cancel_mask.view();
        }
        p.live_fish_detect_fn = [](const ImageView&) {
            FishShadow f{};
            f.cx = 560;
            f.cy = 260;
            f.score = 0.90;
            return std::vector<FishShadow>{f};
        };
        int move_count_before_cancel = 0;
        p.bobber_detect_fn = [&](const ImageView&, std::optional<Point>) {
            int cur_moves = 0;
            for (const auto& ev : backend.events) {
                if (ev.op == "move") ++cur_moves;
            }
            move_count_before_cancel = cur_moves;
            return make_turbo_bobber(BobberState::Miss, Point{660, 280});
        };

        const AimCastOutcome res = internal::run_six_pond_turbo_cast_v4(p);
        EXPECT_TRUE(res.status == AimCastStatus::Cancelled);
        EXPECT_TRUE(!res.cast_released);

        std::vector<TurboCastTouchEvent> cancel_moves;
        int seen_moves = 0;
        for (const auto& ev : backend.events) {
            if (ev.op == "up") break;
            if (ev.op == "move") {
                ++seen_moves;
                if (seen_moves > move_count_before_cancel) {
                    cancel_moves.push_back(ev);
                }
            }
        }
        EXPECT_TRUE(cancel_moves.size() >= 5u);
        bool hit_south = false;
        bool hit_south_east = false;
        bool hit_east = false;
        bool hit_origin = false;
        for (const auto& ev : cancel_moves) {
            // 无掩膜默认/兜底路径严禁西南角默认点（cast_pt.x - 300）；无论有无掩膜均严禁盲拖北角（drag_y0 = 100）
            if (!with_mask) {
                EXPECT_TRUE(ev.x > cast_pt.x - 140);
            }
            EXPECT_TRUE(ev.y > 180);
            if (std::abs(ev.x - cast_pt.x) <= 60 && ev.y >= 700) hit_south = true;
            if (ev.x >= 1260 && ev.y >= 700) hit_south_east = true;
            if (ev.x >= 1260 && std::abs(ev.y - cast_pt.y) <= 4) hit_east = true;
            if (std::abs(ev.x - cast_pt.x) <= 4 && std::abs(ev.y - cast_pt.y) <= 4) hit_origin = true;
        }
        EXPECT_TRUE(hit_south);
        EXPECT_TRUE(hit_south_east);
        // R35：双池严禁走 east_pt（会横向拖入邻池湿撤）且起手在水中 (!already_invalid) 严禁拖回 origin_pt
        EXPECT_TRUE(!hit_east);
        EXPECT_TRUE(!hit_origin);
    }
}

// 15E. R27 恢复 R8 confirm_and_release（6ms + drift2 <= 12.0 严控漂移）与 near_elevated_south_wall 的 mode_cold
void test_turbo_cast_v4_real_two_frame_confirm() {
    using namespace petit;
    using namespace petit::six_pond;
    const double dpi_r = test_720p_dpi_ratio();

    // (a) drift2 > 12.0 拦截：pass=0 (+6ms) 发生 18px 漂移（>12px）必触发 pass=1 复核；若 pass=1 掉 Miss 则阻断放竿
    {
        FakeClock clock;
        TurboCastRecordingTouch backend;
        backend.clock = &clock;
        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku), &clock);
        CoordMapper mapper(1280, 720);
        FakeHudProbe hud;
        VisionBundle vision;
        SixPondFishingConfig cfg = SixPondFishingConfig::from_json("{}");
        cfg.use_onnx = false;
        internal::SixPondAiModels ai{};
        FishingFunnel funnel;
        SixPondFlickGainStore gains;
        std::uint64_t fseq = 0;

        std::vector<double> cap_times;
        TurboCastLambdaFrames frames([&](int n) {
            cap_times.push_back(clock.now_s());
            return make_water_bg_frame(n);
        });
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.vision = &vision;

        internal::SixPondTurboCastParams p{};
        p.ctx = &ctx;
        p.cfg = &cfg;
        p.ai = &ai;
        p.funnel = &funnel;
        p.flick_gains = &gains;
        p.frame_seq = &fseq;
        p.pond_id = "A1";
        p.target_xy = Point{640, 260};
        p.feet_pt = Point{640, 450};
        p.scene = SixPondFlickScene::Single;
        p.max_judgements = 2;
        p.live_fish_detect_fn = [](const ImageView&) {
            FishShadow f{};
            f.cx = 640;
            f.cy = 260;
            f.score = 0.90;
            return std::vector<FishShadow>{f};
        };
        int calls = 0;
        p.bobber_detect_fn = [&](const ImageView&, std::optional<Point>) {
            ++calls;
            if (calls == 1) return make_turbo_bobber(BobberState::Hit, Point{640, 260}, 0.92);
            // pass=0 高速飞掠 28px（> 24.0）触发 pass=1 复核，随后掉虚线拒放
            if (calls == 2) return make_turbo_bobber(BobberState::Hit, Point{668, 260}, 0.92);
            return make_turbo_bobber(BobberState::Miss, Point{675, 260});
        };

        const AimCastOutcome res = internal::run_six_pond_turbo_cast_v4(p);
        EXPECT_TRUE(!res.cast_released);
        EXPECT_TRUE(res.status == AimCastStatus::Cancelled);
        EXPECT_TRUE(cap_times.size() >= 3u);
        // 核验方案 A 物理稳态确认节奏：pass=0 约 28ms，pass=1 约 22ms，彻底防飞掠误放空竿
        EXPECT_TRUE((cap_times[1] - cap_times[0]) >= 0.027 && (cap_times[1] - cap_times[0]) < 0.045);
        EXPECT_TRUE((cap_times[2] - cap_times[1]) >= 0.021 && (cap_times[2] - cap_times[1]) < 0.040);
    }

    // (a2) R29 回归：pass=1 即使仍为 Hit 实线，只要 drift2 仍 > 12.0（高速飞掠）也必须拒放，绝不无条件放竿（修 R28 L10361/L16664）
    {
        FakeClock clock;
        TurboCastRecordingTouch backend;
        backend.clock = &clock;
        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku), &clock);
        CoordMapper mapper(1280, 720);
        FakeHudProbe hud;
        VisionBundle vision;
        SixPondFishingConfig cfg = SixPondFishingConfig::from_json("{}");
        cfg.use_onnx = false;
        internal::SixPondAiModels ai{};
        FishingFunnel funnel;
        SixPondFlickGainStore gains;
        std::uint64_t fseq = 0;

        TurboCastLambdaFrames frames([&](int n) { return make_water_bg_frame(n); });
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.vision = &vision;

        internal::SixPondTurboCastParams p{};
        p.ctx = &ctx;
        p.cfg = &cfg;
        p.ai = &ai;
        p.funnel = &funnel;
        p.flick_gains = &gains;
        p.frame_seq = &fseq;
        p.pond_id = "B2";
        p.target_xy = Point{640, 260};
        p.feet_pt = Point{640, 450};
        p.scene = SixPondFlickScene::Right37;
        p.max_judgements = 2;
        p.live_fish_detect_fn = [](const ImageView&) {
            FishShadow f{};
            f.cx = 640;
            f.cy = 260;
            f.score = 0.90;
            return std::vector<FishShadow>{f};
        };
        int calls = 0;
        p.bobber_detect_fn = [&](const ImageView&, std::optional<Point>) {
            ++calls;
            // 帧 1 (640) -> pass=0 (668, +28px > 24) -> pass=1 (692, +24px > 20 仍高速飞掠!) 必须拒放，进 j=1 停稳后才放竿
            if (calls == 1) return make_turbo_bobber(BobberState::Hit, Point{640, 260}, 0.92);
            if (calls == 2) return make_turbo_bobber(BobberState::Hit, Point{668, 260}, 0.92);
            if (calls == 3) return make_turbo_bobber(BobberState::Hit, Point{692, 260}, 0.92);
            return make_turbo_bobber(BobberState::Hit, Point{640, 260}, 0.93);
        };

        const AimCastOutcome res = internal::run_six_pond_turbo_cast_v4(p);
        EXPECT_TRUE(res.status == AimCastStatus::HitCast);
        int move_count = 0;
        for (const auto& ev : backend.events) {
            if (ev.op == "move") ++move_count;
        }
        // pass=1 拒放后必执行 j=1 拖拽修正，而非在 (676,260) 0 步直接放空竿
        EXPECT_TRUE(move_count >= 1);
        EXPECT_TRUE(res.final_bobber.x == 640 && res.final_bobber.y == 260);
    }

    // (b) 稳定实线（drift2 <= 12.0）在 R8 6ms 确认窗内 2 帧极速放竿
    {
        FakeClock clock;
        TurboCastRecordingTouch backend;
        backend.clock = &clock;
        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku), &clock);
        CoordMapper mapper(1280, 720);
        FakeHudProbe hud;
        VisionBundle vision;
        SixPondFishingConfig cfg = SixPondFishingConfig::from_json("{}");
        cfg.use_onnx = false;
        internal::SixPondAiModels ai{};
        FishingFunnel funnel;
        SixPondFlickGainStore gains;
        std::uint64_t fseq = 0;

        std::vector<double> cap_times;
        TurboCastLambdaFrames frames([&](int n) {
            cap_times.push_back(clock.now_s());
            return make_water_bg_frame(n);
        });
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.vision = &vision;

        internal::SixPondTurboCastParams p{};
        p.ctx = &ctx;
        p.cfg = &cfg;
        p.ai = &ai;
        p.funnel = &funnel;
        p.flick_gains = &gains;
        p.frame_seq = &fseq;
        p.pond_id = "A1";
        p.target_xy = Point{640, 260};
        p.feet_pt = Point{640, 450};
        p.scene = SixPondFlickScene::Single;
        p.max_judgements = 2;
        p.live_fish_detect_fn = [](const ImageView&) {
            FishShadow f{};
            f.cx = 640;
            f.cy = 260;
            f.score = 0.90;
            return std::vector<FishShadow>{f};
        };
        int calls = 0;
        p.bobber_detect_fn = [&](const ImageView&, std::optional<Point>) {
            ++calls;
            if (calls == 1) return make_turbo_bobber(BobberState::Hit, Point{640, 260}, 0.95);
            return make_turbo_bobber(BobberState::Hit, Point{646, 260}, 0.95); // drift2 = 6px <= 12px
        };

        const AimCastOutcome res = internal::run_six_pond_turbo_cast_v4(p);
        EXPECT_TRUE(res.status == AimCastStatus::HitCast);
        EXPECT_TRUE(res.cast_released && res.hit_fish);
        EXPECT_TRUE(cap_times.size() == 2u);
        EXPECT_TRUE((cap_times[1] - cap_times[0]) >= 0.027 && (cap_times[1] - cap_times[0]) < 0.045);
    }

    // (c) R28 修复 A3 0/19（已标定 near_elevated_south_wall=true 走 Warm；未标定近鱼 <=42px 不被 SDF 反向推飞）
    //     + j=0 起手直放确认帧严格按 solid_zero_d=48px 拦截 54px 空竿（修 R27 L14150）
    {
        auto measure_j1_stick_dx = [&](bool calibrated, bool near_wall) -> double {
            FakeClock clock;
            TurboCastRecordingTouch backend;
            backend.clock = &clock;
            TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku), &clock);
            CoordMapper mapper(1280, 720);
            const Point cast_pt = mapper.cast_stick_center();
            FakeHudProbe hud;
            VisionBundle vision;
            SixPondFishingConfig cfg = SixPondFishingConfig::from_json("{}");
            cfg.use_onnx = false;
            internal::SixPondAiModels ai{};
            FishingFunnel funnel;
            SixPondFlickGainStore gains;
            if (calibrated) {
                (void)gains.observe_x(SixPondFlickScene::Left, 1.40 * dpi_r, dpi_r);
            }
            std::uint64_t fseq = 0;

            TurboCastLambdaFrames frames([&](int n) { return make_water_bg_frame(n); });
            TaskContext ctx{};
            ctx.frames = &frames;
            ctx.touch = &touch;
            ctx.clock = &clock;
            ctx.mapper = &mapper;
            ctx.hud_probe = &hud;
            ctx.vision = &vision;

            internal::SixPondTurboCastParams p{};
            p.ctx = &ctx;
            p.cfg = &cfg;
            p.ai = &ai;
            p.funnel = &funnel;
            p.flick_gains = &gains;
            p.frame_seq = &fseq;
            p.pond_id = "A3";
            p.target_xy = Point{380, 260};
            p.feet_pt = Point{640, 450};
            p.scene = SixPondFlickScene::Left;
            p.near_elevated_south_wall = near_wall;
            p.max_judgements = 2;
            p.live_fish_detect_fn = [](const ImageView&) {
                FishShadow f{};
                f.cx = 380;
                f.cy = 260;
                f.score = 0.90;
                return std::vector<FishShadow>{f};
            };
            p.bobber_detect_fn = [&](const ImageView&, std::optional<Point>) {
                int moves = 0;
                for (const auto& ev : backend.events) {
                    if (ev.op == "move") ++moves;
                }
                if (moves == 0) return make_turbo_bobber(BobberState::Miss, Point{580, 260});
                return make_turbo_bobber(BobberState::Hit, Point{380, 260}, 0.94);
            };

            const AimCastOutcome res = internal::run_six_pond_turbo_cast_v4(p);
            EXPECT_TRUE(res.status == AimCastStatus::HitCast);
            double last_dx = 0.0;
            for (const auto& ev : backend.events) {
                if (ev.op == "up") break;
                if (ev.op == "move") last_dx = std::abs(static_cast<double>(ev.x - cast_pt.x));
            }
            return last_dx;
        };

        const double cal_wall_dx = measure_j1_stick_dx(/*calibrated=*/true, /*near_wall=*/true);
        const double cal_open_dx = measure_j1_stick_dx(/*calibrated=*/true, /*near_wall=*/false);
        const double cold_uncal_dx = measure_j1_stick_dx(/*calibrated=*/false, /*near_wall=*/true);
        EXPECT_TRUE(std::abs(cal_wall_dx - cal_open_dx) < 1.0);
        EXPECT_TRUE(cold_uncal_dx < cal_wall_dx * 0.86);

        // (c2) 未标定 Cold 遇近鱼 (24px) 且紧贴南壁 SDF：严禁向北反向推飞 56px，必须向鱼影方向靠近
        {
            FakeClock clock;
            TurboCastRecordingTouch backend;
            backend.clock = &clock;
            TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku), &clock);
            CoordMapper mapper(1280, 720);
            const Point cast_pt = mapper.cast_stick_center();
            FakeHudProbe hud;
            VisionBundle vision;
            SixPondFishingConfig cfg = SixPondFishingConfig::from_json("{}");
            cfg.use_onnx = false;
            internal::SixPondAiModels ai{};
            FishingFunnel funnel;
            SixPondFlickGainStore gains;
            std::uint64_t fseq = 0;

            Image mask(320, 180, PixelFormat::Gray8, 0u);
            for (int y = 25; y <= 86; ++y) {
                for (int x = 60; x <= 140; ++x) {
                    mask.row(y)[x] = 255u;
                }
            }
            const SixPondWaterSdf sdf = compute_water_sdf_small(mask.view());

            TurboCastLambdaFrames frames([&](int n) { return make_water_bg_frame(n); });
            TaskContext ctx{};
            ctx.frames = &frames;
            ctx.touch = &touch;
            ctx.clock = &clock;
            ctx.mapper = &mapper;
            ctx.hud_probe = &hud;
            ctx.vision = &vision;

            internal::SixPondTurboCastParams p{};
            p.ctx = &ctx;
            p.cfg = &cfg;
            p.ai = &ai;
            p.funnel = &funnel;
            p.flick_gains = &gains;
            p.frame_seq = &fseq;
            p.active_sdf = &sdf;
            p.pond_id = "A3";
            p.target_xy = Point{400, 328};
            p.feet_pt = Point{640, 450};
            p.scene = SixPondFlickScene::Left;
            p.near_elevated_south_wall = true;
            p.max_judgements = 2;
            p.live_fish_detect_fn = [](const ImageView&) {
                FishShadow f{};
                f.cx = 400;
                f.cy = 328;
                f.score = 0.90;
                return std::vector<FishShadow>{f};
            };
            p.bobber_detect_fn = [&](const ImageView&, std::optional<Point>) {
                int moves = 0;
                for (const auto& ev : backend.events) {
                    if (ev.op == "move") ++moves;
                }
                if (moves == 0) return make_turbo_bobber(BobberState::Miss, Point{400, 304});
                return make_turbo_bobber(BobberState::Hit, Point{400, 328}, 0.92);
            };
            const AimCastOutcome res = internal::run_six_pond_turbo_cast_v4(p);
            EXPECT_TRUE(res.status == AimCastStatus::HitCast);
            int first_move_dy = 0;
            for (const auto& ev : backend.events) {
                if (ev.op == "move") {
                    first_move_dy = ev.y - cast_pt.y;
                    break;
                }
            }
            EXPECT_TRUE(first_move_dy > 0);
        }

        // (c3) j=0 起手直放确认帧：偏离鱼影 54px (> solid_zero_d=48px) 必须拒放并进 j=1 修正（修 R27 L14150）
        {
            FakeClock clock;
            TurboCastRecordingTouch backend;
            backend.clock = &clock;
            TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku), &clock);
            CoordMapper mapper(1280, 720);
            FakeHudProbe hud;
            VisionBundle vision;
            SixPondFishingConfig cfg = SixPondFishingConfig::from_json("{}");
            cfg.use_onnx = false;
            internal::SixPondAiModels ai{};
            FishingFunnel funnel;
            SixPondFlickGainStore gains;
            std::uint64_t fseq = 0;

            TurboCastLambdaFrames frames([&](int n) { return make_water_bg_frame(n); });
            TaskContext ctx{};
            ctx.frames = &frames;
            ctx.touch = &touch;
            ctx.clock = &clock;
            ctx.mapper = &mapper;
            ctx.hud_probe = &hud;
            ctx.vision = &vision;

            int bob_calls = 0;
            internal::SixPondTurboCastParams p{};
            p.ctx = &ctx;
            p.cfg = &cfg;
            p.ai = &ai;
            p.funnel = &funnel;
            p.flick_gains = &gains;
            p.frame_seq = &fseq;
            p.pond_id = "A2";
            p.target_xy = Point{640, 260};
            p.feet_pt = Point{640, 450};
            p.scene = SixPondFlickScene::Right37;
            p.max_judgements = 2;
            p.live_fish_detect_fn = [](const ImageView&) {
                FishShadow f{};
                f.cx = 640;
                f.cy = 260;
                f.score = 0.90;
                return std::vector<FishShadow>{f};
            };
            p.bobber_detect_fn = [&](const ImageView&, std::optional<Point>) {
                ++bob_calls;
                if (bob_calls == 1) return make_turbo_bobber(BobberState::Hit, Point{598, 260}, 0.85);
                if (bob_calls == 2) return make_turbo_bobber(BobberState::Hit, Point{586, 260}, 0.85);
                return make_turbo_bobber(BobberState::Hit, Point{640, 260}, 0.93);
            };
            const AimCastOutcome res = internal::run_six_pond_turbo_cast_v4(p);
            EXPECT_TRUE(res.status == AimCastStatus::HitCast);
            int move_count = 0;
            for (const auto& ev : backend.events) {
                if (ev.op == "move") ++move_count;
            }
            EXPECT_TRUE(move_count >= 1);
            EXPECT_TRUE(res.final_bobber.x == 640 && res.final_bobber.y == 260);
        }
    }
}

// 15F. v_reloc 锚定原鱼不被邻鱼劫持 + Phase 0 近鱼 Miss->Solid 零步直抛
void test_turbo_cast_v4_vreloc_guard_and_zero_step_hit() {
    using namespace petit;
    using namespace petit::six_pond;

    // (a) 掠过邻鱼（Miss 态距邻鱼 20px、距原鱼 140px）绝不切换锁定到邻鱼
    {
        FakeClock clock;
        TurboCastRecordingTouch backend;
        backend.clock = &clock;
        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku), &clock);
        CoordMapper mapper(1280, 720);
        FakeHudProbe hud;
        VisionBundle vision;
        SixPondFishingConfig cfg = SixPondFishingConfig::from_json("{}");
        cfg.use_onnx = false;
        internal::SixPondAiModels ai{};
        FishingFunnel funnel;
        SixPondFlickGainStore gains;
        std::uint64_t fseq = 0;

        TurboCastLambdaFrames frames([&](int n) { return make_water_bg_frame(n); });
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.vision = &vision;

        internal::SixPondTurboCastParams p{};
        p.ctx = &ctx;
        p.cfg = &cfg;
        p.ai = &ai;
        p.funnel = &funnel;
        p.flick_gains = &gains;
        p.frame_seq = &fseq;
        p.pond_id = "B2";
        p.target_xy = Point{520, 260};
        p.feet_pt = Point{640, 450};
        p.scene = SixPondFlickScene::Right0;
        p.max_judgements = 2;
        p.live_fish_detect_fn = [](const ImageView&) {
            FishShadow fa{};
            fa.cx = 520;
            fa.cy = 260;
            fa.score = 0.90;
            FishShadow fb{};
            fb.cx = 680;
            fb.cy = 260;
            fb.score = 0.92;
            return std::vector<FishShadow>{fa, fb};
        };
        p.bobber_detect_fn = [&](const ImageView&, std::optional<Point>) {
            int moves = 0;
            for (const auto& ev : backend.events) {
                if (ev.op == "move") ++moves;
            }
            if (moves == 0) return make_turbo_bobber(BobberState::Miss, Point{580, 260});
            // j=1 过冲掠过邻鱼 fb(680,260)，仍为 Miss 态
            return make_turbo_bobber(BobberState::Miss, Point{660, 260});
        };

        const AimCastOutcome res = internal::run_six_pond_turbo_cast_v4(p);
        EXPECT_TRUE(res.status == AimCastStatus::Cancelled);
        EXPECT_TRUE(res.final_fish.x == 520 && res.final_fish.y == 260);
    }

    // (b) Phase 0 起手即实线 -> 0 次 move 零步直抛；同时验证末步 j == max_judgements && d_now <= 24px 补看 1 次 24ms 救回近靶转实线
    {
        FakeClock clock;
        TurboCastRecordingTouch backend;
        backend.clock = &clock;
        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku), &clock);
        CoordMapper mapper(1280, 720);
        FakeHudProbe hud;
        VisionBundle vision;
        SixPondFishingConfig cfg = SixPondFishingConfig::from_json("{}");
        cfg.use_onnx = false;
        internal::SixPondAiModels ai{};
        FishingFunnel funnel;
        SixPondFlickGainStore gains;
        std::uint64_t fseq = 0;

        TurboCastLambdaFrames frames([&](int n) { return make_water_bg_frame(n); });
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.vision = &vision;

        internal::SixPondTurboCastParams p{};
        p.ctx = &ctx;
        p.cfg = &cfg;
        p.ai = &ai;
        p.funnel = &funnel;
        p.flick_gains = &gains;
        p.frame_seq = &fseq;
        p.pond_id = "A1";
        p.target_xy = Point{640, 260};
        p.feet_pt = Point{640, 450};
        p.scene = SixPondFlickScene::Single;
        p.max_judgements = 2;
        p.live_fish_detect_fn = [](const ImageView&) {
            FishShadow f{};
            f.cx = 640;
            f.cy = 260;
            f.score = 0.90;
            return std::vector<FishShadow>{f};
        };
        p.bobber_detect_fn = [&](const ImageView&, std::optional<Point>) {
            return make_turbo_bobber(BobberState::Hit, Point{636, 260}, 0.93);
        };

        const AimCastOutcome res = internal::run_six_pond_turbo_cast_v4(p);
        EXPECT_TRUE(res.status == AimCastStatus::HitCast);
        EXPECT_TRUE(res.cast_released && res.hit_fish);
        int move_cnt = 0;
        for (const auto& ev : backend.events) {
            if (ev.op == "move") ++move_cnt;
        }
        EXPECT_TRUE(move_cnt == 0);
    }

    {
        // j == max_judgements (max_judgements=1) 落到距鱼 10px 虚线 -> 24ms 补看 1 帧转实线直接命中（防 fin_d=5 丢鱼）
        FakeClock clock;
        TurboCastRecordingTouch backend;
        backend.clock = &clock;
        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku), &clock);
        CoordMapper mapper(1280, 720);
        FakeHudProbe hud;
        VisionBundle vision;
        SixPondFishingConfig cfg = SixPondFishingConfig::from_json("{}");
        cfg.use_onnx = false;
        internal::SixPondAiModels ai{};
        FishingFunnel funnel;
        SixPondFlickGainStore gains;
        std::uint64_t fseq = 0;

        TurboCastLambdaFrames frames([&](int n) { return make_water_bg_frame(n); });
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.vision = &vision;

        internal::SixPondTurboCastParams p{};
        p.ctx = &ctx;
        p.cfg = &cfg;
        p.ai = &ai;
        p.funnel = &funnel;
        p.flick_gains = &gains;
        p.frame_seq = &fseq;
        p.pond_id = "A1";
        p.target_xy = Point{640, 260};
        p.feet_pt = Point{640, 450};
        p.scene = SixPondFlickScene::Single;
        p.max_judgements = 1;
        p.live_fish_detect_fn = [](const ImageView&) {
            FishShadow f{};
            f.cx = 640;
            f.cy = 260;
            f.score = 0.90;
            return std::vector<FishShadow>{f};
        };
        int post_move_calls = 0;
        p.bobber_detect_fn = [&](const ImageView&, std::optional<Point>) {
            int moves = 0;
            for (const auto& ev : backend.events) {
                if (ev.op == "move") ++moves;
            }
            if (moves == 0) return make_turbo_bobber(BobberState::Miss, Point{600, 260});
            ++post_move_calls;
            if (post_move_calls == 1) return make_turbo_bobber(BobberState::Miss, Point{630, 260});
            return make_turbo_bobber(BobberState::Hit, Point{634, 260}, 0.93);
        };

        const AimCastOutcome res = internal::run_six_pond_turbo_cast_v4(p);
        EXPECT_TRUE(res.status == AimCastStatus::HitCast);
        EXPECT_TRUE(res.cast_released && res.hit_fish);
        EXPECT_TRUE(post_move_calls >= 3);
    }
}

// 15G. R27 恢复 R8 dragged_red 1×58ms 复核：脱红直抛 + 仍红 235ms 原地秒干撤 + rf>=1 延迟首红复核 + 干撤截帧失败收敛
void test_turbo_cast_v4_cross_divider_dragged_red_recheck_and_safe_cancel() {
    using namespace petit;
    using namespace petit::six_pond;
    const double dpi_r = test_720p_dpi_ratio();

    // (a) 首帧瞬红，1×58ms 复核脱红回水实线 -> HitCast
    {
        FakeClock clock;
        TurboCastRecordingTouch backend;
        backend.clock = &clock;
        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku), &clock);
        CoordMapper mapper(1280, 720);
        const Point cast_pt = mapper.cast_stick_center();
        FakeHudProbe hud;
        VisionBundle vision;
        SixPondFishingConfig cfg = SixPondFishingConfig::from_json("{}");
        cfg.use_onnx = false;
        internal::SixPondAiModels ai{};
        FishingFunnel funnel;
        SixPondFlickGainStore gains;
        (void)gains.observe_x(SixPondFlickScene::Left, 1.40 * dpi_r, dpi_r);
        std::uint64_t fseq = 0;

        int post_move_caps = 0;
        double red_ts = 0.0;
        double recheck_ts = 0.0;
        TurboCastLambdaFrames frames([&](int n) {
            Image img = make_water_bg_frame(n);
            int moves = 0;
            for (const auto& ev : backend.events) {
                if (ev.op == "move") ++moves;
            }
            if (moves > 0) {
                ++post_move_caps;
                if (post_move_caps == 1) {
                    red_ts = clock.now_s();
                    draw_red_knob_circle(img, cast_pt, 26); // 首帧瞬红
                } else if (post_move_caps == 2) {
                    recheck_ts = clock.now_s(); // +58ms 复核已脱红回水
                }
            }
            return img;
        });
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.vision = &vision;

        internal::SixPondTurboCastParams p{};
        p.ctx = &ctx;
        p.cfg = &cfg;
        p.ai = &ai;
        p.funnel = &funnel;
        p.flick_gains = &gains;
        p.frame_seq = &fseq;
        p.pond_id = "B3";
        p.target_xy = Point{380, 260};
        p.feet_pt = Point{640, 450};
        p.scene = SixPondFlickScene::Left;
        p.max_judgements = 2;
        p.live_fish_detect_fn = [](const ImageView&) {
            FishShadow f{};
            f.cx = 380;
            f.cy = 260;
            f.score = 0.90;
            return std::vector<FishShadow>{f};
        };
        p.bobber_detect_fn = [&](const ImageView&, std::optional<Point>) {
            int moves = 0;
            for (const auto& ev : backend.events) {
                if (ev.op == "move") ++moves;
            }
            if (moves == 0) return make_turbo_bobber(BobberState::Miss, Point{640, 260});
            return make_turbo_bobber(BobberState::Hit, Point{380, 260}, 0.94);
        };

        const AimCastOutcome res = internal::run_six_pond_turbo_cast_v4(p);
        EXPECT_TRUE(res.status == AimCastStatus::HitCast);
        EXPECT_TRUE(res.cast_released && res.hit_fish);
        EXPECT_TRUE((recheck_ts - red_ts) >= 0.057 && (recheck_ts - red_ts) < 0.065);
    }

    // (b) 1×58ms 复核仍红（kr2 >= 280px）：恢复 R8 秒干撤，直接走 strong_red_exempt 原地抬手（0 次多余拖撤）
    {
        FakeClock clock;
        TurboCastRecordingTouch backend;
        backend.clock = &clock;
        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku), &clock);
        CoordMapper mapper(1280, 720);
        const Point cast_pt = mapper.cast_stick_center();
        FakeHudProbe hud;
        VisionBundle vision;
        SixPondFishingConfig cfg = SixPondFishingConfig::from_json("{}");
        cfg.use_onnx = false;
        internal::SixPondAiModels ai{};
        FishingFunnel funnel;
        SixPondFlickGainStore gains;
        (void)gains.observe_x(SixPondFlickScene::Left, 1.40 * dpi_r, dpi_r);
        std::uint64_t fseq = 0;

        int post_move_caps = 0;
        int j1_moves = 0;
        TurboCastLambdaFrames frames([&](int n) {
            Image img = make_water_bg_frame(n);
            int moves = 0;
            for (const auto& ev : backend.events) {
                if (ev.op == "move") ++moves;
            }
            if (moves > 0) {
                ++post_move_caps;
                if (post_move_caps == 1) {
                    j1_moves = moves;
                    draw_red_knob_circle(img, cast_pt, 28); // 初帧强红
                } else if (post_move_caps == 2) {
                    draw_red_knob_circle(img, cast_pt, 18); // +58ms 复核仍红 (~1017px >= 280px)
                }
            }
            return img;
        });
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.vision = &vision;

        internal::SixPondTurboCastParams p{};
        p.ctx = &ctx;
        p.cfg = &cfg;
        p.ai = &ai;
        p.funnel = &funnel;
        p.flick_gains = &gains;
        p.frame_seq = &fseq;
        p.pond_id = "B3";
        p.target_xy = Point{380, 260};
        p.feet_pt = Point{640, 450};
        p.scene = SixPondFlickScene::Left;
        p.max_judgements = 2;
        p.live_fish_detect_fn = [](const ImageView&) {
            FishShadow f{};
            f.cx = 380;
            f.cy = 260;
            f.score = 0.90;
            return std::vector<FishShadow>{f};
        };
        p.bobber_detect_fn = [&](const ImageView&, std::optional<Point>) {
            return make_turbo_bobber(BobberState::Miss, Point{640, 260});
        };

        const AimCastOutcome res = internal::run_six_pond_turbo_cast_v4(p);
        EXPECT_TRUE(res.status == AimCastStatus::CastRejected);
        EXPECT_TRUE(!res.cast_released);
        EXPECT_TRUE(res.invalid_knob_early_abort);

        // 核验：复核仍红直接走 R8 原地秒干撤（j1_moves 之后 0 次额外拖拽）
        int cancel_moves = 0;
        int seen_moves = 0;
        for (const auto& ev : backend.events) {
            if (ev.op == "up") break;
            if (ev.op == "move") {
                ++seen_moves;
                if (seen_moves > j1_moves) ++cancel_moves;
            }
        }
        EXPECT_TRUE(cancel_moves == 0);
    }

    // (c) 瞬红延迟至 rf>=1 才首次出现（rf=0 丢圈无红，rf=1 首现瞬红）仍须执行 1×58ms 复核，脱红后直抛命中
    {
        FakeClock clock;
        TurboCastRecordingTouch backend;
        backend.clock = &clock;
        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku), &clock);
        CoordMapper mapper(1280, 720);
        const Point cast_pt = mapper.cast_stick_center();
        FakeHudProbe hud;
        VisionBundle vision;
        SixPondFishingConfig cfg = SixPondFishingConfig::from_json("{}");
        cfg.use_onnx = false;
        internal::SixPondAiModels ai{};
        FishingFunnel funnel;
        SixPondFlickGainStore gains;
        (void)gains.observe_x(SixPondFlickScene::Left, 1.40 * dpi_r, dpi_r);
        std::uint64_t fseq = 0;

        int post_move_caps = 0;
        TurboCastLambdaFrames frames([&](int n) {
            Image img = make_water_bg_frame(n);
            int moves = 0;
            for (const auto& ev : backend.events) {
                if (ev.op == "move") ++moves;
            }
            if (moves > 0) {
                ++post_move_caps;
                // post_move_caps==1 (rf=0) 无红球；post_move_caps==2 (rf=1) 亮红；3 (+58ms) 脱红
                if (post_move_caps == 2) {
                    draw_red_knob_circle(img, cast_pt, 26);
                }
            }
            return img;
        });
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.vision = &vision;

        internal::SixPondTurboCastParams p{};
        p.ctx = &ctx;
        p.cfg = &cfg;
        p.ai = &ai;
        p.funnel = &funnel;
        p.flick_gains = &gains;
        p.frame_seq = &fseq;
        p.pond_id = "B3";
        p.target_xy = Point{380, 260};
        p.feet_pt = Point{640, 450};
        p.scene = SixPondFlickScene::Left;
        p.max_judgements = 2;
        p.live_fish_detect_fn = [](const ImageView&) {
            FishShadow f{};
            f.cx = 380;
            f.cy = 260;
            f.score = 0.90;
            return std::vector<FishShadow>{f};
        };
        p.bobber_detect_fn = [&](const ImageView&, std::optional<Point>) {
            int moves = 0;
            for (const auto& ev : backend.events) {
                if (ev.op == "move") ++moves;
            }
            if (moves == 0) return make_turbo_bobber(BobberState::Miss, Point{640, 260});
            if (post_move_caps == 1) return make_turbo_bobber(BobberState::None, Point{0, 0}, 0.0);
            return make_turbo_bobber(BobberState::Hit, Point{380, 260}, 0.94);
        };

        const AimCastOutcome res = internal::run_six_pond_turbo_cast_v4(p);
        EXPECT_TRUE(res.status == AimCastStatus::HitCast);
        EXPECT_TRUE(res.cast_released && res.hit_fish);
        EXPECT_TRUE(post_move_caps >= 4);
    }

    // (d) cancel_flick_cast 干撤轮询期间发生截帧失败：必须立即停止兜底盲拖，并收敛返回 CaptureFailed
    {
        class FailOnCancelFrames final : public IFrameSource {
        public:
            std::function<bool()> should_fail;
            int captures = 0;
            Result<Image> capture() override {
                ++captures;
                if (should_fail && should_fail()) {
                    return Result<Image>::failure("surface_lost");
                }
                return Result<Image>::success(make_water_bg_frame(captures));
            }
        } frames;

        FakeClock clock;
        TurboCastRecordingTouch backend;
        backend.clock = &clock;
        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku), &clock);
        CoordMapper mapper(1280, 720);
        FakeHudProbe hud;
        VisionBundle vision;
        SixPondFishingConfig cfg = SixPondFishingConfig::from_json("{}");
        cfg.use_onnx = false;
        internal::SixPondAiModels ai{};
        FishingFunnel funnel;
        SixPondFlickGainStore gains;
        std::uint64_t fseq = 0;

        int moves_at_last_detect = 0;
        frames.should_fail = [&]() {
            // 仅当进入 cancel_flick_cast 拖抵正南 (y >= 700) 后触发截帧断链，精确覆盖干撤轮询内部截帧失败收敛路径。
            for (const auto& ev : backend.events) {
                if (ev.op == "move" && ev.y >= 700) return true;
            }
            return false;
        };

        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.vision = &vision;

        internal::SixPondTurboCastParams p{};
        p.ctx = &ctx;
        p.cfg = &cfg;
        p.ai = &ai;
        p.funnel = &funnel;
        p.flick_gains = &gains;
        p.frame_seq = &fseq;
        p.pond_id = "B2";
        p.target_xy = Point{560, 260};
        p.feet_pt = Point{640, 450};
        p.scene = SixPondFlickScene::Right0;
        p.max_judgements = 2;
        p.live_fish_detect_fn = [](const ImageView&) {
            FishShadow f{};
            f.cx = 560;
            f.cy = 260;
            f.score = 0.90;
            return std::vector<FishShadow>{f};
        };
        p.bobber_detect_fn = [&](const ImageView&, std::optional<Point>) {
            int cur_moves = 0;
            for (const auto& ev : backend.events) {
                if (ev.op == "move") ++cur_moves;
            }
            moves_at_last_detect = cur_moves;
            return make_turbo_bobber(BobberState::Miss, Point{660, 280});
        };

        const AimCastOutcome res = internal::run_six_pond_turbo_cast_v4(p);
        EXPECT_TRUE(res.status == AimCastStatus::CaptureFailed);
        EXPECT_TRUE(!res.cast_released);
        EXPECT_TRUE(touch.active_count() == 0);
        // 截帧断链后仅应执行首轮 3 段干撤移动，绝不进入兜底盲拖（<= 3 moves after moves_at_last_detect）
        int cancel_moves = 0;
        int seen_moves = 0;
        for (const auto& ev : backend.events) {
            if (ev.op == "up") break;
            if (ev.op == "move") {
                ++seen_moves;
                if (seen_moves > moves_at_last_detect) ++cancel_moves;
            }
        }
        EXPECT_TRUE(cancel_moves == 3);
    }
}

// 15H. R21 隐性湿撤护栏 + 连续 2 帧红球干撤确认回归单测
void test_turbo_cast_v4_r21_wet_guard_and_two_frame_red_cancel() {
    using namespace petit;
    using namespace petit::six_pond;

    // (a) !red_confirmed && stick_displaced 时，up(0) 后 150ms 内瞬时 is_idle_hud=true 绝不误放行，须满 0.85s 自动收竿
    {
        FakeClock clock;
        TurboCastRecordingTouch backend;
        backend.clock = &clock;
        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku), &clock);
        CoordMapper mapper(1280, 720);
        VisionBundle vision;
        SixPondFishingConfig cfg = SixPondFishingConfig::from_json("{}");
        cfg.use_onnx = false;
        internal::SixPondAiModels ai{};
        FishingFunnel funnel;
        SixPondFlickGainStore gains;
        std::uint64_t fseq = 0;

        class TransientIdleHudProbe final : public IHudProbe {
        public:
            FakeClock* clock = nullptr;
            TurboCastRecordingTouch* backend = nullptr;

            bool is_idle_hud(const ImageView&, const CoordMapper&) override {
                double up_ts = -1.0;
                bool post_up_retract_tapped = false;
                for (const auto& ev : backend->events) {
                    if (ev.op == "up" && up_ts < 0.0) {
                        up_ts = ev.ts;
                    } else if (up_ts >= 0.0 && (ev.op == "click" || ev.op == "down")) {
                        post_up_retract_tapped = true;
                    }
                }
                if (up_ts < 0.0) return false;
                if (post_up_retract_tapped) return true;
                // 模拟起竿飞行初期 <=160ms 仍短暂呈现 idle HUD，随后落水切入持竿等待态 (idle=false)
                return (clock->now_s() - up_ts) <= 0.16;
            }
            bool is_rod_equipped(const ImageView&, const CoordMapper&) override { return true; }
        } hud;
        hud.clock = &clock;
        hud.backend = &backend;

        TurboCastLambdaFrames frames([&](int n) { return make_water_bg_frame(n); });
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.vision = &vision;

        internal::SixPondTurboCastParams p{};
        p.ctx = &ctx;
        p.cfg = &cfg;
        p.ai = &ai;
        p.funnel = &funnel;
        p.flick_gains = &gains;
        p.frame_seq = &fseq;
        p.pond_id = "B2";
        p.target_xy = Point{560, 260};
        p.feet_pt = Point{640, 450};
        p.scene = SixPondFlickScene::Right0;
        p.max_judgements = 2;
        p.live_fish_detect_fn = [](const ImageView&) {
            FishShadow f{};
            f.cx = 560;
            f.cy = 260;
            f.score = 0.90;
            return std::vector<FishShadow>{f};
        };
        p.bobber_detect_fn = [&](const ImageView&, std::optional<Point>) {
            return make_turbo_bobber(BobberState::Miss, Point{660, 280});
        };

        const AimCastOutcome res = internal::run_six_pond_turbo_cast_v4(p);
        EXPECT_TRUE(res.status == AimCastStatus::Cancelled);
        EXPECT_TRUE(!res.cast_released);

        double up_ts = -1.0;
        double first_retract_ts = -1.0;
        for (const auto& ev : backend.events) {
            if (ev.op == "up" && up_ts < 0.0) {
                up_ts = ev.ts;
            } else if (up_ts >= 0.0 && first_retract_ts < 0.0 && (ev.op == "click" || ev.op == "down")) {
                first_retract_ts = ev.ts;
            }
        }
        EXPECT_TRUE(up_ts > 0.0);
        EXPECT_TRUE(first_retract_ts > 0.0);
        EXPECT_TRUE((first_retract_ts - up_ts) >= 0.84);
    }

    // (b) Phase 1 干撤红球确认要求连续 2 帧强红 (>=320px, 6×24ms)：单帧瞬红弹跳不误抬，连续 2 帧即收且不外溢至兜底
    {
        FakeClock clock;
        TurboCastRecordingTouch backend;
        backend.clock = &clock;
        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku), &clock);
        CoordMapper mapper(1280, 720);
        const Point cast_pt = mapper.cast_stick_center();
        FakeHudProbe hud;
        VisionBundle vision;
        SixPondFishingConfig cfg = SixPondFishingConfig::from_json("{}");
        cfg.use_onnx = false;
        internal::SixPondAiModels ai{};
        FishingFunnel funnel;
        SixPondFlickGainStore gains;
        std::uint64_t fseq = 0;

        int south_poll_caps = 0;
        int polls_seen_before_up = 0;
        double poll1_ts = 0.0;
        double poll2_ts = 0.0;
        TurboCastLambdaFrames frames([&](int n) {
            Image img = make_water_bg_frame(n);
            bool in_south_cancel = false;
            bool lifted = false;
            for (const auto& ev : backend.events) {
                if (ev.op == "move" && ev.y >= 700) in_south_cancel = true;
                if (ev.op == "up") lifted = true;
            }
            if (in_south_cancel && !lifted) {
                ++south_poll_caps;
                polls_seen_before_up = south_poll_caps;
                if (south_poll_caps == 1) {
                    poll1_ts = clock.now_s();
                    draw_red_knob_circle(img, cast_pt, 28); // 第 1 帧单帧瞬红弹跳，不得误抬
                } else if (south_poll_caps == 2) {
                    poll2_ts = clock.now_s(); // 第 2 帧掉红清零连帧计数
                } else if (south_poll_caps == 3 || south_poll_caps == 4) {
                    draw_red_knob_circle(img, cast_pt, 28); // 第 3/4 帧连续 2 帧强红确认干撤
                }
            }
            return img;
        });
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.vision = &vision;

        internal::SixPondTurboCastParams p{};
        p.ctx = &ctx;
        p.cfg = &cfg;
        p.ai = &ai;
        p.funnel = &funnel;
        p.flick_gains = &gains;
        p.frame_seq = &fseq;
        p.pond_id = "A2";
        p.target_xy = Point{560, 260};
        p.feet_pt = Point{640, 450};
        p.scene = SixPondFlickScene::Right0;
        p.max_judgements = 2;
        p.live_fish_detect_fn = [](const ImageView&) {
            FishShadow f{};
            f.cx = 560;
            f.cy = 260;
            f.score = 0.90;
            return std::vector<FishShadow>{f};
        };
        p.bobber_detect_fn = [&](const ImageView&, std::optional<Point>) {
            return make_turbo_bobber(BobberState::Miss, Point{660, 280});
        };

        const AimCastOutcome res = internal::run_six_pond_turbo_cast_v4(p);
        EXPECT_TRUE(res.status == AimCastStatus::Cancelled);
        EXPECT_TRUE(!res.cast_released);
        // 核验：在 poll 4（连续第 2 帧强红）才抬手，间隔 ~24ms，绝不外溢至东南兜底
        EXPECT_TRUE(polls_seen_before_up == 4);
        EXPECT_TRUE((poll2_ts - poll1_ts) >= 0.023 && (poll2_ts - poll1_ts) < 0.027);
        bool touched_south_east = false;
        for (const auto& ev : backend.events) {
            if (ev.op == "up") break;
            if (ev.op == "move" && ev.x >= 1260 && ev.y >= 700) touched_south_east = true;
        }
        EXPECT_TRUE(!touched_south_east);
    }
}

// 15I. R24 单池 B1 干撤防跨 70px 窄步道掉入背后对向水池：必须拖向东/东南干庭院且绝不拖向正南
void test_turbo_cast_v4_r24_single_pool_b1_cancel_avoids_south_back_pond() {
    using namespace petit;
    using namespace petit::six_pond;

    // 构造真实 B1 拓扑掩膜：
    // - 上方 B1 水池 y_720 ∈ [120..352] (y_s ∈ [30..88])，x_720 ∈ [100..640] (x_s ∈ [25..160])
    // - 70px 窄南步道 y_720 ∈ [352..424] (y_s ∈ [88..106]) 全干 (0)
    // - 背后对向水池 y_720 ∈ [424..660] (y_s ∈ [106..165])，x_720 ∈ [100..640] (x_s ∈ [25..160]) 全水 (255)
    // - 东侧大片干庭院 x_720 >= 660 (x_s >= 165) 全干 (0)
    Image b1_mask(320, 180, PixelFormat::Gray8, 0u);
    for (int y = 30; y < 88; ++y) {
        for (int x = 25; x < 160; ++x) b1_mask.row(y)[x] = 255u;
    }
    for (int y = 106; y < 165; ++y) {
        for (int x = 25; x < 160; ++x) b1_mask.row(y)[x] = 255u;
    }

    FakeClock clock;
    TurboCastRecordingTouch backend;
    backend.clock = &clock;
    TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku), &clock);
    CoordMapper mapper(1280, 720);
    const Point cast_pt = mapper.cast_stick_center();
    FakeHudProbe hud;
    VisionBundle vision;
    SixPondFishingConfig cfg = SixPondFishingConfig::from_json("{}");
    cfg.use_onnx = false;
    internal::SixPondAiModels ai{};
    FishingFunnel funnel;
    SixPondFlickGainStore gains;
    std::uint64_t fseq = 0;

    TurboCastLambdaFrames frames([&](int n) { return make_water_bg_frame(n); });
    TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &touch;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.hud_probe = &hud;
    ctx.vision = &vision;

    internal::SixPondTurboCastParams p{};
    p.ctx = &ctx;
    p.cfg = &cfg;
    p.ai = &ai;
    p.funnel = &funnel;
    p.flick_gains = &gains;
    p.frame_seq = &fseq;
    p.pond_id = "B1";
    p.target_xy = Point{380, 260};
    p.feet_pt = Point{640, 450};
    p.scene = SixPondFlickScene::Single;
    p.cancel_mask_small = b1_mask.view();
    p.max_judgements = 2;
    p.live_fish_detect_fn = [](const ImageView&) {
        FishShadow f{};
        f.cx = 380;
        f.cy = 260;
        f.score = 0.90;
        return std::vector<FishShadow>{f};
    };
    int moves_before_cancel = 0;
    p.bobber_detect_fn = [&](const ImageView&, std::optional<Point>) {
        int cur_moves = 0;
        for (const auto& ev : backend.events) {
            if (ev.op == "move") ++cur_moves;
        }
        moves_before_cancel = cur_moves;
        return make_turbo_bobber(BobberState::Miss, Point{480, 300});
    };

    const AimCastOutcome res = internal::run_six_pond_turbo_cast_v4(p);
    EXPECT_TRUE(res.status == AimCastStatus::Cancelled);
    EXPECT_TRUE(!res.cast_released);

    std::vector<TurboCastTouchEvent> cancel_moves;
    int seen_moves = 0;
    for (const auto& ev : backend.events) {
        if (ev.op == "up") break;
        if (ev.op == "move") {
            ++seen_moves;
            if (seen_moves > moves_before_cancel) cancel_moves.push_back(ev);
        }
    }
    EXPECT_TRUE(cancel_moves.size() >= 3u);
    bool went_east_or_se = false;
    bool went_straight_south = false;
    for (const auto& ev : cancel_moves) {
        if (ev.x > cast_pt.x + 40) went_east_or_se = true;
        if (std::abs(ev.x - cast_pt.x) <= 10 && ev.y >= 700) went_straight_south = true;
    }
    EXPECT_TRUE(went_east_or_se);
    EXPECT_TRUE(!went_straight_south);
}

// 15J. R26：只要 start_red_rescue_tried 执行过位移，无论红球是否衰减均严禁原地 strong_red_exempt，
// 必须执行完整干撤流程回拖确认再抬手（杜绝 R25 的 7 次 2.6s 湿抛）。
void test_turbo_cast_v4_r24_start_red_rescue_solid_exempt_vs_decay_drag() {
    using namespace petit;
    using namespace petit::six_pond;

    // (a) 挽救满 >=110ms 且红球维持 r=28 未衰减 (~2463px) -> 同样严禁原地豁免，必须走完整干撤回拖至原点附近
    {
        FakeClock clock;
        TurboCastRecordingTouch backend;
        backend.clock = &clock;
        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku), &clock);
        CoordMapper mapper(1280, 720);
        const Point cast_pt = mapper.cast_stick_center();
        FakeHudProbe hud;
        VisionBundle vision;
        SixPondFishingConfig cfg = SixPondFishingConfig::from_json("{}");
        cfg.use_onnx = false;
        internal::SixPondAiModels ai{};
        FishingFunnel funnel;
        SixPondFlickGainStore gains;
        std::uint64_t fseq = 0;

        TurboCastLambdaFrames frames([&](int n) {
            if (n == 1) clock.sleep_s(0.20); // 越过 kCastInvalidEarlyCheckS (0.28s)
            Image img = make_water_bg_frame(n);
            draw_red_knob_circle(img, cast_pt, 28);
            return img;
        });
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.vision = &vision;

        internal::SixPondTurboCastParams p{};
        p.ctx = &ctx;
        p.cfg = &cfg;
        p.ai = &ai;
        p.funnel = &funnel;
        p.flick_gains = &gains;
        p.frame_seq = &fseq;
        p.pond_id = "A3";
        p.target_xy = Point{420, 260};
        p.feet_pt = Point{640, 450};
        p.scene = SixPondFlickScene::Left;
        p.max_judgements = 2;
        p.bobber_detect_fn = [&](const ImageView&, std::optional<Point>) {
            return make_turbo_bobber(BobberState::None, Point{0, 0}, 0.0);
        };

        const AimCastOutcome res = internal::run_six_pond_turbo_cast_v4(p);
        EXPECT_TRUE(res.status == AimCastStatus::CastRejected);
        EXPECT_TRUE(res.invalid_knob_early_abort);
        std::vector<TurboCastTouchEvent> pre_up_moves;
        for (const auto& ev : backend.events) {
            if (ev.op == "up") break;
            if (ev.op == "move") pre_up_moves.push_back(ev);
        }
        // 3 次 rescue move + 至少 3 次完整干撤回拖（严禁 pre_up_moves == 3 原地秒放）
        EXPECT_TRUE(pre_up_moves.size() >= 6u);
        EXPECT_TRUE(std::hypot(static_cast<double>(pre_up_moves.back().x - cast_pt.x),
                               static_cast<double>(pre_up_moves.back().y - cast_pt.y)) <= 3.0);
    }

    // (b) 挽救后红球明显衰减（r=28 -> r=15, < 0.85x）-> 禁原地豁免，必须拖回原点确认连续 2 帧红球再抬手
    {
        FakeClock clock;
        TurboCastRecordingTouch backend;
        backend.clock = &clock;
        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku), &clock);
        CoordMapper mapper(1280, 720);
        const Point cast_pt = mapper.cast_stick_center();
        FakeHudProbe hud;
        VisionBundle vision;
        SixPondFishingConfig cfg = SixPondFishingConfig::from_json("{}");
        cfg.use_onnx = false;
        internal::SixPondAiModels ai{};
        FishingFunnel funnel;
        SixPondFlickGainStore gains;
        std::uint64_t fseq = 0;

        TurboCastLambdaFrames frames([&](int n) {
            if (n == 1) clock.sleep_s(0.20);
            Image img = make_water_bg_frame(n);
            int moves = 0;
            for (const auto& ev : backend.events) {
                if (ev.op == "move") ++moves;
            }
            if (moves == 0) {
                draw_red_knob_circle(img, cast_pt, 28); // 初帧强红 (~2463px)
            } else if (moves <= 3) {
                draw_red_knob_circle(img, cast_pt, 15); // 挽救后红球衰减至 ~706px (<0.85x)
            } else {
                draw_red_knob_circle(img, cast_pt, 28); // 干撤回原点后稳定强红
            }
            return img;
        });
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.vision = &vision;

        internal::SixPondTurboCastParams p{};
        p.ctx = &ctx;
        p.cfg = &cfg;
        p.ai = &ai;
        p.funnel = &funnel;
        p.flick_gains = &gains;
        p.frame_seq = &fseq;
        p.pond_id = "A3";
        p.target_xy = Point{420, 260};
        p.feet_pt = Point{640, 450};
        p.scene = SixPondFlickScene::Left;
        p.max_judgements = 2;
        p.bobber_detect_fn = [&](const ImageView&, std::optional<Point>) {
            return make_turbo_bobber(BobberState::None, Point{0, 0}, 0.0);
        };

        const AimCastOutcome res = internal::run_six_pond_turbo_cast_v4(p);
        EXPECT_TRUE(res.status == AimCastStatus::CastRejected);
        EXPECT_TRUE(res.invalid_knob_early_abort);
        std::vector<TurboCastTouchEvent> pre_up_moves;
        for (const auto& ev : backend.events) {
            if (ev.op == "up") break;
            if (ev.op == "move") pre_up_moves.push_back(ev);
        }
        EXPECT_TRUE(pre_up_moves.size() >= 6u);
        EXPECT_TRUE(std::hypot(static_cast<double>(pre_up_moves.back().x - cast_pt.x),
                               static_cast<double>(pre_up_moves.back().y - cast_pt.y)) <= 3.0);
    }
}

// 15K. R25：Phase 0 等圈超时放宽至 1.15s，CPU/网络抖动导致 ~1.02s 才出白圈时仍能命中释放而非 no_reticle_spawn；
// 超出 1.15s 仍无圈时安全取消返回 Cancelled。
void test_turbo_cast_v4_r25_phase0_jitter_window() {
    using namespace petit;
    using namespace petit::six_pond;

    // (a) 模拟高延迟底盘：按下后 1.00s 才出现命中白圈（已越过旧 0.95s 但 <1.15s）-> 正常双帧确认放竿
    {
        FakeClock clock;
        TurboCastRecordingTouch backend;
        backend.clock = &clock;
        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku), &clock);
        CoordMapper mapper(1280, 720);
        FakeHudProbe hud;
        VisionBundle vision;
        SixPondFishingConfig cfg = SixPondFishingConfig::from_json("{}");
        cfg.use_onnx = false;
        internal::SixPondAiModels ai{};
        FishingFunnel funnel;
        SixPondFlickGainStore gains;
        std::uint64_t fseq = 0;

        int cap_calls = 0;
        double first_hit_elapsed_s = 0.0;
        TurboCastLambdaFrames frames([&](int n) {
            ++cap_calls;
            if (first_hit_elapsed_s <= 0.0) {
                clock.sleep_s(0.080);
            }
            return make_water_bg_frame(n);
        });
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.vision = &vision;

        internal::SixPondTurboCastParams p{};
        p.ctx = &ctx;
        p.cfg = &cfg;
        p.ai = &ai;
        p.funnel = &funnel;
        p.flick_gains = &gains;
        p.frame_seq = &fseq;
        p.pond_id = "B2";
        p.target_xy = Point{740, 260};
        p.feet_pt = Point{640, 450};
        p.scene = SixPondFlickScene::Right37;
        p.max_judgements = 2;
        p.bobber_detect_fn = [&](const ImageView&, std::optional<Point>) {
            const double down_t = backend.events.empty() ? 0.0 : backend.events.front().ts;
            const double elapsed = clock.now_s() - down_t;
            if (elapsed < 0.99) {
                return make_turbo_bobber(BobberState::None, Point{0, 0}, 0.0);
            }
            if (first_hit_elapsed_s <= 0.0) {
                first_hit_elapsed_s = elapsed;
            }
            return make_turbo_bobber(BobberState::Hit, Point{740, 260}, 0.96);
        };
        p.live_fish_detect_fn = [](const ImageView&) {
            FishShadow f{};
            f.cx = 740;
            f.cy = 260;
            f.score = 0.92;
            return std::vector<FishShadow>{f};
        };

        const AimCastOutcome res = internal::run_six_pond_turbo_cast_v4(p);
        EXPECT_TRUE(res.status == AimCastStatus::HitCast);
        EXPECT_TRUE(res.cast_released);
        EXPECT_TRUE(first_hit_elapsed_s > 0.95 && first_hit_elapsed_s < 1.15);
    }

    // (b) 始终无白圈 -> 超过 1.15s 后安全取消，不死循环
    {
        FakeClock clock;
        TurboCastRecordingTouch backend;
        backend.clock = &clock;
        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku), &clock);
        CoordMapper mapper(1280, 720);
        FakeHudProbe hud;
        VisionBundle vision;
        SixPondFishingConfig cfg = SixPondFishingConfig::from_json("{}");
        cfg.use_onnx = false;
        internal::SixPondAiModels ai{};
        FishingFunnel funnel;
        SixPondFlickGainStore gains;
        std::uint64_t fseq = 0;

        TurboCastLambdaFrames frames([&](int n) {
            clock.sleep_s(0.080);
            return make_water_bg_frame(n);
        });
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.vision = &vision;

        internal::SixPondTurboCastParams p{};
        p.ctx = &ctx;
        p.cfg = &cfg;
        p.ai = &ai;
        p.funnel = &funnel;
        p.flick_gains = &gains;
        p.frame_seq = &fseq;
        p.pond_id = "B2";
        p.target_xy = Point{740, 260};
        p.feet_pt = Point{640, 450};
        p.scene = SixPondFlickScene::Right37;
        p.max_judgements = 2;
        p.bobber_detect_fn = [](const ImageView&, std::optional<Point>) {
            return make_turbo_bobber(BobberState::None, Point{0, 0}, 0.0);
        };

        const AimCastOutcome res = internal::run_six_pond_turbo_cast_v4(p);
        EXPECT_TRUE(res.status == AimCastStatus::Cancelled);
        EXPECT_TRUE(!res.cast_released);
        const double down_t = backend.events.empty() ? 0.0 : backend.events.front().ts;
        EXPECT_TRUE((clock.now_s() - down_t) >= 1.15);
    }
}

// 16A. Phase 1 Dry-SDF 全局最优干撤引擎：
// (a) A1/B1 70px 窄南步道 + 背后水池 + 东侧 500px 灰砖大庭院 -> 自动选出纯东高余量干地并淘汰正南/东南；
// (b) 双池拓扑 -> 自动选出南向干庭院并淘汰上侧双池水面。
void test_phase1_dry_sdf_cancel_planner() {
    using namespace petit;
    using namespace petit::six_pond;

    CoordMapper mapper(1280, 720);
    const Point cast_pt = mapper.cast_stick_center();
    const int drag_x0 = 12;
    const int drag_y0 = 100;
    const int drag_x1 = 1267;
    const int drag_y1 = 707;
    const SixPondFlickGain single_gain = SixPondFlickGainStore::default_gain(SixPondFlickScene::Single, 1.0);
    const SixPondFlickGain dbl_gain = SixPondFlickGainStore::default_gain(SixPondFlickScene::Right0, 1.0);

    // (a) A1/B1 地形：上池 y∈[120..352], 窄南步道 y∈[352..424], 背后绿池 y∈[424..660], x∈[100..640]；东侧 x>=640 为大片灰砖干庭院
    {
        Image a1_mask(320, 180, PixelFormat::Gray8, 0u);
        for (int y = 30; y < 88; ++y) {
            for (int x = 25; x < 160; ++x) a1_mask.row(y)[x] = 255u;
        }
        // 背后对向水池在南侧横向延伸至 x=940 (x_s=235)，还原 R29 A1 真实地形（正南与东南均入水，仅纯东灰砖大庭院全干）
        for (int y = 106; y < 165; ++y) {
            for (int x = 25; x < 235; ++x) a1_mask.row(y)[x] = 255u;
        }
        const SixPondWaterSdf dry_sdf = compute_dry_sdf_small(a1_mask.view());
        EXPECT_TRUE(dry_sdf.valid());
        EXPECT_TRUE(dry_sdf.dist_720(400.0, 500.0) == 0.0);  // 背后水池距离为 0
        EXPECT_TRUE(dry_sdf.dist_720(960.0, 680.0) == 0.0);  // 底部 HUD 区距离为 0
        EXPECT_TRUE(dry_sdf.dist_720(400.0, 388.0) < 42.0);  // 70px 窄步道最大余量受限
        EXPECT_TRUE(dry_sdf.dist_720(960.0, 320.0) >= 80.0); // 东侧大庭院高干地余量

        // 浮漂位于 A1 鱼位 (480, 260)，当前摇杆已向左偏 (-100, -40)
        const SixPondDryCancelPlan plan = plan_dry_sdf_cancel_targets(
            dry_sdf, Point{480, 260}, -100.0, -40.0, single_gain,
            cast_pt, drag_x0, drag_y0, drag_x1, drag_y1, 1.0, 420.0);
        EXPECT_TRUE(plan.valid);
        EXPECT_TRUE(plan.primary_clearance_720 >= 60.0);
        // 必须向东拉入东侧灰砖大庭院，严禁向正南或过偏东南跌入背后水池
        EXPECT_TRUE(plan.primary_pt.x > cast_pt.x + 60);
        EXPECT_TRUE(plan.primary_pt.y < cast_pt.y + 80);
        // 反算 ±20% 预测落点全部落在东侧宽干地（robust_clr >= 60）
        const double dsx = static_cast<double>(plan.primary_pt.x - cast_pt.x) - (-100.0);
        const double dsy = static_cast<double>(plan.primary_pt.y - cast_pt.y) - (-40.0);
        const double ky = (dsy < 0.0) ? single_gain.ky_up : single_gain.ky_dn;
        for (const double ks : {0.80, 1.00, 1.20}) {
            const double px = 480.0 + dsx * single_gain.kx * ks;
            const double py = 260.0 + dsy * ky * ks;
            EXPECT_TRUE(px >= 640.0);
            EXPECT_TRUE(dry_sdf.dist_720(px, py) >= 60.0);
        }
    }

    // (b) 双池拓扑（上中区 y∈[120..392] 双池，南侧 y∈[400..632] 宽阔南干步道）-> 选出南向干庭院并淘汰上侧双池水面
    {
        Image dbl_mask(320, 180, PixelFormat::Gray8, 0u);
        for (int y = 30; y < 98; ++y) {
            for (int x = 35; x < 142; ++x) dbl_mask.row(y)[x] = 255u;
            for (int x = 158; x < 285; ++x) dbl_mask.row(y)[x] = 255u;
        }
        const Image cancel_mask = build_six_pond_cancel_mask_small(dbl_mask.view(), 1, 0.0);
        const SixPondWaterSdf dry_sdf = compute_dry_sdf_small(cancel_mask.view());
        EXPECT_TRUE(dry_sdf.valid());
        EXPECT_TRUE(dry_sdf.dist_720(800.0, 260.0) == 0.0);  // 上侧右池水面
        EXPECT_TRUE(dry_sdf.dist_720(640.0, 520.0) >= 60.0); // 南向干步道

        const SixPondDryCancelPlan plan = plan_dry_sdf_cancel_targets(
            dry_sdf, Point{780, 300}, 40.0, -30.0, dbl_gain,
            cast_pt, drag_x0, drag_y0, drag_x1, drag_y1, 1.0, 420.0);
        EXPECT_TRUE(plan.valid);
        EXPECT_TRUE(plan.primary_clearance_720 >= 50.0);
        EXPECT_TRUE(plan.primary_pt.y > cast_pt.y + 60); // 必须南拉进南向干庭院而非北拉上池
        const double dsx = static_cast<double>(plan.primary_pt.x - cast_pt.x) - 40.0;
        const double dsy = static_cast<double>(plan.primary_pt.y - cast_pt.y) - (-30.0);
        const double ky = (dsy < 0.0) ? dbl_gain.ky_up : dbl_gain.ky_dn;
        for (const double ks : {0.80, 1.00, 1.20}) {
            const double px = 780.0 + dsx * dbl_gain.kx * ks;
            const double py = 300.0 + dsy * ky * ks;
            EXPECT_TRUE(py >= 400.0 && py <= 620.0);
            EXPECT_TRUE(dry_sdf.dist_720(px, py) >= 50.0);
        }
    }
}

// 16B. Phase 1 无偏过冲增益学习 + kMaxGain=3.00 + 未标定 0.72 阻尼：
// 未标定 Left 场景 j=1 以小步 |dsx|≈15px 过冲（d_after > d_before, obs_kx≈2.5），仍写回 flick_gains 且 j=2 命中。
void test_phase1_unbiased_overshoot_gain_learning() {
    using namespace petit;
    using namespace petit::six_pond;
    const double dpi_r = test_720p_dpi_ratio();

    FakeClock clock;
    TurboCastRecordingTouch backend;
    backend.clock = &clock;
    TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku), &clock);
    CoordMapper mapper(1280, 720);
    const Point cast_pt = mapper.cast_stick_center();
    FakeHudProbe hud;
    VisionBundle vision;
    SixPondFishingConfig cfg = SixPondFishingConfig::from_json("{}");
    cfg.use_onnx = false;
    internal::SixPondAiModels ai{};
    FishingFunnel funnel;
    SixPondFlickGainStore gains;
    std::uint64_t fseq = 0;

    TurboCastLambdaFrames frames([&](int n) { return make_water_bg_frame(n); });
    TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &touch;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.hud_probe = &hud;
    ctx.vision = &vision;

    internal::SixPondTurboCastParams p{};
    p.ctx = &ctx;
    p.cfg = &cfg;
    p.ai = &ai;
    p.funnel = &funnel;
    p.flick_gains = &gains;
    p.frame_seq = &fseq;
    p.pond_id = "A3";
    p.target_xy = Point{520, 260};
    p.feet_pt = Point{640, 450};
    p.scene = SixPondFlickScene::Left;
    p.max_judgements = 2;
    p.live_fish_detect_fn = [](const ImageView&) {
        FishShadow f{};
        f.cx = 520;
        f.cy = 260;
        f.score = 0.90;
        return std::vector<FishShadow>{f};
    };
    int j1_end_moves = 0;
    p.bobber_detect_fn = [&](const ImageView&, std::optional<Point>) {
        int moves = 0;
        for (const auto& ev : backend.events) {
            if (ev.op == "move") ++moves;
        }
        // Phase 0：距鱼 35px（d_before = 35），未标定 Left 0.72 阻尼算出 move_dsx ≈ -15px（>=12 且 <22）
        if (moves == 0) {
            return make_turbo_bobber(BobberState::Miss, Point{555, 260});
        }
        if (j1_end_moves == 0) {
            j1_end_moves = moves;
        }
        // j=1 过冲至 (512, 296)：cl_x = -43px (obs_kx ≈ 2.47 > 2.05)，且 d_after ≈ 36.9 > d_before (35.0)
        if (moves == j1_end_moves) {
            return make_turbo_bobber(BobberState::Miss, Point{512, 296});
        }
        // j=2 依据学出的高增益精准上推命中鱼影
        return make_turbo_bobber(BobberState::Hit, Point{520, 260}, 0.94);
    };

    const AimCastOutcome res = internal::run_six_pond_turbo_cast_v4(p);
    EXPECT_TRUE(res.status == AimCastStatus::HitCast);
    EXPECT_TRUE(res.cast_released && res.hit_fish);

    // 验证 j=1 小步幅确实落在 [12, 20]（受未标定 0.72 阻尼控制）
    double j1_dsx = 0.0;
    int seen = 0;
    for (const auto& ev : backend.events) {
        if (ev.op == "move") {
            ++seen;
            if (seen == j1_end_moves) {
                j1_dsx = std::abs(static_cast<double>(ev.x - cast_pt.x));
                break;
            }
        }
    }
    EXPECT_TRUE(j1_dsx >= 12.0 && j1_dsx <= 20.0);

    // 验证即使 d_after > d_before 且 obs_kx > 2.05，依然成功写回 flick_gains（kMaxGain=3.00）
    const auto g_after = gains.get(SixPondFlickScene::Left, dpi_r);
    EXPECT_TRUE(g_after.samples_x >= 1);
    EXPECT_TRUE(g_after.kx > 1.95 * dpi_r);
}

// 16C. Phase 1 水体 SDF 物理实线放竿门控：
// near_elevated_south_wall=true 下，d=31px 实线在水中 (sdf>=10px) 立刻放竿，在水泥唇 (sdf<10px) 被拦截。
void test_phase1_water_sdf_physical_solid_release_gate() {
    using namespace petit;
    using namespace petit::six_pond;
    const double dpi_r = test_720p_dpi_ratio();

    // 构造 320x180 水掩膜：水面 y_720 ∈ [120..400] (y_s ∈ [30..100]), x_720 ∈ [120..1160] (x_s ∈ [30..290])
    Image water_mask(320, 180, PixelFormat::Gray8, 0u);
    for (int y = 30; y < 100; ++y) {
        for (int x = 30; x < 290; ++x) water_mask.row(y)[x] = 255u;
    }
    const SixPondWaterSdf water_sdf = compute_water_sdf_small(water_mask.view());
    EXPECT_TRUE(water_sdf.valid());
    EXPECT_TRUE(water_sdf.dist_720(531.0, 260.0) >= 100.0); // 开阔水面内部 (>> 10px)
    EXPECT_TRUE(water_sdf.dist_720(531.0, 396.0) < 10.0);   // 紧贴南岸水泥唇 (< 10px)

    auto run_case = [&](Point fish_pt, Point hit_bobber_pt) -> AimCastOutcome {
        FakeClock clock;
        TurboCastRecordingTouch backend;
        backend.clock = &clock;
        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku), &clock);
        CoordMapper mapper(1280, 720);
        FakeHudProbe hud;
        VisionBundle vision;
        SixPondFishingConfig cfg = SixPondFishingConfig::from_json("{}");
        cfg.use_onnx = false;
        internal::SixPondAiModels ai{};
        FishingFunnel funnel;
        SixPondFlickGainStore gains;
        (void)gains.observe_x(SixPondFlickScene::Single, 1.35 * dpi_r, dpi_r);
        std::uint64_t fseq = 0;

        TurboCastLambdaFrames frames([&](int n) { return make_water_bg_frame(n); });
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.vision = &vision;

        internal::SixPondTurboCastParams p{};
        p.ctx = &ctx;
        p.cfg = &cfg;
        p.ai = &ai;
        p.funnel = &funnel;
        p.flick_gains = &gains;
        p.frame_seq = &fseq;
        p.pond_id = "A1";
        p.target_xy = fish_pt;
        p.feet_pt = Point{640, 450};
        p.scene = SixPondFlickScene::Single;
        p.near_elevated_south_wall = true;
        p.active_sdf = &water_sdf;
        p.max_judgements = 2;
        p.live_fish_detect_fn = [fish_pt](const ImageView&) {
            FishShadow f{};
            f.cx = fish_pt.x;
            f.cy = fish_pt.y;
            f.score = 0.90;
            return std::vector<FishShadow>{f};
        };
        p.bobber_detect_fn = [&](const ImageView&, std::optional<Point>) {
            int moves = 0;
            for (const auto& ev : backend.events) {
                if (ev.op == "move") ++moves;
            }
            if (moves == 0) return make_turbo_bobber(BobberState::Miss, Point{fish_pt.x + 80, fish_pt.y});
            // j=1 落到距鱼 31px 的高置信实线
            return make_turbo_bobber(BobberState::Hit, hit_bobber_pt, 0.88);
        };
        return internal::run_six_pond_turbo_cast_v4(p);
    };

    // (a) j=1 亮起实线 (d=31px, conf=0.88) -> R32 松绑后立刻放竿（HitCast），绝不因旧 SDF 或 j==1 门槛拒放飘杆
    const AimCastOutcome in_water = run_case(Point{500, 260}, Point{531, 260});
    EXPECT_TRUE(in_water.status == AimCastStatus::HitCast);
    EXPECT_TRUE(in_water.cast_released && in_water.hit_fish);

    // (b) 远离鱼影的南壁假实线（d=78px, dy=+76px）-> 仍由物理底线（d<=62 && dy<=36）可靠拦截（!cast_released）
    const AimCastOutcome on_wall_fake = run_case(Point{500, 320}, Point{520, 396});
    EXPECT_TRUE(!on_wall_fake.cast_released);
    EXPECT_TRUE(on_wall_fake.status == AimCastStatus::Cancelled);
}

// 16D. R31 Dry-SDF 绝对 p0 锚定 + 4 档半径采样：
// (a) out_of_range 饱和 cur_sx=+380 下，以 p0 锚定仍准确选出南向高余量干岸；
// (b) A1 窄南步道 + 背后大池 + 宽北岸下，4 档采样使 -420px 正北方向命中屏内宽北干岸不再因出界计 0。
void test_r31_dry_sdf_p0_anchor_and_four_tier_radius() {
    using namespace petit;
    using namespace petit::six_pond;

    CoordMapper mapper(1280, 720);
    const Point cast_pt = mapper.cast_stick_center();
    const int drag_x0 = 12;
    const int drag_y0 = 100;
    const int drag_x1 = 1267;
    const int drag_y1 = 707;
    const SixPondFlickGain dbl_gain = SixPondFlickGainStore::default_gain(SixPondFlickScene::Right0, 1.0);
    const SixPondFlickGain single_gain = SixPondFlickGainStore::default_gain(SixPondFlickScene::Single, 1.0);

    // (a) out_of_range 饱和 cur_sx=+380：以 p0_720=(740, 300) 为绝对锚点仍选出南向干岸（±20% 落点均 >=50px）
    {
        Image dbl_mask(320, 180, PixelFormat::Gray8, 0u);
        for (int y = 30; y < 98; ++y) {
            for (int x = 35; x < 142; ++x) dbl_mask.row(y)[x] = 255u;
            for (int x = 158; x < 285; ++x) dbl_mask.row(y)[x] = 255u;
        }
        const Image cancel_mask = build_six_pond_cancel_mask_small(dbl_mask.view(), 1, 0.0);
        const SixPondWaterSdf dry_sdf = compute_dry_sdf_small(cancel_mask.view());
        const Point p0{740, 300};
        const SixPondDryCancelPlan plan = plan_dry_sdf_cancel_targets(
            dry_sdf, Point{1020, 260}, /*cur_sx=*/380.0, /*cur_sy=*/40.0, dbl_gain,
            cast_pt, drag_x0, drag_y0, drag_x1, drag_y1, 1.0, 420.0, p0);
        EXPECT_TRUE(plan.valid);
        EXPECT_TRUE(plan.primary_clearance_720 >= 50.0);
        EXPECT_TRUE(plan.primary_pt.y > cast_pt.y + 60);
        const double cand_sx = static_cast<double>(plan.primary_pt.x - cast_pt.x);
        const double cand_sy = static_cast<double>(plan.primary_pt.y - cast_pt.y);
        const double ky = (cand_sy < 0.0) ? dbl_gain.ky_up : dbl_gain.ky_dn;
        for (const double ks : {0.80, 1.00, 1.20}) {
            const double px = static_cast<double>(p0.x) + cand_sx * dbl_gain.kx * ks;
            const double py = static_cast<double>(p0.y) + cand_sy * ky * ks;
            EXPECT_TRUE(px >= 16.0 && px <= 1264.0 && py >= 400.0 && py <= 620.0);
            EXPECT_TRUE(dry_sdf.dist_720(px, py) >= 50.0);
        }
    }

    // (b) A1 地形（窄南步道 + 背后通栏水池 + 宽北干岸 y∈[8..180]），东侧水延伸至 x=1040（+135px 够不到东岸）
    {
        Image a1_north_mask(320, 180, PixelFormat::Gray8, 0u);
        for (int y = 45; y < 90; ++y) {
            for (int x = 25; x < 260; ++x) a1_north_mask.row(y)[x] = 255u; // 主水池 y∈[180..360]
        }
        for (int y = 107; y < 165; ++y) {
            for (int x = 10; x < 310; ++x) a1_north_mask.row(y)[x] = 255u; // 背后通栏水池 y∈[428..660]
        }
        const SixPondWaterSdf dry_sdf = compute_dry_sdf_small(a1_north_mask.view());
        const Point p0{520, 260};
        const SixPondDryCancelPlan plan = plan_dry_sdf_cancel_targets(
            dry_sdf, p0, 0.0, 0.0, single_gain,
            cast_pt, drag_x0, drag_y0, drag_x1, drag_y1, 1.0, 420.0, p0);
        EXPECT_TRUE(plan.valid);
        EXPECT_TRUE(plan.primary_clearance_720 >= 30.0);
        // 必须选中北岸安全干地（cand_sy < -60）而非被 1.00 冲出屏幕计 0 或落进南侧背后池
        EXPECT_TRUE(plan.primary_pt.y < cast_pt.y - 60);
    }
}

// 16E. R31/R37 视觉闭环岸位/隔堤测量 + 左池 -37° 对称偏镜 + 恢复右池 0° R8 稳态微转：
// (a) 0° 已到位保持 R8 0ms 免微转（不因 d_curb>36 盲目正北撞入 curb=12px）；强重试贴坎 (d_curb<=24) 偏东北脱角；
// (b) +37° 已彻底脱隔堤角 (>=50px) 且贴水沿 (<=26px) -> 跳过右滑只做 85ms 垂直面水轻点；
// (c) +37° 紧贴隔堤角 (div_clear=10px) -> 保持 215ms 右滑 + 95ms 面水二段；
// (d) -37° 左池对称偏镜（LeftPool37 / Left37）：南半区鱼 (520,358) 移入中央开阔区精准归属 B3、隔离 B2，微转原地正对 [-0.60π,-0.52π]。
void test_r31_visual_closed_loop_shore_servo() {
    using namespace petit;
    using namespace petit::six_pond;
    constexpr double kPi = 3.14159265358979323846;
    const SixPondPoolBox right_box{true, 650.0, 140.0, 1080.0, 380.0, 860.0, 250.0};

    // (a) 0° 已在隔堤右侧 (div=580, d_curb≈48)：常规同池续钓 0ms 免微转；贴坎 (d_curb=14) 强重试偏东北 [-0.36π, -0.28π] 脱角不撞北墙
    {
        Image mask0(320, 180, PixelFormat::Gray8, 0u);
        for (int y = 30; y <= 100; ++y) {
            for (int x = 150; x < 280; ++x) mask0.row(y)[x] = 255u;
        }
        const SixPondShoreMargins shore = measure_six_pond_shore_margins(mask0.view(), 1, 0.0, 580.0);
        EXPECT_TRUE(shore.valid);
        EXPECT_TRUE(shore.d_curb_720 >= 44.0 && shore.d_curb_720 <= 56.0);
        EXPECT_TRUE(std::abs(shore.div_clear_720 - 60.0) < 1e-6);

        const auto keep_plan = plan_six_pond_body_pivot(
            SixPondPondSideState::RightPool, "A2", 0.0, /*force_strong=*/false,
            /*station_pivoted=*/true, /*pool_changed=*/false, -0.42 * kPi, 860.0,
            860.0, 260.0, 640.0, 450.0, right_box, /*divider_x_720=*/580.0, shore);
        EXPECT_TRUE(!keep_plan.should_pivot);

        const SixPondShoreMargins jammed_shore{true, 14.0, 40.0};
        const auto escape_plan = plan_six_pond_body_pivot(
            SixPondPondSideState::RightPool, "B2", 0.0, /*force_strong=*/true,
            /*station_pivoted=*/true, /*pool_changed=*/false, -0.44 * kPi, 860.0,
            860.0, 260.0, 640.0, 450.0, right_box, /*divider_x_720=*/580.0, jammed_shore);
        EXPECT_TRUE(escape_plan.should_pivot);
        EXPECT_TRUE(escape_plan.angle_rad >= -0.36 * kPi - 1e-6 && escape_plan.angle_rad <= -0.28 * kPi + 1e-6);
        EXPECT_TRUE(std::abs(escape_plan.dur_s - 0.155) < 1e-6);
    }

    // (b) +37° 已脱隔堤角且贴水沿：斜南岸距脚位沿 -118° 仅 16px，沿 -208° 宽阔开水 >=80px 才遇干隔堤
    {
        Image mask37(320, 180, PixelFormat::Gray8, 0u);
        const double norm_rad = -118.0 * kPi / 180.0;
        const double nx = std::cos(norm_rad);
        const double ny = std::sin(norm_rad);
        const double div_rad = -208.0 * kPi / 180.0;
        const double dx_div = std::cos(div_rad);
        const double dy_div = std::sin(div_rad);
        for (int y = 0; y < 180; ++y) {
            for (int x = 0; x < 320; ++x) {
                const double x720 = x * 4.0;
                const double y720 = y * 4.0;
                const double rx = x720 - 640.0;
                const double ry = y720 - 450.0;
                const double proj_n = rx * nx + ry * ny;   // 沿 -118° 入水深度
                const double proj_d = rx * dx_div + ry * dy_div; // 沿 -208° 朝左隔堤距离
                if (proj_n >= 16.0 && proj_n <= 260.0 && proj_d <= 80.0) {
                    mask37.row(y)[x] = 255u;
                }
            }
        }
        const SixPondShoreMargins shore = measure_six_pond_shore_margins(mask37.view(), 1, 37.0, std::nullopt);
        EXPECT_TRUE(shore.valid);
        EXPECT_TRUE(shore.d_curb_720 >= 12.0 && shore.d_curb_720 <= 24.0);
        EXPECT_TRUE(shore.div_clear_720 >= 70.0);

        const auto plan = plan_six_pond_body_pivot(
            SixPondPondSideState::Center, "B2", 37.0, /*force_strong=*/false,
            /*station_pivoted=*/false, /*pool_changed=*/true, -1.57, 640.0,
            720.0, 240.0, 640.0, 450.0, right_box, std::nullopt, shore);
        EXPECT_TRUE(plan.should_pivot);
        EXPECT_TRUE(!plan.has_face_tap); // 已脱角贴岸：跳过右滑仅做 120ms 朝角平分线面水轻点
        EXPECT_TRUE(std::abs(plan.angle_rad - (-0.55 * kPi)) < 1e-6);
        EXPECT_TRUE(std::abs(plan.dur_s - 0.120) < 1e-6);
    }

    // (c) +37° 紧贴隔堤角（div_clear=10px）：保持 215ms 右滑 + R39 145ms 角平分线面水二段
    {
        const SixPondShoreMargins tight_shore{true, 20.0, 10.0};
        const auto plan = plan_six_pond_body_pivot(
            SixPondPondSideState::Center, "B2", 37.0, /*force_strong=*/false,
            /*station_pivoted=*/false, /*pool_changed=*/true, -1.57, 640.0,
            720.0, 240.0, 640.0, 450.0, right_box, std::nullopt, tight_shore);
        EXPECT_TRUE(plan.should_pivot && plan.has_face_tap);
        EXPECT_TRUE(std::abs(plan.angle_rad - (-0.25 * kPi)) < 1e-6);
        EXPECT_TRUE(std::abs(plan.dur_s - 0.215) < 1e-5);
        EXPECT_TRUE(std::abs(plan.face_dur_s - 0.145) < 1e-6);
    }

    // (d) R37 左抬高池（A3/B3）-37° 对称偏镜：南半区移入屏幕中央开阔区 (520,358) 归属 B3、排斥 B2，LeftPool37 微转原地对水不撞西台
    {
        EXPECT_TRUE(resolve_six_pond_flick_scene(std::optional<int>(-1), -37.0) == SixPondFlickScene::Left37);
        EXPECT_TRUE(fish_belongs_to_pond_with_bias("B3", 520.0, 358.0, -37.0));
        EXPECT_TRUE(!fish_belongs_to_pond_with_bias("B2", 520.0, 358.0, -37.0));
        EXPECT_TRUE(!is_unreachable_six_pond_left_dead_zone(-1, -37.0, 520.0, 125.0));

        const SixPondPoolBox left37_box{true, 260.0, 120.0, 860.0, 380.0, 560.0, 260.0};
        const auto p_enter = plan_six_pond_body_pivot(
            SixPondPondSideState::Center, "B3", -37.0, /*force_strong=*/false,
            /*station_pivoted=*/false, /*pool_changed=*/true, -1.57, 640.0,
            520.0, 358.0, 640.0, 450.0, left37_box, std::nullopt);
        EXPECT_TRUE(p_enter.should_pivot && !p_enter.has_face_tap);
        EXPECT_TRUE(p_enter.angle_rad >= -0.60 * kPi - 1e-6 && p_enter.angle_rad <= -0.52 * kPi + 1e-6);
        EXPECT_TRUE(std::abs(p_enter.dur_s - 0.145) < 1e-6);

        const auto p_keep = plan_six_pond_body_pivot(
            SixPondPondSideState::LeftPool37, "B3", -37.0, /*force_strong=*/false,
            /*station_pivoted=*/true, /*pool_changed=*/false, p_enter.angle_rad, 520.0,
            540.0, 340.0, 640.0, 450.0, left37_box, std::nullopt);
        EXPECT_TRUE(!p_keep.should_pivot);
    }
}

// 16F. R35 严格 2 步闭环（禁 3 步乱飘）+ 物理稳态确认（28ms/22ms + drift2 <= 12）
void test_r31_event_driven_frame_flip_and_pass1_drift_guard() {
    using namespace petit;
    using namespace petit::six_pond;

    // (a) 严格 2 步上限：j=1/j=2 始终未亮实线时不扩展 j=3 乱飘，干净干撤退出；j=2 亮实线 (d=28px, conf=0.68) 立刻放竿
    {
        FakeClock clock;
        TurboCastRecordingTouch backend;
        backend.clock = &clock;
        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku), &clock);
        CoordMapper mapper(1280, 720);
        FakeHudProbe hud;
        VisionBundle vision;
        SixPondFishingConfig cfg = SixPondFishingConfig::from_json("{}");
        cfg.use_onnx = false;
        internal::SixPondAiModels ai{};
        FishingFunnel funnel;
        SixPondFlickGainStore gains;
        std::uint64_t fseq = 0;

        TurboCastLambdaFrames frames([&](int n) { return make_water_bg_frame(n); });
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.vision = &vision;

        internal::SixPondTurboCastParams p{};
        p.ctx = &ctx;
        p.cfg = &cfg;
        p.ai = &ai;
        p.funnel = &funnel;
        p.flick_gains = &gains;
        p.frame_seq = &fseq;
        p.pond_id = "A2";
        p.target_xy = Point{700, 260};
        p.feet_pt = Point{640, 450};
        p.scene = SixPondFlickScene::Right0;
        p.max_judgements = 2;
        p.live_fish_detect_fn = [](const ImageView&) {
            FishShadow f{};
            f.cx = 700;
            f.cy = 260;
            f.score = 0.90;
            return std::vector<FishShadow>{f};
        };
        int last_seen_moves = 0;
        int move_batches = 0;
        p.bobber_detect_fn = [&](const ImageView&, std::optional<Point>) {
            int cur_moves = 0;
            for (const auto& ev : backend.events) {
                if (ev.op == "move") ++cur_moves;
            }
            if (cur_moves > last_seen_moves) {
                ++move_batches;
                last_seen_moves = cur_moves;
            }
            if (move_batches == 0) return make_turbo_bobber(BobberState::Miss, Point{560, 260});
            if (move_batches == 1) return make_turbo_bobber(BobberState::Miss, Point{660, 260});
            return make_turbo_bobber(BobberState::Hit, Point{672, 260}, 0.68); // j=2 双实线直接放竿，不扩 j=3
        };

        const AimCastOutcome res = internal::run_six_pond_turbo_cast_v4(p);
        EXPECT_TRUE(res.status == AimCastStatus::HitCast);
        EXPECT_TRUE(res.cast_released && res.hit_fish);
        EXPECT_TRUE(move_batches == 2);
    }

    // (b) pass=0 与 pass=1 连续漂移 > 14.0（高速飞掠）-> 必须拦截绝不误放竿
    {
        FakeClock clock;
        TurboCastRecordingTouch backend;
        backend.clock = &clock;
        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku), &clock);
        CoordMapper mapper(1280, 720);
        FakeHudProbe hud;
        VisionBundle vision;
        SixPondFishingConfig cfg = SixPondFishingConfig::from_json("{}");
        cfg.use_onnx = false;
        internal::SixPondAiModels ai{};
        FishingFunnel funnel;
        SixPondFlickGainStore gains;
        std::uint64_t fseq = 0;

        TurboCastLambdaFrames frames([&](int n) { return make_water_bg_frame(n); });
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.vision = &vision;

        internal::SixPondTurboCastParams p{};
        p.ctx = &ctx;
        p.cfg = &cfg;
        p.ai = &ai;
        p.funnel = &funnel;
        p.flick_gains = &gains;
        p.frame_seq = &fseq;
        p.pond_id = "A1";
        p.target_xy = Point{640, 260};
        p.feet_pt = Point{640, 450};
        p.scene = SixPondFlickScene::Single;
        p.max_judgements = 2;
        p.live_fish_detect_fn = [](const ImageView&) {
            FishShadow f{};
            f.cx = 640;
            f.cy = 260;
            f.score = 0.90;
            return std::vector<FishShadow>{f};
        };
        int calls = 0;
        p.bobber_detect_fn = [&](const ImageView&, std::optional<Point>) {
            ++calls;
            if (calls == 1) return make_turbo_bobber(BobberState::Hit, Point{640, 260}, 0.93);
            if (calls == 2) return make_turbo_bobber(BobberState::Hit, Point{668, 260}, 0.93); // pass=0 漂移 28px > 24
            if (calls == 3) return make_turbo_bobber(BobberState::Hit, Point{692, 260}, 0.93); // pass=1 仍漂移 24px > 20
            return make_turbo_bobber(BobberState::Miss, Point{710, 260});
        };

        const AimCastOutcome res = internal::run_six_pond_turbo_cast_v4(p);
        EXPECT_TRUE(!res.cast_released);
        EXPECT_TRUE(res.status == AimCastStatus::Cancelled);
        EXPECT_TRUE(calls >= 3);
    }

    // (c) R36 移动鱼速度预判 2 步直达：j=1 静止双帧测得鱼向右游动 (+80 px/s) -> 即使 j=1 亮实线也绝不提前甩钩，
    //     而是由 j=2 叠加提前量（> 当前鱼位 x）2 步直达游动鱼正前方放竿！
    {
        FakeClock clock;
        TurboCastRecordingTouch backend;
        backend.clock = &clock;
        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku), &clock);
        CoordMapper mapper(1280, 720);
        const Point cast_pt = mapper.cast_stick_center();
        FakeHudProbe hud;
        VisionBundle vision;
        SixPondFishingConfig cfg = SixPondFishingConfig::from_json("{}");
        cfg.use_onnx = false;
        internal::SixPondAiModels ai{};
        FishingFunnel funnel;
        SixPondFlickGainStore gains;
        (void)gains.observe_x(SixPondFlickScene::Single, 1.35 * test_720p_dpi_ratio(), test_720p_dpi_ratio());
        std::uint64_t fseq = 0;

        TurboCastLambdaFrames frames([&](int n) { return make_water_bg_frame(n); });
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.vision = &vision;

        internal::SixPondTurboCastParams p{};
        p.ctx = &ctx;
        p.cfg = &cfg;
        p.ai = &ai;
        p.funnel = &funnel;
        p.flick_gains = &gains;
        p.frame_seq = &fseq;
        p.pond_id = "A1";
        p.target_xy = Point{520, 260};
        p.feet_pt = Point{640, 450};
        p.scene = SixPondFlickScene::Single;
        p.max_judgements = 2;

        // 鱼以 +90 px/s 匀速向右游动：f(t) = 520 + 90 * (t - t_init)
        double t_init = -1.0;
        p.live_fish_detect_fn = [&](const ImageView&) {
            if (t_init < 0.0) t_init = clock.now_s();
            const double dt = std::max(0.0, clock.now_s() - t_init);
            FishShadow f{};
            f.cx = static_cast<int>(std::lround(520.0 + 90.0 * dt));
            f.cy = 260;
            f.score = 0.92;
            return std::vector<FishShadow>{f};
        };

        int last_seen_moves = 0;
        int move_batches = 0;
        int j1_end_ax = cast_pt.x;
        int j2_end_ax = cast_pt.x;
        int j1_bob_x = -1;
        p.bobber_detect_fn = [&](const ImageView&, std::optional<Point>) {
            int cur_moves = 0;
            int last_x = cast_pt.x;
            for (const auto& ev : backend.events) {
                if (ev.op == "move") {
                    ++cur_moves;
                    last_x = ev.x;
                }
            }
            if (cur_moves > last_seen_moves) {
                ++move_batches;
                last_seen_moves = cur_moves;
                if (move_batches == 1) j1_end_ax = last_x;
                if (move_batches == 2) j2_end_ax = last_x;
            }
            if (move_batches == 0) return make_turbo_bobber(BobberState::Miss, Point{460, 260});
            const double dt = (t_init >= 0.0) ? std::max(0.0, clock.now_s() - t_init) : 0.0;
            const int cur_fx = static_cast<int>(std::lround(520.0 + 90.0 * dt));
            // 摇杆静止后浮漂停留在真实落水点 j1_bob_x，鱼以 +90 px/s 继续向右游离；即使首帧亮实线也禁止 j=1 抢放
            if (move_batches == 1) {
                if (j1_bob_x < 0) j1_bob_x = cur_fx - 6;
                return make_turbo_bobber(BobberState::Hit, Point{j1_bob_x, 260}, 0.90);
            }
            return make_turbo_bobber(BobberState::Hit, Point{cur_fx + 18, 260}, 0.92);
        };

        const AimCastOutcome res = internal::run_six_pond_turbo_cast_v4(p);
        EXPECT_TRUE(res.status == AimCastStatus::HitCast);
        EXPECT_TRUE(res.cast_released && res.hit_fish);
        // 严格 2 步完成拦截（绝不 j=1 甩钩，绝不 3 步乱飘），且 j=2 明显向右超前预判
        EXPECT_TRUE(move_batches == 2);
        EXPECT_TRUE(j2_end_ax > j1_end_ax + 12);
    }

    // (d) R37 抗 YOLO 框抖动：静止鱼存在 ±3px 抖动 (520 -> 517 -> 522) 时绝不伪造假速度，j=1 落入鱼心 (d<=28px) 立即 1 步快放
    {
        FakeClock clock;
        TurboCastRecordingTouch backend;
        backend.clock = &clock;
        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku), &clock);
        CoordMapper mapper(1280, 720);
        FakeHudProbe hud;
        VisionBundle vision;
        SixPondFishingConfig cfg = SixPondFishingConfig::from_json("{}");
        cfg.use_onnx = false;
        internal::SixPondAiModels ai{};
        FishingFunnel funnel;
        SixPondFlickGainStore gains;
        (void)gains.observe_x(SixPondFlickScene::Single, 1.35 * test_720p_dpi_ratio(), test_720p_dpi_ratio());
        std::uint64_t fseq = 0;

        TurboCastLambdaFrames frames([&](int n) { return make_water_bg_frame(n); });
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.vision = &vision;

        internal::SixPondTurboCastParams p{};
        p.ctx = &ctx;
        p.cfg = &cfg;
        p.ai = &ai;
        p.funnel = &funnel;
        p.flick_gains = &gains;
        p.frame_seq = &fseq;
        p.pond_id = "A1";
        p.target_xy = Point{520, 260};
        p.feet_pt = Point{640, 450};
        p.scene = SixPondFlickScene::Single;
        p.max_judgements = 2;

        int fish_calls = 0;
        p.live_fish_detect_fn = [&](const ImageView&) {
            ++fish_calls;
            FishShadow f{};
            f.cx = (fish_calls == 1) ? 520 : ((fish_calls == 2) ? 517 : 522);
            f.cy = 260;
            f.score = 0.92;
            return std::vector<FishShadow>{f};
        };

        int last_seen_moves = 0;
        int move_batches = 0;
        p.bobber_detect_fn = [&](const ImageView&, std::optional<Point>) {
            int cur_moves = 0;
            for (const auto& ev : backend.events) {
                if (ev.op == "move") ++cur_moves;
            }
            if (cur_moves > last_seen_moves) {
                ++move_batches;
                last_seen_moves = cur_moves;
            }
            if (move_batches == 0) return make_turbo_bobber(BobberState::Miss, Point{460, 260});
            return make_turbo_bobber(BobberState::Hit, Point{516, 260}, 0.90);
        };

        const AimCastOutcome res = internal::run_six_pond_turbo_cast_v4(p);
        EXPECT_TRUE(res.status == AimCastStatus::HitCast);
        EXPECT_TRUE(res.cast_released && res.hit_fish);
        EXPECT_TRUE(move_batches == 1);
    }
    // (e) R38 蘑菇帽遮挡实线豁免（Hit 低置信 0.52 / bobber_vision:878 降级 Miss+ai_label=None+p_ms=0.04+ring_cov=0.65）+ 巨骨舌鱼 36/36 放行 vs 56/45 空水外圈拦截 + 撤竿前实线复核 + +37° 干撤掩膜不涂瞎右侧干步道
    {
        // 1) 蘑菇帽遮挡导致 bobber_vision:878 将几何实环降级为 Miss（ai_label=None, p_ms=0.04, p_sol=0.38, ring_cov=0.65, transitions=4, d=10px）-> 正常放竿 HitCast
        FakeClock clock;
        TurboCastRecordingTouch backend;
        backend.clock = &clock;
        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku), &clock);
        CoordMapper mapper(1280, 720);
        FakeHudProbe hud;
        VisionBundle vision;
        SixPondFishingConfig cfg = SixPondFishingConfig::from_json("{}");
        cfg.use_onnx = false;
        internal::SixPondAiModels ai{};
        FishingFunnel funnel;
        SixPondFlickGainStore gains;
        (void)gains.observe_x(SixPondFlickScene::Right0, 1.40 * test_720p_dpi_ratio(), test_720p_dpi_ratio());
        std::uint64_t fseq = 0;

        TurboCastLambdaFrames frames([&](int n) { return make_water_bg_frame(n); });
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.vision = &vision;

        internal::SixPondTurboCastParams p{};
        p.ctx = &ctx;
        p.cfg = &cfg;
        p.ai = &ai;
        p.funnel = &funnel;
        p.flick_gains = &gains;
        p.frame_seq = &fseq;
        p.pond_id = "A2";
        p.target_xy = Point{700, 340};
        p.feet_pt = Point{640, 450};
        p.scene = SixPondFlickScene::Right0;
        p.max_judgements = 2;
        p.live_fish_detect_fn = [](const ImageView&) {
            FishShadow f{};
            f.cx = 700;
            f.cy = 340;
            f.score = 0.91;
            return std::vector<FishShadow>{f};
        };
        p.bobber_detect_fn = [&](const ImageView&, std::optional<Point>) {
            int moves = 0;
            for (const auto& ev : backend.events) {
                if (ev.op == "move") ++moves;
            }
            if (moves == 0) return make_turbo_bobber(BobberState::Miss, Point{820, 340});
            BobberHit hat_solid{};
            hat_solid.state = BobberState::Miss; // 模拟 bobber_vision:878 p_solid<0.50 降级
            hat_solid.center = Point{690, 341};  // d=10px 正中鱼心
            hat_solid.scale = 1.0;
            hat_solid.ring_cov = 0.65;
            hat_solid.ring_transitions = 4;
            hat_solid.ai_used = true;
            hat_solid.ai_label = ReticleClass::None;
            hat_solid.ai_confidence = 0.57;
            hat_solid.ai_probs = {0.57, 0.04, 0.38, 0.01};
            return hat_solid;
        };
        const AimCastOutcome res = internal::run_six_pond_turbo_cast_v4(p);
        EXPECT_TRUE(res.status == AimCastStatus::HitCast);
        EXPECT_TRUE(res.cast_released && res.hit_fish);
    }

    {
        // 2) j=2 大鱼 36/36 (d=36, dy_below=36) 放行，但 56/45 空水外圈仍严厉拦截
        auto run_j2_envelope_case = [](Point bob_pt) -> AimCastOutcome {
            FakeClock clock;
            TurboCastRecordingTouch backend;
            backend.clock = &clock;
            TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku), &clock);
            CoordMapper mapper(1280, 720);
            FakeHudProbe hud;
            VisionBundle vision;
            SixPondFishingConfig cfg = SixPondFishingConfig::from_json("{}");
            cfg.use_onnx = false;
            internal::SixPondAiModels ai{};
            FishingFunnel funnel;
            SixPondFlickGainStore gains;
            (void)gains.observe_x(SixPondFlickScene::Left, 1.40 * test_720p_dpi_ratio(), test_720p_dpi_ratio());
            std::uint64_t fseq = 0;
            TurboCastLambdaFrames frames([&](int n) { return make_water_bg_frame(n); });
            TaskContext ctx{};
            ctx.frames = &frames;
            ctx.touch = &touch;
            ctx.clock = &clock;
            ctx.mapper = &mapper;
            ctx.hud_probe = &hud;
            ctx.vision = &vision;
            internal::SixPondTurboCastParams p{};
            p.ctx = &ctx;
            p.cfg = &cfg;
            p.ai = &ai;
            p.funnel = &funnel;
            p.flick_gains = &gains;
            p.frame_seq = &fseq;
            p.pond_id = "A3";
            p.target_xy = Point{440, 260};
            p.feet_pt = Point{640, 450};
            p.scene = SixPondFlickScene::Left;
            p.max_judgements = 2;
            p.live_fish_detect_fn = [](const ImageView&) {
                FishShadow f{};
                f.cx = 440;
                f.cy = 260;
                f.score = 0.92;
                return std::vector<FishShadow>{f};
            };
            int last_moves = 0;
            int batches = 0;
            p.bobber_detect_fn = [&](const ImageView&, std::optional<Point>) {
                int cur_moves = 0;
                for (const auto& ev : backend.events) {
                    if (ev.op == "move") ++cur_moves;
                }
                if (cur_moves > last_moves) {
                    ++batches;
                    last_moves = cur_moves;
                }
                if (batches == 0) return make_turbo_bobber(BobberState::Miss, Point{520, 260});
                if (batches == 1) return make_turbo_bobber(BobberState::Miss, Point{490, 260});
                return make_turbo_bobber(BobberState::Hit, bob_pt, 0.92);
            };
            return internal::run_six_pond_turbo_cast_v4(p);
        };
        const AimCastOutcome arapaima_ok = run_j2_envelope_case(Point{440, 296}); // d=36, dy_below=36
        EXPECT_TRUE(arapaima_ok.status == AimCastStatus::HitCast && arapaima_ok.cast_released);
        const AimCastOutcome halo_rej = run_j2_envelope_case(Point{473, 305}); // d=55.8, dy_below=45
        EXPECT_TRUE(halo_rej.status == AimCastStatus::Cancelled && !halo_rej.cast_released);
    }

    {
        // 3) +37° build_six_pond_cancel_mask_small 绝不涂瞎右侧真实东南干走廊
        Image bias37_small(320, 180, PixelFormat::Gray8, 0u);
        for (int y = 30; y < 96; ++y) {
            for (int x = 60; x < 190; ++x) bias37_small.row(y)[x] = 255u; // +37° 右池水体
        }
        const Image cm37 = build_six_pond_cancel_mask_small(bias37_small.view(), 1, 37.0);
        EXPECT_TRUE(!cm37.empty());
        // 右侧真实干走廊 (x_small=240, y_small=70 -> 720p (960, 280)) 必须保持干地 (0u)，严禁被涂成 255u 假水体！
        EXPECT_TRUE(cm37.row(70)[240] == 0u);
    }

    // (f) R39 撞红回退至上次白实线位并放竿（模拟 R38 视频 02:00.500 & 03:54.000 B3@-37°：起手白实线 d=56px，j=1 往下拖红 -> 自动退回 cast_pt 复核放竿 HitCast）
    {
        FakeClock clock;
        TurboCastRecordingTouch backend;
        backend.clock = &clock;
        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku), &clock);
        CoordMapper mapper(1280, 720);
        const Point cast_pt = mapper.cast_stick_center();
        FakeHudProbe hud;
        VisionBundle vision;
        SixPondFishingConfig cfg = SixPondFishingConfig::from_json("{}");
        cfg.use_onnx = false;
        internal::SixPondAiModels ai{};
        FishingFunnel funnel;
        SixPondFlickGainStore gains;
        (void)gains.observe_x(SixPondFlickScene::Left37, 1.45 * test_720p_dpi_ratio(), test_720p_dpi_ratio());
        (void)gains.observe_y(SixPondFlickScene::Left37, 40.0, 0.92 * test_720p_dpi_ratio(), test_720p_dpi_ratio());
        std::uint64_t fseq = 0;

        auto last_stick_pt = [&]() -> Point {
            Point cur = cast_pt;
            for (const auto& ev : backend.events) {
                if (ev.op == "down" || ev.op == "move") {
                    cur = Point{ev.x, ev.y};
                }
            }
            return cur;
        };

        TurboCastLambdaFrames frames([&](int n) {
            Image img = make_water_bg_frame(n);
            const Point cur = last_stick_pt();
            // 只要摇杆向下拖离 cast_pt > 20px，即在摇杆处绘强红球（模拟南沿撞红）
            if (cur.y > cast_pt.y + 20) {
                draw_red_knob_circle(img, cur, 28);
            }
            return img;
        });
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.vision = &vision;

        internal::SixPondTurboCastParams p{};
        p.ctx = &ctx;
        p.cfg = &cfg;
        p.ai = &ai;
        p.funnel = &funnel;
        p.flick_gains = &gains;
        p.frame_seq = &fseq;
        p.pond_id = "B3";
        p.target_xy = Point{540, 270};
        p.feet_pt = Point{640, 450};
        p.scene = SixPondFlickScene::Left37;
        p.max_judgements = 2;
        p.live_fish_detect_fn = [](const ImageView&) {
            FishShadow f{};
            f.cx = 540;
            f.cy = 270;
            f.score = 0.88;
            return std::vector<FishShadow>{f};
        };
        p.bobber_detect_fn = [&](const ImageView&, std::optional<Point>) {
            const Point cur = last_stick_pt();
            if (cur.y > cast_pt.y + 20) {
                return make_turbo_bobber(BobberState::Red, Point{540, 276}, 0.95);
            }
            // 在起手原点 cast_pt 亮双实线白圈（距鱼 56px 在鱼正上方，dy_below=-56）
            return make_turbo_bobber(BobberState::Hit, Point{540, 214}, 0.94);
        };

        const AimCastOutcome res = internal::run_six_pond_turbo_cast_v4(p);
        EXPECT_TRUE(res.status == AimCastStatus::HitCast);
        EXPECT_TRUE(res.cast_released && res.hit_fish);
        // 确认确实发生过向下拉红、随后退回 cast_pt 并在原点抬手放竿
        bool moved_down = false;
        Point up_prev = cast_pt;
        for (const auto& ev : backend.events) {
            if (ev.op == "move") {
                if (ev.y > cast_pt.y + 20) moved_down = true;
                up_prev = Point{ev.x, ev.y};
            }
            if (ev.op == "up") break;
        }
        EXPECT_TRUE(moved_down);
        EXPECT_TRUE(std::abs(up_prev.x - cast_pt.x) <= 2 && std::abs(up_prev.y - cast_pt.y) <= 2);
    }

    // (g) R40 通用白水 55% 回拉：起手 p0 仅为 Miss 虚线（has_last_solid==false），j=1 拉进 B3@-37° 水泥壁变红 ->
    // 自动沿来路向 p0 回拉 55% 至贴壁安全白水带亮实线放竿 HitCast（终结 R39 B3 4/4 pullback_recov=0 跳鱼）
    {
        FakeClock clock;
        TurboCastRecordingTouch backend;
        backend.clock = &clock;
        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku), &clock);
        CoordMapper mapper(1280, 720);
        const Point cast_pt = mapper.cast_stick_center();
        FakeHudProbe hud;
        VisionBundle vision;
        SixPondFishingConfig cfg = SixPondFishingConfig::from_json("{}");
        cfg.use_onnx = false;
        internal::SixPondAiModels ai{};
        FishingFunnel funnel;
        SixPondFlickGainStore gains;
        (void)gains.observe_x(SixPondFlickScene::Left37, 1.45 * test_720p_dpi_ratio(), test_720p_dpi_ratio());
        (void)gains.observe_y(SixPondFlickScene::Left37, 40.0, 0.92 * test_720p_dpi_ratio(), test_720p_dpi_ratio());
        std::uint64_t fseq = 0;

        auto last_stick_pt = [&]() -> Point {
            Point cur = cast_pt;
            for (const auto& ev : backend.events) {
                if (ev.op == "down" || ev.op == "move") {
                    cur = Point{ev.x, ev.y};
                }
            }
            return cur;
        };

        TurboCastLambdaFrames frames([&](int n) {
            Image img = make_water_bg_frame(n);
            const Point cur = last_stick_pt();
            // 拖离 cast_pt > 45px 撞上西南红壁，回拉到 15..42px 的安全白水带脱红亮实线
            if (cur.y > cast_pt.y + 45) {
                draw_red_knob_circle(img, cur, 28);
            }
            return img;
        });
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.vision = &vision;

        internal::SixPondTurboCastParams p{};
        p.ctx = &ctx;
        p.cfg = &cfg;
        p.ai = &ai;
        p.funnel = &funnel;
        p.flick_gains = &gains;
        p.frame_seq = &fseq;
        p.pond_id = "B3";
        p.target_xy = Point{533, 272};
        p.feet_pt = Point{640, 450};
        p.scene = SixPondFlickScene::Left37;
        p.max_judgements = 2;
        p.live_fish_detect_fn = [](const ImageView&) {
            FishShadow f{};
            f.cx = 533;
            f.cy = 272;
            f.score = 0.89;
            return std::vector<FishShadow>{f};
        };
        p.bobber_detect_fn = [&](const ImageView&, std::optional<Point>) {
            const Point cur = last_stick_pt();
            const int dy = cur.y - cast_pt.y;
            if (dy <= 10) {
                // 起手 p0 在池中为虚线（Miss），has_last_solid 必为 false
                return make_turbo_bobber(BobberState::Miss, Point{555, 200}, 0.85);
            }
            if (dy > 45) {
                return make_turbo_bobber(BobberState::Red, Point{533, 276}, 0.95);
            }
            // 回拉 55% 后落入安全白水带亮实线
            return make_turbo_bobber(BobberState::Hit, Point{540, 248}, 0.93);
        };

        const AimCastOutcome res = internal::run_six_pond_turbo_cast_v4(p);
        EXPECT_TRUE(res.status == AimCastStatus::HitCast);
        EXPECT_TRUE(res.cast_released && res.hit_fish);
        bool hit_wall = false;
        Point up_prev = cast_pt;
        for (const auto& ev : backend.events) {
            if (ev.op == "move") {
                if (ev.y > cast_pt.y + 45) hit_wall = true;
                up_prev = Point{ev.x, ev.y};
            }
            if (ev.op == "up") break;
        }
        EXPECT_TRUE(hit_wall);
        EXPECT_TRUE(up_prev.y > cast_pt.y + 10 && up_prev.y <= cast_pt.y + 45);
    }

    // (h) R40 confirm_red 绝不拖回水面 origin_pt 湿抛：若确认帧瞬红且回拉后仍红，必须走 Dry-SDF 干撤（远离 cast_pt）
    {
        FakeClock clock;
        TurboCastRecordingTouch backend;
        backend.clock = &clock;
        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku), &clock);
        CoordMapper mapper(1280, 720);
        const Point cast_pt = mapper.cast_stick_center();
        FakeHudProbe hud;
        VisionBundle vision;
        SixPondFishingConfig cfg = SixPondFishingConfig::from_json("{}");
        cfg.use_onnx = false;
        internal::SixPondAiModels ai{};
        FishingFunnel funnel;
        SixPondFlickGainStore gains;
        (void)gains.observe_x(SixPondFlickScene::Left37, 1.45 * test_720p_dpi_ratio(), test_720p_dpi_ratio());
        (void)gains.observe_y(SixPondFlickScene::Left37, 40.0, 0.92 * test_720p_dpi_ratio(), test_720p_dpi_ratio());
        std::uint64_t fseq = 0;

        auto last_stick_pt = [&]() -> Point {
            Point cur = cast_pt;
            for (const auto& ev : backend.events) {
                if (ev.op == "down" || ev.op == "move") {
                    cur = Point{ev.x, ev.y};
                }
            }
            return cur;
        };

        TurboCastLambdaFrames frames([&](int n) {
            Image img = make_water_bg_frame(n);
            const Point cur = last_stick_pt();
            // 仅干地撤竿方向（拉向下方南岸 y >= cast_pt.y + 90）才绘红球确认干撤；水面 origin_pt 绝无红球
            if (cur.y >= cast_pt.y + 90) {
                draw_red_knob_circle(img, cur, 28);
            }
            return img;
        });
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.vision = &vision;

        internal::SixPondTurboCastParams p{};
        p.ctx = &ctx;
        p.cfg = &cfg;
        p.ai = &ai;
        p.funnel = &funnel;
        p.flick_gains = &gains;
        p.frame_seq = &fseq;
        p.pond_id = "B3";
        p.target_xy = Point{539, 271};
        p.feet_pt = Point{640, 450};
        p.scene = SixPondFlickScene::Left37;
        p.max_judgements = 2;
        p.live_fish_detect_fn = [](const ImageView&) {
            FishShadow f{};
            f.cx = 539;
            f.cy = 271;
            f.score = 0.89;
            return std::vector<FishShadow>{f};
        };
        int hit_seen = 0;
        p.bobber_detect_fn = [&](const ImageView&, std::optional<Point>) {
            const Point cur = last_stick_pt();
            if (cur.y <= cast_pt.y + 5) {
                return make_turbo_bobber(BobberState::Miss, Point{555, 200}, 0.85);
            }
            if (hit_seen < 2) {
                ++hit_seen;
                return make_turbo_bobber(BobberState::Hit, Point{539, 265}, 0.92);
            }
            // confirm_and_release 复核帧与回拉帧持续报红 -> 触发安全干撤
            return make_turbo_bobber(BobberState::Red, Point{539, 275}, 0.95);
        };

        const AimCastOutcome res = internal::run_six_pond_turbo_cast_v4(p);
        EXPECT_TRUE(res.status == AimCastStatus::CastRejected && !res.cast_released);
        Point up_prev = cast_pt;
        for (const auto& ev : backend.events) {
            if (ev.op == "move") up_prev = Point{ev.x, ev.y};
            if (ev.op == "up") break;
        }
        // 抬手时摇杆必在下方干撤区（y >= cast_pt.y + 90），严禁拖回水面 origin_pt (cast_pt)
        EXPECT_TRUE(up_prev.y >= cast_pt.y + 90);
    }

    // (i) R41 相机缓动平移 100% 免疫：j=1 甩杆令屏幕内静止鱼与浮漂共同漂移 (-30px -> -3px -> -3px) 时，
    // 相对水面向量 rel = fish - bobber 恒定不变，绝不伪造反向速度阻断 1 步居中快放（move_batches == 1）
    {
        FakeClock clock;
        TurboCastRecordingTouch backend;
        backend.clock = &clock;
        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku), &clock);
        CoordMapper mapper(1280, 720);
        FakeHudProbe hud;
        VisionBundle vision;
        SixPondFishingConfig cfg = SixPondFishingConfig::from_json("{}");
        cfg.use_onnx = false;
        internal::SixPondAiModels ai{};
        FishingFunnel funnel;
        SixPondFlickGainStore gains;
        (void)gains.observe_x(SixPondFlickScene::Right37, 1.40 * test_720p_dpi_ratio(), test_720p_dpi_ratio());
        std::uint64_t fseq = 0;

        TurboCastLambdaFrames frames([&](int n) { return make_water_bg_frame(n); });
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.vision = &vision;

        internal::SixPondTurboCastParams p{};
        p.ctx = &ctx;
        p.cfg = &cfg;
        p.ai = &ai;
        p.funnel = &funnel;
        p.flick_gains = &gains;
        p.frame_seq = &fseq;
        p.pond_id = "A2";
        p.target_xy = Point{620, 260};
        p.feet_pt = Point{640, 450};
        p.scene = SixPondFlickScene::Right37;
        p.max_judgements = 2;

        int last_moves = 0;
        int batches = 0;
        int settle_step = 0;
        auto cur_cam_shift = [&]() -> int {
            int cur_moves = 0;
            for (const auto& ev : backend.events) {
                if (ev.op == "move") ++cur_moves;
            }
            if (cur_moves > last_moves) {
                ++batches;
                last_moves = cur_moves;
            }
            // j=1 大步向右甩后相机左移 30px，且落稳期继续缓动每帧左移 3px（鱼与浮漂同移）
            return (batches == 0) ? 0 : (-30 - 3 * std::min(settle_step, 2));
        };
        p.bobber_detect_fn = [&](const ImageView&, std::optional<Point>) {
            const int cam = cur_cam_shift();
            if (batches == 0) return make_turbo_bobber(BobberState::Miss, Point{495, 260});
            const Point bp{616 + cam, 260}; // 始终距鱼仅 4px
            return make_turbo_bobber(BobberState::Hit, bp, 0.94);
        };
        p.live_fish_detect_fn = [&](const ImageView&) {
            const int cam = cur_cam_shift();
            if (batches >= 1) ++settle_step;
            FishShadow f{};
            f.cx = 620 + cam;
            f.cy = 260;
            f.score = 0.92;
            return std::vector<FishShadow>{f};
        };

        const AimCastOutcome res = internal::run_six_pond_turbo_cast_v4(p);
        EXPECT_TRUE(res.status == AimCastStatus::HitCast);
        EXPECT_TRUE(res.cast_released && res.hit_fish);
        EXPECT_TRUE(batches == 1);
    }

    // (j) R41 真实游动鱼正向预判：浮漂停稳后鱼连续两帧向右游 (+4px, +4px) -> 阻止 j=1 抢放并在 j=2 正向向右 (+x) 提前量追击
    {
        FakeClock clock;
        TurboCastRecordingTouch backend;
        backend.clock = &clock;
        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku), &clock);
        CoordMapper mapper(1280, 720);
        FakeHudProbe hud;
        VisionBundle vision;
        SixPondFishingConfig cfg = SixPondFishingConfig::from_json("{}");
        cfg.use_onnx = false;
        internal::SixPondAiModels ai{};
        FishingFunnel funnel;
        SixPondFlickGainStore gains;
        (void)gains.observe_x(SixPondFlickScene::Right0, 1.40 * test_720p_dpi_ratio(), test_720p_dpi_ratio());
        std::uint64_t fseq = 0;

        TurboCastLambdaFrames frames([&](int n) { return make_water_bg_frame(n); });
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.vision = &vision;

        internal::SixPondTurboCastParams p{};
        p.ctx = &ctx;
        p.cfg = &cfg;
        p.ai = &ai;
        p.funnel = &funnel;
        p.flick_gains = &gains;
        p.frame_seq = &fseq;
        p.pond_id = "A2";
        p.target_xy = Point{740, 260};
        p.feet_pt = Point{640, 450};
        p.scene = SixPondFlickScene::Right0;
        p.max_judgements = 2;

        int last_moves = 0;
        int batches = 0;
        int j1_fish_calls = 0;
        int j1_end_stick_x = 0;
        int j2_end_stick_x = 0;
        auto poll_batch = [&]() {
            int cur_moves = 0;
            int last_x = 0;
            for (const auto& ev : backend.events) {
                if (ev.op == "move") {
                    ++cur_moves;
                    last_x = ev.x;
                }
            }
            if (cur_moves > last_moves) {
                ++batches;
                last_moves = cur_moves;
                if (batches == 1) j1_end_stick_x = last_x;
                if (batches == 2) j2_end_stick_x = last_x;
            }
        };
        p.bobber_detect_fn = [&](const ImageView&, std::optional<Point>) {
            poll_batch();
            if (batches == 0) return make_turbo_bobber(BobberState::Miss, Point{660, 260});
            if (batches == 1) return make_turbo_bobber(BobberState::Hit, Point{738, 260}, 0.92);
            return make_turbo_bobber(BobberState::Hit, Point{760, 260}, 0.95);
        };
        p.live_fish_detect_fn = [&](const ImageView&) {
            poll_batch();
            FishShadow f{};
            if (batches == 0) {
                f.cx = 740;
            } else if (batches == 1) {
                ++j1_fish_calls;
                f.cx = 740 + 4 * std::min(j1_fish_calls - 1, 2); // 740 -> 744 -> 748（真实持续向右游动）
            } else {
                f.cx = 758;
            }
            f.cy = 260;
            f.score = 0.92;
            return std::vector<FishShadow>{f};
        };

        const AimCastOutcome res = internal::run_six_pond_turbo_cast_v4(p);
        EXPECT_TRUE(res.status == AimCastStatus::HitCast);
        EXPECT_TRUE(res.cast_released && res.hit_fish);
        EXPECT_TRUE(batches == 2);
        // j=2 必须正向继续向右 (+x) 追击提前量，严禁反向向左甩！
        EXPECT_TRUE(j2_end_stick_x > j1_end_stick_x + 8);
    }
}

} // namespace

int main() {
    test_default_config_and_parsing();
    test_directed_water_heading_all_weather_zero_color();
    test_pure_water_mask_topology_and_sdf();
    test_illumination_invariant_polar_zncc_adaptive_and_sprint();
    test_route_state_machine_and_efficiency_meter();
    test_stop_cancellation_and_aspect_guard();
    test_turbo_cast_v4_config_and_isolation();
    test_empty_hand_auto_equips_rod();
    test_fast_snow_reacquire_rotates_to_best_water_and_walks();
    test_six_pond_hud_mask_unblinds_transparent_quest_water();
    test_physical_state_machine_and_anti_stall();
    test_six_pond_flick_cast_v2_gain_and_step();
    test_closed_loop_pivot_planner_stage_a2();
    test_six_pond_aim_judgements_config_parsing();
    test_turbo_cast_v4_near_target_not_clamped_vs_real_edge_saturated();
    test_turbo_cast_v4_no_stale_knob_red_exempt();
    test_turbo_cast_v4_confirm_gain_offset_and_anti_poison();
    test_turbo_cast_v4_cancel_no_southwest_and_no_blind_north();
    test_turbo_cast_v4_real_two_frame_confirm();
    test_turbo_cast_v4_vreloc_guard_and_zero_step_hit();
    test_turbo_cast_v4_cross_divider_dragged_red_recheck_and_safe_cancel();
    test_turbo_cast_v4_r21_wet_guard_and_two_frame_red_cancel();
    test_turbo_cast_v4_r24_single_pool_b1_cancel_avoids_south_back_pond();
    test_turbo_cast_v4_r24_start_red_rescue_solid_exempt_vs_decay_drag();
    test_turbo_cast_v4_r25_phase0_jitter_window();
    test_phase1_dry_sdf_cancel_planner();
    test_phase1_unbiased_overshoot_gain_learning();
    test_phase1_water_sdf_physical_solid_release_gate();
    test_r31_dry_sdf_p0_anchor_and_four_tier_radius();
    test_r31_visual_closed_loop_shore_servo();
    test_r31_event_driven_frame_flip_and_pass1_drift_guard();

    if (g_failures > 0) {
        std::cerr << "[test_six_pond_fishing] FAILED (" << g_failures << " assertions)\n";
        return 1;
    }
    std::cout << "[test_six_pond_fishing] ALL PASSED\n";
    return 0;
}
