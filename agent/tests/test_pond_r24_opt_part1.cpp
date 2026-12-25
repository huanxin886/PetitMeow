#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <numbers>
#include <string>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/fishing_tuning_profile.hpp"
#include "petit/image.hpp"
#include "petit/json_lite.hpp"
#include "petit/pond.hpp"
#include "petit/water_vision.hpp"
#include "tasks/fishing/pond_cast_audit.hpp"
#include "tasks/fishing/pond_patrol_guard.hpp"

using namespace petit;

namespace {

int g_failed = 0;

void check(bool cond, const char* msg) {
    if (!cond) {
        std::cerr << "[FAIL] " << msg << "\n";
        ++g_failed;
    }
}

void test_r24_walk2_circular_joystick_hud_mask() {
    // 1. 1280x720 无 mapper 回退：摇杆圆心 (266,523) 半径 112 屏蔽，圆外左下水域（原 390x315 矩形盲区）必须放行。
    const Image m_nomap = build_pond_hud_valid_mask_small(1280, 720, nullptr);
    check(m_nomap.row(523)[266] == 0, "joystick center (266,523) must be masked");
    check(m_nomap.row(415)[266] == 0, "inside joystick circle (266,415) must be masked");
    check(m_nomap.row(523)[160] == 0, "inside joystick circle (160,523) must be masked");
    check(m_nomap.row(520)[100] == 255, "left of joystick (100,520) must be valid in pond mask");
    check(m_nomap.row(430)[385] == 255, "upper-right outside joystick (385,430) must be valid in pond mask");
    check(m_nomap.row(680)[40] == 255, "bottom-left corner outside joystick (40,680) must be valid");
    check(m_nomap.row(405)[266] == 255, "just above joystick circle (266,405) must be valid");

    // 保留顶栏、左上小地图与右侧动作/抛竿按键遮罩不变。
    check(m_nomap.row(50)[640] == 0, "top bar must remain masked");
    check(m_nomap.row(150)[100] == 0, "top-left minimap must remain masked");
    check(m_nomap.row(600)[1100] == 0, "bottom-right buttons must remain masked");
    check(m_nomap.row(480)[1100] == 0, "right cast button must remain masked");

    // 既有通用矩形 HUD 掩膜保持完全不动，保护海钓/集市及既有单测。
    const Image legacy = build_hud_valid_mask_small(1280, 720, false, nullptr);
    check(legacy.row(520)[100] == 0, "legacy HUD mask must still mask (100,520)");
    check(legacy.row(430)[385] == 0, "legacy HUD mask must still mask (385,430)");

    // 2. 320x180 小掩膜 + 20:9 挖孔屏 safe_rect 映射校验。
    const CoordMapper m16x9(1280, 720);
    const Image m_small = build_pond_hud_valid_mask_small(320, 180, &m16x9);
    check(m_small.row(130)[66] == 0, "small pond mask must mask joystick center");
    check(m_small.row(130)[25] == 255, "small pond mask must allow (100,520)");

    const CoordMapper m20x9(2780, 1264, {120, 20, 40, 24});
    const Rect safe = m20x9.safe_rect();
    const double s = m20x9.scale();
    const Image m_wide = build_pond_hud_valid_mask_small(2780, 1264, &m20x9);
    const int joy_cx = static_cast<int>(std::lround(safe.x + 266.0 * s));
    const int joy_cy = static_cast<int>(std::lround(safe.bottom() - 197.0 * s));
    const int free_left_x = static_cast<int>(std::lround(safe.x + 100.0 * s));
    const int free_ur_x = static_cast<int>(std::lround(safe.x + 385.0 * s));
    const int free_ur_y = static_cast<int>(std::lround(safe.bottom() - 290.0 * s));
    check(m_wide.row(joy_cy)[joy_cx] == 0, "20:9 pond mask must mask safe_rect joystick center");
    check(m_wide.row(joy_cy)[free_left_x] == 255, "20:9 pond mask must free left of joystick");
    check(m_wide.row(free_ur_y)[free_ur_x] == 255, "20:9 pond mask must free upper-right outside joystick");

    // 3. 端到端 filter_onnx_fish_boxes：圆形摇杆模式放行左下 (100,520) 真鱼，仍屏蔽摇杆圆心 (266,523) 误检。
    Image frame(1280, 720, PixelFormat::BGR24, 0);
    frame.fill_bgr(140, 130, 50);
    Image water(320, 180, 1, 0);
    for (int y = 50; y < 175; ++y) {
        std::fill_n(water.row(y), 140, std::uint8_t{255});
    }
    const std::vector<FishDetBox> boxes = {
        {82.0, 504.0, 118.0, 536.0, 0.85, 0, false},   // (100, 520) 摇杆圆外左下水域真鱼
        {248.0, 507.0, 284.0, 539.0, 0.85, 0, false},  // (266, 523) 摇杆圆心 HUD 干扰
    };
    const auto filtered_rect = filter_onnx_fish_boxes(
        frame.view(), m16x9, boxes, water.view(), {}, std::nullopt, "all",
        55.0, 720.0, 28.0, false, false, 410.0, {}, /*pond_circular_joystick=*/false);
    check(filtered_rect.empty(), "default rectangular HUD filter must drop both bottom-left boxes");

    const auto filtered_circle = filter_onnx_fish_boxes(
        frame.view(), m16x9, boxes, water.view(), {}, std::nullopt, "all",
        55.0, 720.0, 28.0, false, false, 410.0, {}, /*pond_circular_joystick=*/true);
    check(filtered_circle.size() == std::size_t{1},
          "pond circular joystick filter must keep exactly 1 fish outside circle");
    if (filtered_circle.size() == std::size_t{1}) {
        check(std::abs(filtered_circle.front().cx - 100) <= 2 &&
                  std::abs(filtered_circle.front().cy - 520) <= 2,
              "kept fish must be the (100,520) shadow outside joystick circle");
    }
}

void test_r24_walk4_near_upper_and_lower_bank_reachability() {
    Image wl_mask(1280, 720, 1, 0);
    for (int y = 100; y < 660; ++y) {
        wl_mask.row(y)[500] = 255;
    }
    const Size fsz{1280, 720};
    const Point feet{520, 410};

    // --- 1) 近距上沿补偿带 is_wl_near_upper_bank_reachable_720 (cy in [175, wl_min_cy), 默认上限 380/420) ---
    check(is_wl_near_upper_bank_reachable_720(
              Point{431, 231}, feet, 1.0, 250.0, -1, true, wl_mask.view(), fsz),
          "dist=200 cy=231 same-side near upper bank fish must be reachable");
    check(is_wl_near_upper_bank_reachable_720(
              Point{450, 175}, feet, 1.0, 250.0, -1, true, wl_mask.view(), fsz),
          "boundary cy=175 dist=245 must be reachable");
    check(is_wl_near_upper_bank_reachable_720(
              Point{340, 249}, feet, 1.0, 250.0, -1, true, wl_mask.view(), fsz),
          "same-side cy=249 dist=242 (<=420) must be reachable");
    check(is_wl_near_upper_bank_reachable_720(
              Point{580, 220}, feet, 1.0, 250.0, -1, true, wl_mask.view(), fsz),
          "front corridor |dx|=60<=95 dist=199 cy=220 must be reachable");
    check(!is_wl_near_upper_bank_reachable_720(
              Point{160, 200}, feet, 1.0, 250.0, -1, true, wl_mask.view(), fsz),
          "dist=417 cy=200 (>380) must be rejected");
    check(!is_wl_near_upper_bank_reachable_720(
              Point{460, 165}, feet, 1.0, 250.0, -1, true, wl_mask.view(), fsz),
          "cy=165 (<175) must be rejected");
    check(!is_wl_near_upper_bank_reachable_720(
              Point{431, 231}, feet, 1.0, 250.0, -1, false, wl_mask.view(), fsz),
          "single_shore=false must be rejected");
    check(!is_wl_near_upper_bank_reachable_720(
              Point{630, 230}, feet, 1.0, 250.0, -1, true, wl_mask.view(), fsz),
          "opposite-side fish outside +-95px front corridor must be rejected");
    check(!is_wl_near_upper_bank_reachable_720(
              Point{120, 230}, Point{400, 410}, 1.0, 250.0, -1, true, wl_mask.view(), fsz),
          "dx_to_wl=380 (>360) must be rejected");

    // --- 2) 近距下沿补偿带 is_wl_near_lower_bank_reachable_720 (cy in (wl_max_cy, 630], dist <= 380) ---
    check(is_wl_near_lower_bank_reachable_720(
              Point{420, 610}, feet, 1.0, 590.0, -1, true, wl_mask.view(), fsz),
          "same-side cy=610 dist=224 dx_to_wl=80 must be reachable");
    check(is_wl_near_lower_bank_reachable_720(
              Point{345, 602}, feet, 1.0, 590.0, -1, true, wl_mask.view(), fsz),
          "same-side cy=602 dist=255..380 must be reachable");
    check(!is_wl_near_lower_bank_reachable_720(
              Point{420, 635}, feet, 1.0, 590.0, -1, true, wl_mask.view(), fsz),
          "cy=635 (>630) must be rejected");
    check(!is_wl_near_lower_bank_reachable_720(
              Point{180, 610}, feet, 1.0, 590.0, -1, true, wl_mask.view(), fsz),
          "lower bank dist=394 (>380) must be rejected");
    check(!is_wl_near_lower_bank_reachable_720(
              Point{600, 610}, feet, 1.0, 590.0, -1, true, wl_mask.view(), fsz),
          "lower bank opposite side must be rejected");
    check(!is_wl_near_lower_bank_reachable_720(
              Point{420, 610}, feet, 1.0, 590.0, -1, false, wl_mask.view(), fsz),
          "lower bank single_shore=false must be rejected");

    // --- 3) Walk-3 近岸预制动上沿扩展至 cy=140 ---
    check(is_ahead_near_bank_fish_720(
              Point{620, 145}, Point{500, 420}, 1.0, 250.0, +1, true, wl_mask.view(), fsz),
          "ahead near-bank fish at cy=145 (>=140) must trigger slowdown");
    check(!is_ahead_near_bank_fish_720(
              Point{620, 135}, Point{500, 420}, 1.0, 250.0, +1, true, wl_mask.view(), fsz),
          "fish at cy=135 (<140) must NOT trigger slowdown");
}

void test_r24_walk5_flip_guard_threshold_and_corner_lookahead() {
    // 1. PondWaterSideFlipGuard：单帧噪声不翻、直行清零计数、连续 2 帧判错放行、翻转后 2.5s 冷却严禁再翻。
    PondWaterSideFlipGuard guard;
    check(!guard.observe(10.0, true) && guard.streak() == 1,
          "1st wrong-side frame must build streak without flipping");
    check(!guard.observe(10.2, false) && guard.streak() == 0,
          "normal straight frame must reset streak to 0");

    check(!guard.observe(11.0, true) && guard.streak() == 1,
          "1st consecutive wrong-side frame waits for confirmation");
    check(guard.observe(11.2, true) && guard.streak() == 0,
          "2nd consecutive wrong-side frame must trigger 180 flip");

    check(guard.in_cooldown(12.0), "flip guard must report cooldown at +0.8s");
    check(!guard.observe(12.0, true), "must block flip during 2.5s cooldown (1)");
    check(!guard.observe(12.2, true), "must block flip during 2.5s cooldown (2)");
    check(!guard.observe(13.6, true) && guard.streak() == 0,
          "must still block flip at +2.4s (<2.5s) without accumulating streak");

    check(!guard.in_cooldown(13.8), "cooldown must expire after 2.5s");
    check(!guard.observe(13.8, true) && guard.streak() == 1,
          "1st frame after cooldown only builds streak");
    check(guard.observe(14.0, true) && guard.streak() == 0,
          "2nd consecutive frame after cooldown allows flip again");

    // 2. enforce_pond_water_side_angle_720 门槛提高至 1.60×：1.45× 对称噪声不翻，1.80× 明确反侧才翻。
    constexpr double kPi = std::numbers::pi;
    const Size frame{1280, 720};
    const double feet_x = 640.0;
    const double feet_y = 400.0;
    auto make_two_side_water = [](int right_cols, int left_cols) {
        Image img(320, 180, 1, 0);
        for (int y = 75; y < 125; ++y) {
            std::uint8_t* row = img.row(y);
            for (int x = 170; x < 170 + right_cols; ++x) row[x] = 255;
            for (int x = 150 - left_cols; x < 150; ++x) row[x] = 255;
        }
        return img;
    };
    bool flipped = false;
    const Image noisy_ratio = make_two_side_water(20, 29);  // wrong/expected ≈ 1.45 (< 1.60)
    (void)enforce_pond_water_side_angle_720(
        noisy_ratio.view(), frame, 1.0, feet_x, feet_y, -kPi * 0.5, +1, &flipped);
    check(!flipped, "wrong/expected ~1.45 (<1.60) must NOT trigger 180 flip");

    const Image clear_wrong = make_two_side_water(20, 36);  // wrong/expected ≈ 1.80 (>= 1.60)
    const double fixed_ang = enforce_pond_water_side_angle_720(
        clear_wrong.view(), frame, 1.0, feet_x, feet_y, -kPi * 0.5, +1, &flipped);
    check(flipped && std::abs(std::remainder(fixed_ang - (+kPi * 0.5), 2.0 * kPi)) < 1e-6,
          "wrong/expected ~1.80 (>=1.60) must trigger 180 flip");

    // 3. detect_pond_upcoming_corner_720 远端前瞻扩至 245px：提前识别 176px 远拐角，同时不误伤直道与 T 型路口。
    auto paint_rect = [](Image& img, int x0, int y0, int x1, int y1) {
        for (int y = std::max(0, y0); y < std::min(img.height(), y1); ++y) {
            std::uint8_t* row = img.row(y);
            for (int x = std::max(0, x0); x < std::min(img.width(), x1); ++x) {
                row[x] = 255;
            }
        }
    };

    Image far_corner(320, 180, 1, 0);
    paint_rect(far_corner, 157, 56, 163, 120);  // 720p: x=[628,652], y=[224,480]
    paint_rect(far_corner, 120, 54, 163, 60);   // 720p: x=[480,652], y=[216,240]
    check(detect_pond_upcoming_corner_720(
              far_corner.view(), frame, 1.0, feet_x, feet_y, -kPi * 0.5),
          "far 90-deg corner at 176px ahead must be detected with 245px lookahead");

    Image t_junction = far_corner.clone();
    paint_rect(t_junction, 157, 25, 163, 56);   // 720p: y=[100,224] 继续直行
    check(!detect_pond_upcoming_corner_720(
              t_junction.view(), frame, 1.0, feet_x, feet_y, -kPi * 0.5),
          "T-junction with continuing straight road must NOT trigger upcoming corner");

    Image near_with_opp_bank(320, 180, 1, 0);
    paint_rect(near_with_opp_bank, 157, 75, 163, 120);  // 720p: y=[300,480]
    paint_rect(near_with_opp_bank, 120, 73, 163, 79);   // 720p: y=[292,316] 左转臂
    paint_rect(near_with_opp_bank, 100, 41, 220, 46);   // 720p: y=[164,184] (f=216..236) 对岸白线
    check(detect_pond_upcoming_corner_720(
              near_with_opp_bank.view(), frame, 1.0, feet_x, feet_y, -kPi * 0.5),
          "near corner at 100px must still be detected despite opposite-bank line at 230px");
}

void test_r24_walk1_confirm_drop_stats() {
    PondConfirmDropStats stats{};
    check(stats.total() == 0 && stats.format_summary_cn().empty(),
          "zero drop stats must emit empty summary");
    stats.unchanged = 2;
    stats.rod_off = 1;
    const std::string s = stats.format_summary_cn();
    check(stats.total() == 3, "drop stats total must equal 3");
    check(s.find("画面未变=2") != std::string::npos && s.find("未持竿=1") != std::string::npos,
          "drop stats summary must include unchanged and rod_off counts");
}

void test_r28_hot_tuning_json_and_live_gate_override() {
    // 1. 统一 FishingTuningProfile 单真源嵌套节解析与安全 clamp 校验
    constexpr const char* kHotJson = R"({
        "pond_tuning": {
            "wl_min_fish_cy_720": 245,
            "aim_tuning": {
                "solid_edge_saturated_max_dist_720": 48.0,
                "dragged_red_pullback_wait_ms": 90.0,
                "verify_max_passes": 99
            },
            "gate_tuning": {
                "side_level_max_dx_wl_720": 220.0,
                "upper_bank_same_side_max_dist_720": 245.0,
                "corner_bounce_forward_steps": 6,
                "corner_bounce_escape_step_s": 0.40
            },
            "reel_tuning": {
                "reel_confirm_min_s": 0.08,
                "reel_pulse_hold_ms": 42.0,
                "reel_pulse_gap_ms": 36.0
            }
        }
    })";
    const auto cfg = PondFishingConfig::from_json(kHotJson);
    check(cfg.error.empty(), "valid hot tuning JSON must parse without error");
    check(std::abs(cfg.tuning.wl_min_fish_cy_720 - 245.0) < 1e-6,
          "pond_tuning.wl_min_fish_cy_720 must parse");

    const auto parsed = parse_json(kHotJson);
    check(parsed.ok(), "hot tuning JSON must parse via parse_json");
    PondTuningConfig tuning_out{};
    PondHotTuningProfile hot_out{};
    PondTuningParseReport report{};
    apply_pond_tuning_root_json(parsed.value, tuning_out, &hot_out, &report);
    check(std::abs(hot_out.solid_edge_saturated_max_dist_720 - 48.0) < 1e-6,
          "aim_tuning.solid_edge_saturated_max_dist_720 must parse");
    check(std::abs(hot_out.dragged_red_pullback_wait_ms - 90.0) < 1e-6,
          "aim_tuning.dragged_red_pullback_wait_ms must parse");
    check(hot_out.verify_max_passes == 10,
          "verify_max_passes=99 must clamp to safe upper bound 10");
    check(std::abs(hot_out.side_level_max_dx_wl_720 - 220.0) < 1e-6,
          "gate_tuning.side_level_max_dx_wl_720 must parse");
    check(hot_out.corner_bounce_forward_steps == 6,
          "gate_tuning.corner_bounce_forward_steps must parse");
    check(std::abs(hot_out.reel_pulse_gap_ms - 36.0) < 1e-6,
          "reel_tuning.reel_pulse_gap_ms must parse");

    // 2. ScopedPondHotTuningProfile 实时覆写门控行为，析构后自动还原默认
    Image wl_mask(320, 180, 1, 0);
    for (int y = 0; y < 180; ++y) wl_mask.row(y)[125] = 255;  // x_full = 500
    const Size fsz{1280, 720};
    const Point feet{500, 420};
    const Point f_dx250{250, 360};  // dx_to_wl = 250px, dist = 257px
    check(is_wl_side_level_band_reachable_720(f_dx250, feet, 1.0, 265.0, -1, true, wl_mask.view(), fsz),
          "default side_level_max_dx_wl_720=280 must accept dx_to_wl=250");
    {
        ScopedPondHotTuningProfile guard(&hot_out);
        check(!is_wl_side_level_band_reachable_720(f_dx250, feet, 1.0, 265.0, -1, true, wl_mask.view(), fsz),
              "hot override side_level_max_dx_wl_720=220 must reject dx_to_wl=250");
    }
    check(is_wl_side_level_band_reachable_720(f_dx250, feet, 1.0, 265.0, -1, true, wl_mask.view(), fsz),
          "after guard exits, default side_level_max_dx_wl_720=280 must restore");
}

void test_shift_left_config_defaults_and_clamp_report() {
    // 1. 默认配置自身通过 JSON 解析必须 0 钳制（杜绝静默钳制配置值）
    const PondHotTuningProfile def{};
    check(!def.nn_white_line_fast_path, "nn_white_line_fast_path must default to false (full CV+NN fusion)");
    check(std::abs(def.opposite_side_max_dx_720 - 55.0) < 1e-6, "opposite_side_max_dx_720 must default to 55");

    const auto ok_json = parse_json(R"({
        "aim_tuning": {
            "first_jump_glide_guard_s": 0.50,
            "first_jump_frac_override": 0.95,
            "v040_inflight_fresh_s": 0.10,
            "solid_zero_nudge_max_dist_720": 44.0,
            "solid_edge_saturated_max_dist_720": 62.0
        },
        "gate_tuning": {
            "opposite_side_max_dx_720": 25.0,
            "pre_cast_turn_min_mag": 0.62,
            "pre_cast_turn_large_dur_s": 0.195,
            "pre_cast_turn_settle_s": 0.085,
            "sector_clamp_realign_min_deg": 22.0,
            "inner_blind_zone_max_dist_720": 168.0,
            "enable_sector_clamp_realign": true,
            "nn_white_line_fast_path": true
        }
    })");
    check(ok_json.ok(), "valid hot tuning JSON must parse");
    PondHotTuningProfile parsed_ok{};
    PondTuningParseReport ok_report{};
    apply_pond_hot_tuning_json(ok_json.value, parsed_ok, &ok_report);
    check(!ok_report.has_clamps(), "in-bounds recommended config must produce zero clamp warnings");
    check(ok_report.applied_count >= 10, "applied_count must count parsed keys");
    check(parsed_ok.nn_white_line_fast_path, "nn_white_line_fast_path=true must parse for low-end devices");
    check(std::abs(parsed_ok.first_jump_frac_override - 0.95) < 1e-6, "first_jump_frac_override=0.95 must parse");
    check(std::abs(parsed_ok.v040_inflight_fresh_s - 0.10) < 1e-6, "v040_inflight_fresh_s=0.10 must parse");
    check(std::abs(def.first_jump_frac_override) < 1e-9 && std::abs(def.v040_inflight_fresh_s) < 1e-9,
          "first_jump_frac_override and v040_inflight_fresh_s must default to 0.0 (inherit strategy profile)");
    check(std::abs(parsed_ok.opposite_side_max_dx_720 - 25.0) < 1e-6, "opposite_side_max_dx_720=25 must not clamp");

    // 2. 越界配置（含超大整型 1e20 防 lround UB）必须记录结构化诊断并生成明确告警文本；
    //    若后续高优先级嵌套节覆写了合法值，同键旧钳制告警自动去重不误报。
    const auto bad_json = parse_json(R"({
        "opposite_side_max_dx_720": 5.0,
        "first_jump_glide_guard_s": 2.5,
        "verify_max_passes": 1e20,
        "aim_tuning": {
            "first_jump_glide_guard_s": 0.50
        }
    })");
    check(bad_json.ok(), "out-of-bounds JSON syntax is valid");
    PondHotTuningProfile parsed_bad{};
    PondTuningParseReport bad_report{};
    apply_pond_hot_tuning_json(bad_json.value, parsed_bad, &bad_report);
    check(bad_report.clamped.size() == 2,
          "overridden valid nested field must clear prior flat clamp; 2 clamps must remain");
    check(parsed_bad.verify_max_passes == 10, "huge double 1e20 must safely clamp to 10 without UB");
    const std::string warn = bad_report.format_clamp_warnings();
    check(warn.find("opposite_side_max_dx_720") != std::string::npos &&
              warn.find("verify_max_passes") != std::string::npos &&
              warn.find("first_jump_glide_guard_s") == std::string::npos,
          "clamp warning message must name only remaining clamped fields");

    // 3. 启动解析 PondFishingConfig::from_json 与统一根解析器校验：
    //    默认 confirm_settle_still_s=0.02 往返零钳制，顶层 nn_white_line_fast_path 透传生效。
    constexpr const char* kStartupClampJson = R"({
        "confirm_settle_still_s": 0.02,
        "opposite_side_max_dx_720": 3.0,
        "nn_white_line_fast_path": true
    })";
    const auto startup_clamp_cfg = PondFishingConfig::from_json(kStartupClampJson);
    check(startup_clamp_cfg.error.empty() && startup_clamp_cfg.nn_white_line_fast_path,
          "PondFishingConfig::from_json must wire top-level nn_white_line_fast_path from UI option");

    const auto startup_parsed = parse_json(kStartupClampJson);
    check(startup_parsed.ok(), "startup clamp JSON must parse");
    PondTuningConfig startup_tuning{};
    PondHotTuningProfile startup_hot{};
    PondTuningParseReport startup_report{};
    apply_pond_tuning_root_json(startup_parsed.value, startup_tuning, &startup_hot, &startup_report);
    check(startup_hot.nn_white_line_fast_path,
          "apply_pond_tuning_root_json must wire top-level nn_white_line_fast_path");
    check(startup_report.clamped.size() == 1 &&
              startup_report.clamped.front().key == "opposite_side_max_dx_720",
          "startup parse_report must catch opposite_side_max_dx_720=3.0 without clamping default confirm_settle_still_s=0.02");
}

}  // namespace

int main() {
    test_r24_walk2_circular_joystick_hud_mask();
    test_r24_walk4_near_upper_and_lower_bank_reachability();
    test_r24_walk5_flip_guard_threshold_and_corner_lookahead();
    test_r24_walk1_confirm_drop_stats();
    test_r28_hot_tuning_json_and_live_gate_override();
    test_shift_left_config_defaults_and_clamp_report();
    if (g_failed == 0) {
        std::cout << "[PASS] test_pond_r24_opt_part1: 6/6 passed\n";
        return 0;
    }
    std::cerr << "[FAIL] test_pond_r24_opt_part1: " << g_failed << " failed\n";
    return 1;
}
