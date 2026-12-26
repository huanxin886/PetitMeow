#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <numbers>
#include <string>
#include <thread>
#include <vector>

#include "petit/common/runtime/log.hpp"
#include "petit/common/runtime/task_profile.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/fishing_tuning_profile.hpp"
#include "petit/food_vision.hpp"
#include "petit/image.hpp"
#include "petit/line_route.hpp"
#include "petit/pond.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/water_vision.hpp"
#include "test_framework.hpp"

namespace {
namespace fs = std::filesystem;

bool near_eq(double a, double b, double eps = 1e-9) {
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
        dir = fs::temp_directory_path() / ("petit_pond_commit_a_" + tag);
        std::error_code ec;
        fs::remove_all(dir, ec);
        fs::create_directories(dir, ec);
    }
    ~ScopedTempDir() {
        std::error_code ec;
        fs::remove_all(dir, ec);
    }
};

// 数学精确参考实现（与 image_ops.cpp 原始逐像素公式完全一致，用于校验 LUT 误差 <= 1e-9）。
void reference_bgr_to_lab(std::uint8_t b, std::uint8_t g, std::uint8_t r,
                          double& out_l, double& out_a, double& out_b) {
    auto srgb_to_lin = [](double c) {
        return (c <= 0.04045) ? (c / 12.92) : std::pow((c + 0.055) / 1.055, 2.4);
    };
    auto lab_f = [](double t) {
        constexpr double kDelta = 6.0 / 29.0;
        constexpr double kDelta3 = kDelta * kDelta * kDelta;
        return (t > kDelta3) ? std::cbrt(t) : (t / (3.0 * kDelta * kDelta) + 4.0 / 29.0);
    };
    const double rl = srgb_to_lin(static_cast<double>(r) / 255.0);
    const double gl = srgb_to_lin(static_cast<double>(g) / 255.0);
    const double bl = srgb_to_lin(static_cast<double>(b) / 255.0);
    const double x = (0.412453 * rl + 0.357580 * gl + 0.180423 * bl) / 0.950456;
    const double y = (0.212671 * rl + 0.715160 * gl + 0.072169 * bl);
    const double z = (0.019334 * rl + 0.119193 * gl + 0.950227 * bl) / 1.088754;
    const double fx = lab_f(x);
    const double fy = lab_f(y);
    const double fz = lab_f(z);
    out_l = 116.0 * fy - 16.0;
    out_a = 500.0 * (fx - fy);
    out_b = 200.0 * (fy - fz);
}

void draw_close_x_badge(petit::Image& img, int cx, int cy) {
    for (int y = cy - 20; y <= cy + 20; ++y) {
        for (int x = cx - 20; x <= cx + 20; ++x) {
            if (x < 0 || x >= img.width() || y < 0 || y >= img.height()) continue;
            const double d = std::hypot(static_cast<double>(x - cx), static_cast<double>(y - cy));
            if (d <= 19.0) {
                img.set_bgr(x, y, 65, 50, 40);
            }
        }
    }
    for (int k = -8; k <= 8; ++k) {
        for (int t = -2; t <= 2; ++t) {
            img.set_bgr(cx + k + t, cy + k, 240, 242, 245);
            img.set_bgr(cx + k + t, cy - k, 240, 242, 245);
        }
    }
}

void draw_red_ring(petit::Image& img, int cx, int cy, double rx, double ry) {
    for (int y = cy - static_cast<int>(ry) - 6; y <= cy + static_cast<int>(ry) + 6; ++y) {
        if (y < 0 || y >= img.height()) continue;
        for (int x = cx - static_cast<int>(rx) - 6; x <= cx + static_cast<int>(rx) + 6; ++x) {
            if (x < 0 || x >= img.width()) continue;
            const double nx = static_cast<double>(x - cx) / rx;
            const double ny = static_cast<double>(y - cy) / ry;
            const double r = std::hypot(nx, ny);
            if (r >= 0.80 && r <= 1.05) {
                img.set_bgr(x, y, 20, 24, 240);
            }
        }
    }
}

} // namespace

PETIT_TEST(PondHotTuning44DefaultsMatchRepoProfileExactly) {
    using namespace petit;

    const fs::path res_dir(PETIT_REPO_RESOURCE_DIR);
    ResourceResolver rr(res_dir, fs::path{});
    const auto prof = load_fishing_tuning_profile(&rr);
    EXPECT_TRUE(prof != nullptr);
    EXPECT_TRUE(prof->has_data);
    EXPECT_TRUE(!prof->pond_parse_report.has_clamps());

    const PondHotTuningProfile& h = prof->pond_hot_tuning;
    const PondHotTuningProfile d{};

    // 组 1：进瞄首帧、镜头平移重标定与护栏（9 项）
    EXPECT_TRUE(near_eq(h.first_snap_pred_max_720, 120.0) && near_eq(d.first_snap_pred_max_720, 120.0));
    EXPECT_TRUE(near_eq(h.camera_shift_pred_max_720, 260.0) && near_eq(d.camera_shift_pred_max_720, 260.0));
    EXPECT_TRUE(near_eq(h.camera_shift_bob_max_720, 340.0) && near_eq(d.camera_shift_bob_max_720, 340.0));
    EXPECT_TRUE(near_eq(h.first_snap_retry_window_s, 0.55) && near_eq(d.first_snap_retry_window_s, 0.55));
    EXPECT_TRUE(near_eq(h.dragged_red_pullback_wait_ms, 75.0) && near_eq(d.dragged_red_pullback_wait_ms, 75.0));
    EXPECT_TRUE(near_eq(h.bobber_jump_filter_px_720, 300.0) && near_eq(d.bobber_jump_filter_px_720, 300.0));
    EXPECT_TRUE(near_eq(h.near_clamp_soft_retry_dist_720, 0.0) && near_eq(d.near_clamp_soft_retry_dist_720, 0.0));
    EXPECT_TRUE(near_eq(h.cast_hold_before_drag_s, 0.22) && near_eq(d.cast_hold_before_drag_s, 0.22));
    EXPECT_TRUE(near_eq(h.first_jump_glide_guard_s, 0.50) && near_eq(d.first_jump_glide_guard_s, 0.50));
    EXPECT_TRUE(near_eq(h.first_jump_frac_override, 0.0) && near_eq(d.first_jump_frac_override, 0.0));
    EXPECT_TRUE(near_eq(h.v040_inflight_fresh_s, 0.0) && near_eq(d.v040_inflight_fresh_s, 0.0));
    EXPECT_TRUE(near_eq(h.max_stick_radius_720, 420.0) && near_eq(d.max_stick_radius_720, 420.0));
    EXPECT_TRUE(near_eq(h.min_drag_x_720, 500.0) && near_eq(d.min_drag_x_720, 500.0));
    EXPECT_TRUE(near_eq(h.min_drag_y_720, 100.0) && near_eq(d.min_drag_y_720, 100.0));

    // 组 2：实线收心微调与松手距离门控（10 项）
    EXPECT_TRUE(near_eq(h.solid_zero_nudge_max_dist_720, 46.0) && near_eq(d.solid_zero_nudge_max_dist_720, 46.0));
    EXPECT_TRUE(near_eq(h.solid_zero_nudge_low_conf_dist_720, 32.0) &&
                near_eq(d.solid_zero_nudge_low_conf_dist_720, 32.0));
    EXPECT_TRUE(near_eq(h.solid_zero_nudge_max_dy_720, 24.0) && near_eq(d.solid_zero_nudge_max_dy_720, 24.0));
    EXPECT_TRUE(near_eq(h.solid_one_nudge_max_dist_720, 58.0) && near_eq(d.solid_one_nudge_max_dist_720, 58.0));
    EXPECT_TRUE(near_eq(h.solid_wide_max_dist_720, 62.0) && near_eq(d.solid_wide_max_dist_720, 62.0));
    EXPECT_TRUE(near_eq(h.solid_edge_saturated_max_dist_720, 62.0) &&
                near_eq(d.solid_edge_saturated_max_dist_720, 62.0));
    EXPECT_TRUE(near_eq(h.solid_inner_edge_max_dist_720, 98.0) && near_eq(d.solid_inner_edge_max_dist_720, 98.0));
    EXPECT_TRUE(near_eq(h.solid_dead_center_min_conf, 0.50) && near_eq(d.solid_dead_center_min_conf, 0.50));
    EXPECT_TRUE(near_eq(h.solid_confirm_sleep_ms, 34.0) && near_eq(d.solid_confirm_sleep_ms, 34.0));
    EXPECT_EQ(h.allow_outer_solid_frame1_seed, true);
    EXPECT_EQ(d.allow_outer_solid_frame1_seed, true);
    EXPECT_EQ(h.verify_max_passes, 5);
    EXPECT_EQ(d.verify_max_passes, 5);

    // 组 3：白线单岸可达包络、预转向物理模型与拐角脱困（21 项）
    EXPECT_TRUE(near_eq(h.side_level_max_dx_wl_720, 430.0) && near_eq(d.side_level_max_dx_wl_720, 430.0));
    EXPECT_TRUE(near_eq(h.upper_bank_min_cy_720, 175.0) && near_eq(d.upper_bank_min_cy_720, 175.0));
    EXPECT_TRUE(near_eq(h.upper_bank_same_side_max_dist_720, 420.0) &&
                near_eq(d.upper_bank_same_side_max_dist_720, 420.0));
    EXPECT_TRUE(near_eq(h.upper_bank_default_max_dist_720, 380.0) &&
                near_eq(d.upper_bank_default_max_dist_720, 380.0));
    EXPECT_TRUE(near_eq(h.lower_bank_max_cy_720, 630.0) && near_eq(d.lower_bank_max_cy_720, 630.0));
    EXPECT_TRUE(near_eq(h.corner_wrong_side_block_heading_deg, 50.0) &&
                near_eq(d.corner_wrong_side_block_heading_deg, 50.0));
    EXPECT_TRUE(near_eq(h.opposite_side_max_dx_720, 55.0) && near_eq(d.opposite_side_max_dx_720, 55.0));
    EXPECT_TRUE(near_eq(h.pre_cast_turn_min_mag, 0.54) && near_eq(d.pre_cast_turn_min_mag, 0.54));
    EXPECT_TRUE(near_eq(h.pre_cast_turn_large_dur_s, 0.160) && near_eq(d.pre_cast_turn_large_dur_s, 0.160));
    EXPECT_TRUE(near_eq(h.pre_cast_turn_settle_s, 0.025) && near_eq(d.pre_cast_turn_settle_s, 0.025));
    EXPECT_TRUE(near_eq(h.pre_cast_turn_skip_deg, 20.0) && near_eq(d.pre_cast_turn_skip_deg, 20.0));
    EXPECT_TRUE(near_eq(h.shore_approach_trigger_px_720, 115.0) && near_eq(d.shore_approach_trigger_px_720, 115.0));
    EXPECT_TRUE(near_eq(h.sector_clamp_realign_min_deg, 22.0) && near_eq(d.sector_clamp_realign_min_deg, 22.0));
    EXPECT_TRUE(near_eq(h.inner_blind_zone_max_dist_720, 168.0) && near_eq(d.inner_blind_zone_max_dist_720, 168.0));
    EXPECT_EQ(h.enable_sector_clamp_realign, true);
    EXPECT_EQ(d.enable_sector_clamp_realign, true);
    EXPECT_EQ(h.corner_bounce_forward_steps, 3);
    EXPECT_EQ(d.corner_bounce_forward_steps, 3);
    EXPECT_TRUE(near_eq(h.corner_bounce_cooldown_s, 2.0) && near_eq(d.corner_bounce_cooldown_s, 2.0));
    EXPECT_TRUE(near_eq(h.corner_bounce_escape_step_s, 0.32) && near_eq(d.corner_bounce_escape_step_s, 0.32));
    EXPECT_EQ(h.corner_turn_post_steps, 2);
    EXPECT_EQ(d.corner_turn_post_steps, 2);
    EXPECT_TRUE(near_eq(h.corner_turn_cooldown_s, 0.65) && near_eq(d.corner_turn_cooldown_s, 0.65));
    EXPECT_TRUE(near_eq(h.corner_defer_max_heading_err_deg, 55.0) &&
                near_eq(d.corner_defer_max_heading_err_deg, 55.0));
    EXPECT_EQ(h.clamp_turn_strict_water_side, false);
    EXPECT_EQ(d.clamp_turn_strict_water_side, false);
    EXPECT_EQ(h.nn_white_line_fast_path, false);
    EXPECT_EQ(d.nn_white_line_fast_path, false);

    // 组 4：收线确认窗与普通鱼连点拍频（4 项；30 FPS 安全默认 40ms）
    EXPECT_TRUE(near_eq(h.reel_confirm_min_s, 0.09) && near_eq(d.reel_confirm_min_s, 0.09));
    EXPECT_TRUE(near_eq(h.reel_confirm_fallback_s, 0.13) && near_eq(d.reel_confirm_fallback_s, 0.13));
    EXPECT_TRUE(near_eq(h.reel_pulse_hold_ms, 40.0) && near_eq(d.reel_pulse_hold_ms, 40.0));
    EXPECT_TRUE(near_eq(h.reel_pulse_gap_ms, 24.0) && near_eq(d.reel_pulse_gap_ms, 24.0));

    // PondTuningConfig 新增与更新的最优默认值同步核对
    EXPECT_TRUE(near_eq(prof->pond_tuning.wl_min_fish_cy_720, 220.0));
    EXPECT_TRUE(near_eq(prof->pond_tuning.wl_max_fish_cy_720, 545.0));
    EXPECT_TRUE(near_eq(prof->pond_tuning.wl_max_fish_dist_720, 425.0));
    EXPECT_TRUE(near_eq(prof->pond_tuning.cruise_step_s, 0.16));
    EXPECT_TRUE(near_eq(prof->pond_tuning.post_reel_wait_s, 0.15));
    EXPECT_TRUE(near_eq(prof->pond_tuning.wl_knock_silence_s, 6.8));
}

PETIT_TEST(PondHotTuningOverrideClampReportAndTlsScope) {
    using namespace petit;
    using namespace petit::common;

    // 1. 捕获全局 Logger 警告，验证越界字段产出结构化告警，且被嵌套节合法覆写的同名字段自动去重。
    std::mutex log_mu;
    std::vector<std::string> warn_logs;
    Logger::instance().set_sink([&](LogLevel lvl, std::string_view tag, std::string_view msg, bool) {
        if (lvl == LogLevel::Warn && tag == "pond_tuning") {
            std::lock_guard<std::mutex> lk(log_mu);
            warn_logs.emplace_back(msg);
        }
    });

    const TaskProfile prof = TaskProfile::from_json_layers({
        R"({
            "schema_version": 1,
            "pond_tuning": {
                "wl_max_fish_cy_720": 999.0,
                "confirm_settle_still_s": 0.02
            },
            "pond_hot_tuning": {
                "opposite_side_max_dx_720": 5.0,
                "first_jump_glide_guard_s": 2.5,
                "verify_max_passes": 1e20,
                "nn_white_line_fast_path": true
            },
            "aim_tuning": {
                "first_jump_glide_guard_s": 0.50
            },
            "reel_tuning": {
                "reel_pulse_hold_ms": 48.0
            }
        })"
    });
    const FishingTuningProfile parsed = FishingTuningProfile::from_task_profile(prof);
    Logger::instance().clear_sink();

    EXPECT_TRUE(near_eq(parsed.pond_tuning.wl_max_fish_cy_720, 680.0));
    EXPECT_TRUE(near_eq(parsed.pond_hot_tuning.opposite_side_max_dx_720, 10.0));
    EXPECT_TRUE(near_eq(parsed.pond_hot_tuning.first_jump_glide_guard_s, 0.50));
    EXPECT_EQ(parsed.pond_hot_tuning.verify_max_passes, 10);
    EXPECT_TRUE(parsed.pond_hot_tuning.nn_white_line_fast_path);
    EXPECT_TRUE(near_eq(parsed.pond_hot_tuning.reel_pulse_hold_ms, 48.0));

    // first_jump_glide_guard_s 已被 aim_tuning 覆盖为合法值，不应残留钳制告警；剩余 3 项必须上榜。
    EXPECT_TRUE(parsed.pond_parse_report.has_clamps());
    EXPECT_EQ(parsed.pond_parse_report.clamped.size(), std::size_t{3});
    const std::string warn_text = parsed.pond_parse_report.format_clamp_warnings();
    EXPECT_TRUE(warn_text.find("wl_max_fish_cy_720") != std::string::npos);
    EXPECT_TRUE(warn_text.find("opposite_side_max_dx_720") != std::string::npos);
    EXPECT_TRUE(warn_text.find("verify_max_passes") != std::string::npos);
    EXPECT_TRUE(warn_text.find("first_jump_glide_guard_s") == std::string::npos);
    EXPECT_TRUE(warn_text.find("confirm_settle_still_s") == std::string::npos);
    EXPECT_TRUE(!warn_logs.empty());
    EXPECT_TRUE(warn_logs.front().find("opposite_side_max_dx_720") != std::string::npos);

    // 2. PondFishingConfig::from_json 解析 nn_white_line_fast_path 与 wl_max_fish_cy_720（含非法类型拦截），
    //    且验证 reel_pulse_hold_ms 低于 30 FPS 安全底线（28ms）时被强制钳制至 36ms 并上报告警。
    const FishingTuningProfile clamp_30fps = FishingTuningProfile::from_task_profile(
        TaskProfile::from_json_layers({R"({"schema_version":1,"reel_tuning":{"reel_pulse_hold_ms":28.0}})"}));
    EXPECT_TRUE(near_eq(clamp_30fps.pond_hot_tuning.reel_pulse_hold_ms, 36.0));
    EXPECT_TRUE(clamp_30fps.pond_parse_report.has_clamps());
    EXPECT_TRUE(clamp_30fps.pond_parse_report.format_clamp_warnings().find("reel_pulse_hold_ms") != std::string::npos);
    const auto cfg_ok = PondFishingConfig::from_json(
        R"({"nn_white_line_fast_path":true,"wl_max_fish_cy_720":560.0})");
    EXPECT_TRUE(cfg_ok.error.empty());
    EXPECT_TRUE(cfg_ok.nn_white_line_fast_path);
    EXPECT_TRUE(near_eq(cfg_ok.tuning.wl_max_fish_cy_720, 560.0));

    const auto cfg_nested = PondFishingConfig::from_json(
        R"({"gate_tuning":{"nn_white_line_fast_path":true}})");
    EXPECT_TRUE(cfg_nested.error.empty());
    EXPECT_TRUE(cfg_nested.nn_white_line_fast_path);

    const auto cfg_bad = PondFishingConfig::from_json(R"({"nn_white_line_fast_path":"fast"})");
    EXPECT_EQ(cfg_bad.error, std::string("invalid_nn_white_line_fast_path"));

    // 3. 热更层覆写 + ScopedPondHotTuningForTest TLS 作用域绑定/刷新/退出还原。
    ScopedTempDir tmp("hot_tls");
    const fs::path pi_root = tmp.dir / "pi";
    const fs::path base_file = pi_root / "resource/data/task_profiles/fishing.json";
    const fs::path hotfix_file = pi_root / "hotfix/resource/data/task_profiles/fishing.json";
    write_text_file(pi_root / "interface.json", R"({"interface_version":2})");
    write_text_file(base_file, R"({"schema_version":1,"pond_hot_tuning":{"solid_zero_nudge_max_dist_720":46.0}})");
    write_text_file(hotfix_file, R"({"pond_hot_tuning":{"solid_zero_nudge_max_dist_720":58.0}})");
    const ResourceResolver rr = ResourceResolver::from_pi_resource_json(pi_root, R"({"path":["./resource"]})");

    EXPECT_TRUE(!has_active_pond_hot_tuning());
    EXPECT_TRUE(near_eq(active_pond_hot_tuning().solid_zero_nudge_max_dist_720, 46.0));
    {
        ScopedPondHotTuningForTest scope(&rr);
        EXPECT_TRUE(has_active_pond_hot_tuning());
        EXPECT_TRUE(near_eq(active_pond_hot_tuning().solid_zero_nudge_max_dist_720, 58.0));

        PondHotTuningProfile inner_custom{};
        inner_custom.solid_zero_nudge_max_dist_720 = 61.0;
        {
            ScopedPondHotTuningForTest inner(&inner_custom);
            EXPECT_TRUE(near_eq(active_pond_hot_tuning().solid_zero_nudge_max_dist_720, 61.0));
            EXPECT_TRUE(!scope.refresh(&rr));
        }
        EXPECT_TRUE(near_eq(active_pond_hot_tuning().solid_zero_nudge_max_dist_720, 58.0));

        write_text_file(hotfix_file, R"({"pond_hot_tuning":{"solid_zero_nudge_max_dist_720":51.0},"_rev":"v2_pad"})");
        EXPECT_TRUE(scope.refresh(&rr));
        EXPECT_TRUE(near_eq(active_pond_hot_tuning().solid_zero_nudge_max_dist_720, 51.0));
    }
    EXPECT_TRUE(!has_active_pond_hot_tuning());
    EXPECT_TRUE(near_eq(active_pond_hot_tuning().solid_zero_nudge_max_dist_720, 46.0));
}

PETIT_TEST(BgrToLabPixelLutMatchesExactMathWithin1e9) {
    using namespace petit;

    // 覆盖全部 256 个灰度阶（单通道 0..255 全部查表项）与多组跨通道组合，误差严格 <= 1e-9。
    for (int i = 0; i < 256; ++i) {
        const auto v = static_cast<std::uint8_t>(i);
        double l1 = 0.0, a1 = 0.0, b1 = 0.0;
        double l2 = 0.0, a2 = 0.0, b2 = 0.0;
        bgr_to_lab_pixel(v, v, v, l1, a1, b1);
        reference_bgr_to_lab(v, v, v, l2, a2, b2);
        EXPECT_TRUE(near_eq(l1, l2, 1e-9));
        EXPECT_TRUE(near_eq(a1, a2, 1e-9));
        EXPECT_TRUE(near_eq(b1, b2, 1e-9));
    }
    for (int r = 0; r < 256; r += 17) {
        for (int g = 0; g < 256; g += 19) {
            for (int b = 0; b < 256; b += 23) {
                double l1 = 0.0, a1 = 0.0, b1 = 0.0;
                double l2 = 0.0, a2 = 0.0, b2 = 0.0;
                bgr_to_lab_pixel(static_cast<std::uint8_t>(b),
                                 static_cast<std::uint8_t>(g),
                                 static_cast<std::uint8_t>(r),
                                 l1, a1, b1);
                reference_bgr_to_lab(static_cast<std::uint8_t>(b),
                                     static_cast<std::uint8_t>(g),
                                     static_cast<std::uint8_t>(r),
                                     l2, a2, b2);
                EXPECT_TRUE(near_eq(l1, l2, 1e-9));
                EXPECT_TRUE(near_eq(a1, a2, 1e-9));
                EXPECT_TRUE(near_eq(b1, b2, 1e-9));
            }
        }
    }
}

PETIT_TEST(PondCircularJoystickHudMaskRodShieldAndFriendCloseRoi) {
    using namespace petit;

    // 1. 1280x720 无 mapper 回退：摇杆圆心 (266,523) 半径 112 内屏蔽，圆外左下水域放行。
    const Image m_nomap = build_pond_hud_valid_mask_small(1280, 720, nullptr);
    EXPECT_EQ(m_nomap.row(523)[266], std::uint8_t{0});
    EXPECT_EQ(m_nomap.row(415)[266], std::uint8_t{0});
    EXPECT_EQ(m_nomap.row(523)[160], std::uint8_t{0});
    EXPECT_EQ(m_nomap.row(520)[100], std::uint8_t{255});
    EXPECT_EQ(m_nomap.row(430)[385], std::uint8_t{255});
    EXPECT_EQ(m_nomap.row(680)[40], std::uint8_t{255});
    EXPECT_EQ(m_nomap.row(405)[266], std::uint8_t{255});
    // 顶栏、左上小地图与右侧按钮区保持屏蔽。
    EXPECT_EQ(m_nomap.row(50)[640], std::uint8_t{0});
    EXPECT_EQ(m_nomap.row(150)[100], std::uint8_t{0});
    EXPECT_EQ(m_nomap.row(600)[1100], std::uint8_t{0});
    EXPECT_EQ(m_nomap.row(480)[1100], std::uint8_t{0});

    // 通用矩形 HUD 掩膜保持不动，兼容海钓与既有逻辑。
    const Image legacy = build_hud_valid_mask_small(1280, 720, false, nullptr);
    EXPECT_EQ(legacy.row(520)[100], std::uint8_t{0});
    EXPECT_EQ(legacy.row(430)[385], std::uint8_t{0});

    // 2. 320x180 与 20:9 挖孔屏 safe_rect 映射校验。
    const CoordMapper m16x9(1280, 720);
    const Image m_small = build_pond_hud_valid_mask_small(320, 180, &m16x9);
    EXPECT_EQ(m_small.row(130)[66], std::uint8_t{0});
    EXPECT_EQ(m_small.row(130)[25], std::uint8_t{255});

    const CoordMapper m20x9(2780, 1264, {120, 20, 40, 24});
    const Rect safe = m20x9.safe_rect();
    const double s = m20x9.scale();
    const Image m_wide = build_pond_hud_valid_mask_small(2780, 1264, &m20x9);
    const int joy_cx = static_cast<int>(std::lround(safe.x + 266.0 * s));
    const int joy_cy = static_cast<int>(std::lround(safe.bottom() - 197.0 * s));
    const int free_left_x = static_cast<int>(std::lround(safe.x + 100.0 * s));
    const int free_ur_x = static_cast<int>(std::lround(safe.x + 385.0 * s));
    const int free_ur_y = static_cast<int>(std::lround(safe.bottom() - 290.0 * s));
    EXPECT_EQ(m_wide.row(joy_cy)[joy_cx], std::uint8_t{0});
    EXPECT_EQ(m_wide.row(joy_cy)[free_left_x], std::uint8_t{255});
    EXPECT_EQ(m_wide.row(free_ur_y)[free_ur_x], std::uint8_t{255});

    // 3. filter_onnx_fish_boxes 透传 pond_circular_joystick：放行圆外左下鱼影，仍拦截圆心误检。
    Image frame(1280, 720, PixelFormat::BGR24, 0);
    frame.fill_bgr(140, 130, 50);
    Image water(320, 180, 1, 0);
    for (int y = 50; y < 175; ++y) {
        std::fill_n(water.row(y), 140, std::uint8_t{255});
    }
    const std::vector<FishDetBox> boxes = {
        {82.0, 504.0, 118.0, 536.0, 0.85, 0, false},
        {248.0, 507.0, 284.0, 539.0, 0.85, 0, false},
    };
    EXPECT_TRUE(filter_onnx_fish_boxes(
                    frame.view(), m16x9, boxes, water.view(), {}, std::nullopt, "all",
                    55.0, 720.0, 28.0, false, false, 410.0, {}, false)
                    .empty());
    const auto kept = filter_onnx_fish_boxes(
        frame.view(), m16x9, boxes, water.view(), {}, std::nullopt, "all",
        55.0, 720.0, 28.0, false, false, 410.0, {}, true);
    EXPECT_EQ(kept.size(), std::size_t{1});
    EXPECT_TRUE(std::abs(kept.front().cx - 100) <= 2 && std::abs(kept.front().cy - 520) <= 2);

    // 4. detect_red_land_ring 屏蔽右侧中下鱼竿图标带 (1160, 416)，不误判为陆地红圈；画在安全主区则可检出。
    Image rod_icon_frame(1280, 720, PixelFormat::BGR24, 0);
    rod_icon_frame.fill_bgr(60, 140, 60);
    draw_red_ring(rod_icon_frame, 1160, 416, 44.0, 34.0);
    EXPECT_TRUE(!BobberDetector::detect_red_land_ring(rod_icon_frame.view(), m16x9, nullptr).has_value());

    Image valid_red_frame(1280, 720, PixelFormat::BGR24, 0);
    valid_red_frame.fill_bgr(60, 140, 60);
    draw_red_ring(valid_red_frame, 640, 320, 44.0, 34.0);
    const auto red_hit = BobberDetector::detect_red_land_ring(valid_red_frame.view(), m16x9, nullptr);
    EXPECT_TRUE(red_hit.has_value());
    if (red_hit.has_value()) {
        EXPECT_TRUE(std::abs(red_hit->center.x - 640) <= 8 && std::abs(red_hit->center.y - 320) <= 8);
    }

    // 5. 好友互动总结关闭按钮 160x145 放宽 ROI 同时覆盖 PC (1062,123) 与移动端 16:9 (1125,86)。
    for (const Point target : {Point{1062, 123}, Point{1125, 86}}) {
        Image modal(1280, 720, PixelFormat::BGR24, 0);
        modal.fill_bgr(45, 55, 65);
        draw_close_x_badge(modal, target.x, target.y);
        const auto pt = locate_friend_summary_close_button(modal.view(), m16x9);
        EXPECT_TRUE(pt.has_value());
        if (pt.has_value()) {
            EXPECT_TRUE(std::abs(pt->x - target.x) <= 4);
            EXPECT_TRUE(std::abs(pt->y - target.y) <= 4);
        }
    }
}

PETIT_TEST(ObserveRoutePreFusedWhiteLineSkipsDuplicateFusion) {
    using namespace petit;

    const CoordMapper map(1280, 720);
    const Point feet = route_feet(map);
    constexpr double kUp = -std::numbers::pi / 2.0;

    // 构造无高反差白线的暗草帧 + 半分辨率预融合白线掩膜 + 覆盖同区域的水域掩膜：
    // - pre_fused_white_line=false 必经 fuse_all_day_white_line_mask（水上擦除清空）-> Lost；
    // - pre_fused_white_line=true 跳过重复融合，直接 align_binary_mask_nearest 复用预融合掩膜 -> Follow。
    Image dark_frame(1280, 720, PixelFormat::BGR24, 0);
    dark_frame.fill_bgr(48, 92, 52);

    Image pre_fused_half(640, 360, PixelFormat::Gray8, 0);
    const int hx = feet.x / 2;
    for (int y = 40; y < 330; ++y) {
        std::fill_n(pre_fused_half.row(y) + (hx - 3), 6, std::uint8_t{255});
    }

    Image water_overlap(320, 180, PixelFormat::Gray8, 255);

    const auto obs_fused = observe_route(
        dark_frame.view(), map, kUp, "white_line", {}, 720, 420, 960,
        /*wood_stations=*/false, /*returning=*/false,
        pre_fused_half.view(), water_overlap.view(), {},
        /*prefer_neural_white_line=*/true, /*pre_fused_white_line=*/false);
    EXPECT_EQ(obs_fused.status, RouteStatus::Lost);

    const auto obs_prefused = observe_route(
        dark_frame.view(), map, kUp, "white_line", {}, 720, 420, 960,
        /*wood_stations=*/false, /*returning=*/false,
        pre_fused_half.view(), water_overlap.view(), {},
        /*prefer_neural_white_line=*/true, /*pre_fused_white_line=*/true);
    EXPECT_EQ(obs_prefused.status, RouteStatus::Follow);
    EXPECT_NEAR(obs_prefused.angle, kUp, 0.15);
}

int main() {
    int passed = 0;
    int failed = 0;
    for (const auto& tc : petit::test::registry()) {
        try {
            tc.fn();
            ++passed;
        } catch (const std::exception& ex) {
            ++failed;
            std::cerr << "[FAIL] " << tc.name << ": " << ex.what() << "\n";
        }
    }
    std::cout << "[test_pond_commit_a_foundation] passed=" << passed << " failed=" << failed << "\n";
    return failed == 0 ? 0 : 1;
}
