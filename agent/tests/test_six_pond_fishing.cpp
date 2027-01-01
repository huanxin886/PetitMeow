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
    EXPECT_TRUE(!store.observe_x(SixPondFlickScene::Left, 2.50)); // 超上限过滤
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

    // (c) 右池同池续钓 22° 内免冗余微转
    const auto skip_right = plan_six_pond_body_pivot(
        SixPondPondSideState::RightPool, "A2", 0.0, /*force_strong=*/false,
        /*station_pivoted=*/true, /*pool_changed=*/false, right_already_clear.angle_rad, 860.0,
        820.0, 280.0, 640.0, 450.0, right_box, /*divider_x_720=*/580.0);
    EXPECT_TRUE(!skip_right.should_pivot);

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

    if (g_failures > 0) {
        std::cerr << "[test_six_pond_fishing] FAILED (" << g_failures << " assertions)\n";
        return 1;
    }
    std::cout << "[test_six_pond_fishing] ALL PASSED\n";
    return 0;
}
