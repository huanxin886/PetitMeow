#include <cmath>
#include <iostream>
#include <numbers>

#include "petit/coord_mapper.hpp"
#include "petit/pond.hpp"
#include "../src/tasks/fishing/pond_cast_gate.hpp"
#include "../src/tasks/fishing/pond_patrol_guard.hpp"
#include "../src/tasks/fishing/pond_stall_watchdog.hpp"
#include "../src/tasks/fishing/pond_water_edge.hpp"

namespace {

using petit::Image;

int g_failed = 0;

void check(bool cond, const char* msg) {
    if (!cond) {
        std::cerr << "[FAIL] " << msg << "\n";
        ++g_failed;
    }
}

Image make_rect_water_mask(int w, int h, int x0, int y0, int x1, int y1) {
    Image m(w, h, 1);
    for (int y = 0; y < h; ++y) {
        std::uint8_t* row = m.row(y);
        for (int x = 0; x < w; ++x) {
            row[x] = (x >= x0 && x < x1 && y >= y0 && y < y1) ? std::uint8_t{255} : std::uint8_t{0};
        }
    }
    return m;
}

void test_patrol_source_config_and_tuning_isolation() {
    check(petit::normalize_pond_patrol_source("") == "white_line", "empty defaults to white_line");
    check(petit::normalize_pond_patrol_source("white_line") == "white_line", "white_line normalized");
    check(petit::normalize_pond_patrol_source("water_edge") == "water_edge", "water_edge normalized");
    check(petit::normalize_pond_patrol_source("invalid_src").empty(), "invalid patrol_source rejected");

    const auto cfg_default = petit::PondFishingConfig::from_json(R"({})");
    check(cfg_default.error.empty(), "default pond config valid");
    check(cfg_default.patrol_source == "white_line", "default patrol_source is white_line");
    check(cfg_default.water_edge_fallback, "default water_edge_fallback is true");

    const auto cfg_we = petit::PondFishingConfig::from_json(
        R"({"patrol_source":"water_edge","water_edge_fallback":false})");
    check(cfg_we.error.empty(), "water_edge pond config valid");
    check(cfg_we.patrol_source == "water_edge", "patrol_source parsed as water_edge");
    check(!cfg_we.water_edge_fallback, "water_edge_fallback parsed as false");

    const auto cfg_bad = petit::PondFishingConfig::from_json(R"({"patrol_source":"bogus"})");
    check(cfg_bad.error == "invalid_patrol_source", "invalid patrol_source sets error");

    // 锁定鱼塘专属调优结构体不污染海岸/桥钓共享保守节拍。
    const auto pond_timing = petit::default_pond_cast_reel_timing();
    const auto shared_timing = petit::default_shared_cast_reel_timing();
    check(pond_timing.confirm_timeout_s < shared_timing.confirm_timeout_s,
          "pond confirm_timeout_s is tighter than shared coastal/bridge default");
    check(pond_timing.bite_poll_s < shared_timing.bite_poll_s,
          "pond bite_poll_s is tighter than shared coastal/bridge default");
    check(shared_timing.confirm_timeout_s == 2.2 && shared_timing.bite_poll_s == 0.06,
          "shared coastal/bridge default timing remains conservative");
}

void test_water_edge_ribbon_and_side() {
    // 1280x720 场景：左侧 x=[100..590), y=[80..640) 为池塘水面，右侧 x>=590 为陆地，角色脚在 (640, 420)。
    const petit::Size fsz{1280, 720};
    const Image water = make_rect_water_mask(320, 180, 25, 20, 147, 160);
    const Image ribbon = petit::build_water_edge_ribbon(fsz, water.view());
    check(!ribbon.empty(), "ribbon built for valid pond water mask");
    check(ribbon.width() == 1280 && ribbon.height() == 720, "ribbon matches full frame size");
    // 距离水缘 x=588 右侧 ~50px (x=638) 应命中可行走带，水面内部 (x=300) 不应命中。
    check(ribbon.row(400)[638] != 0, "landward point at ~50px standoff is inside ribbon");
    check(ribbon.row(400)[300] == 0, "water interior is excluded from ribbon");

    // 过小水体应拒绝。
    const Image tiny_water = make_rect_water_mask(320, 180, 100, 100, 105, 105);
    check(petit::build_water_edge_ribbon(fsz, tiny_water.view()).empty(), "tiny water rejected");

    const petit::Point feet{640, 420};
    const double heading_up = -std::numbers::pi * 0.5;
    const int side_up = petit::detect_water_side(water.view(), fsz, feet, heading_up);
    check(side_up == -1, "water on left when heading up");

    const double heading_down = std::numbers::pi * 0.5;
    const int side_down = petit::detect_water_side(water.view(), fsz, feet, heading_down);
    check(side_down == 1, "water on right when heading down");
}

void test_observe_water_edge_route_and_uturn() {
    const petit::Size fsz{1280, 720};
    const petit::CoordMapper mapper(fsz.width, fsz.height);
    const Image frame(fsz.width, fsz.height, 3);
    // 池塘在左侧 x=[100..590), y=[80..640)，角色在右侧岸边 x=640 向上走。
    const Image water = make_rect_water_mask(320, 180, 25, 20, 147, 160);

    int locked_side = 0;
    const double heading_up = -std::numbers::pi * 0.5;
    const auto plan = petit::observe_water_edge_route(frame.view(), water.view(), mapper, heading_up, locked_side);
    check(plan.observation.status == petit::RouteStatus::Follow, "water edge follows straight bank");
    check(locked_side == -1, "locked_water_side initialized to left (-1)");
    check(!plan.u_turn_reverse, "no u-turn on aligned heading");
    const double err_deg =
        std::abs(std::remainder(plan.observation.angle - heading_up, 2.0 * std::numbers::pi)) * 180.0 /
        std::numbers::pi;
    check(err_deg < 25.0, "straight bank heading error < 25 deg");

    // 强制角色朝反方向（向下）但仍保留 locked_side = -1，应触发 176° 掉头以维持原环塘方向。
    const double heading_down = std::numbers::pi * 0.5;
    const auto rev = petit::observe_water_edge_route(frame.view(), water.view(), mapper, heading_down, locked_side);
    check(rev.observation.status == petit::RouteStatus::Follow, "reverse heading returns Follow u-turn");
    check(rev.u_turn_reverse, "reverse heading triggers u_turn_reverse");

    // 无水掩膜时返回 Lost 并携带明确 fallback_reason。
    int unlocked = 0;
    const auto lost = petit::observe_water_edge_route(frame.view(), petit::ImageView{}, mapper, heading_up, unlocked);
    check(lost.observation.status == petit::RouteStatus::Lost, "missing water returns Lost");
    check(lost.fallback_reason == "water_mask_missing", "missing water reports fallback_reason");
}

void test_cast_reach_gate_and_fast_aim() {
    const petit::Size fsz{1280, 720};
    const petit::Point feet{640, 450};
    // 1280x720 的 1/4 水体掩膜：左侧池塘 x=[80..580), y=[120..720)
    const Image water = make_rect_water_mask(320, 180, 20, 30, 145, 180);

    // 1. 合法近岸鱼影：dx=-200, dy=-20，应放行
    petit::FishShadow near_fish;
    near_fish.box = {420, 415, 40, 30};
    near_fish.score = 0.85;
    const auto ok = petit::evaluate_pond_cast_gate(near_fish, fsz, feet, water.view(), 1.0, -1, true, nullptr);
    check(ok.allowed && ok.reason == petit::PondCastGateReason::Allowed, "near fish allowed by cast gate");

    // 2. 过远鱼影：dx=-540, dy=0（超过可达上限），应判定 TooFar
    petit::FishShadow far_fish;
    far_fish.box = {85, 435, 30, 30};
    far_fish.score = 0.85;
    const auto too_far = petit::evaluate_pond_cast_gate(far_fish, fsz, feet, water.view(), 1.0, -1, true, nullptr);
    check(!too_far.allowed && too_far.reason == petit::PondCastGateReason::TooFar,
          "far fish rejected as too_far");

    // 3. 角度超限（角色正后方过低 dy > 220）：应判定 AngleOutOfRange
    petit::FishShadow behind_fish;
    behind_fish.box = {485, 685, 30, 30};
    behind_fish.score = 0.85;
    const auto bad_angle = petit::evaluate_pond_cast_gate(behind_fish, fsz, feet, water.view(), 1.0, -1, true, nullptr);
    check(!bad_angle.allowed && bad_angle.reason == petit::PondCastGateReason::AngleOutOfRange,
          "extreme behind fish rejected as angle_out_of_range");

    // 4. 被陆地遮挡：在鱼影与岸边之间开一条宽陆地隔离带，应判定 Occluded
    Image split_water = make_rect_water_mask(320, 180, 20, 30, 145, 155);
    for (int y = 0; y < 180; ++y) {
        std::uint8_t* row = split_water.row(y);
        for (int x = 112; x < 145; ++x) {
            row[x] = 0;
        }
    }
    petit::FishShadow occluded_fish;
    occluded_fish.box = {365, 415, 30, 30};
    occluded_fish.score = 0.85;
    const auto occ = petit::evaluate_pond_cast_gate(occluded_fish, fsz, feet, split_water.view(), 1.0, -1, true, nullptr);
    check(!occ.allowed && occ.reason == petit::PondCastGateReason::Occluded,
          "land-blocked fish rejected as occluded");

    // 5. 与 cast_calibration 稳定倍率协同：较低有效倍率会保守收紧可达上限
    petit::CastGainPair weak_gain;
    weak_gain.kx = 1.2;
    weak_gain.ky = 1.2;
    const auto cal_dec = petit::evaluate_pond_cast_gate(near_fish, fsz, feet, water.view(), 1.0, -1, true, &weak_gain);
    check(cal_dec.used_calibrated_gain, "cast gate reads calibrated gain when provided");
    check(cal_dec.reach_limit_720 < ok.reach_limit_720, "lower calibrated gain tightens reach limit");

    // 6. PondFastAimWindow：连续 4 次快速命中后收紧普通鱼影超时，发生超时后立刻清空回退
    petit::PondFastAimWindow aim_win;
    check(petit::PondFastAimWindow::eligible(near_fish, fsz), "normal near fish eligible for fast aim window");
    const double base_t = aim_win.timeout_s(near_fish, fsz, 4.5);
    check(std::abs(base_t - 4.5) < 1e-6, "default timeout used before 4 samples");
    for (int i = 0; i < 4; ++i) {
        aim_win.observe(near_fish, fsz, true, false, 0.85);
    }
    const double tight_t = aim_win.timeout_s(near_fish, fsz, 4.5);
    check(tight_t <= 3.05 && tight_t >= 2.95, "fast aim window tightens timeout to 3.0s floor after 4 quick hits");
    aim_win.observe(near_fish, fsz, false, true, tight_t);
    check(aim_win.sample_count() == 0, "timeout clears fast aim window");
    check(std::abs(aim_win.timeout_s(near_fish, fsz, 4.5) - 4.5) < 1e-6,
          "after timeout fast aim window reverts to conservative default");
}

void test_unified_stall_watchdog() {
    petit::PondStallWatchdog wd;
    wd.init(100.0, 0, 0);

    // 1. 35s 静止绝不触发强停或脱困（彻底移除 35s 强停语义）
    check(wd.observe(135.0, 0.0, 0, 0, false, false) == petit::PondWatchdogAction::None,
          "35s motionless does not trigger rescue");

    // 2. 持续 90s 无抛竿但地面位移正常（>= 2.5px），正常巡逻绝不误触发
    check(wd.observe(190.0, 4.2, 0, 0, false, false) == petit::PondWatchdogAction::None,
          "moving patrol without casts does not trigger rescue");

    // 3. gold_only 模式下即使静止 >= 85s 也不触发
    check(wd.observe(280.0, 0.0, 0, 0, true, false) == petit::PondWatchdogAction::None,
          "gold_only skips long-stall rescue");

    // 4. 短周期自愈（reseat/bypass）进行中不并发触发长周期脱困
    check(wd.observe(280.0, 0.0, 0, 0, false, true) == petit::PondWatchdogAction::None,
          "short_heal_active defers long-stall rescue");

    // 5. 真卡顿：无位移且无抛竿进展 >= 85s，触发 1 次 LongStallRescue
    check(wd.observe(280.0, 0.5, 0, 0, false, false) == petit::PondWatchdogAction::LongStallRescue,
          "true 85s motionless stall triggers LongStallRescue");
    wd.mark_rescue_executed(280.0);
    check(wd.stats().long_rescue_count == 1, "rescue count incremented to 1");

    // 6. 同一次卡顿周期内不再重复触发（上限 1 次）
    check(wd.observe(370.0, 0.0, 0, 0, false, false) == petit::PondWatchdogAction::None,
          "max 1 rescue per stall episode");

    // 7. 恢复真实运动后重置周期并记一次脱困恢复
    check(wd.observe(375.0, 5.0, 0, 0, false, false) == petit::PondWatchdogAction::None,
          "resumed motion stays None");
    check(wd.episode_rescues() == 0, "episode rescues reset after motion");
    check(wd.stats().long_rescue_recovered == 1, "recovery counted after resumed motion");
    check(!wd.stats().format_summary_cn().empty(), "summary string formatted when rescues occurred");
}

void test_swing_deadlock_and_missing_line_guards() {
    // 1. #737 小角度左右翻转 >=3 次触发摇摆死锁破除
    petit::PondPivotEscapeGuard pivot_guard;
    check(!pivot_guard.observe(true, 15.0), "initial pivot sample does not trigger");
    check(!pivot_guard.observe(true, -14.0), "flip 1 does not trigger");
    check(!pivot_guard.observe(true, 16.0), "flip 2 does not trigger");
    check(pivot_guard.observe(true, -12.0), "flip 3 at <=22 deg breaks swing deadlock");
    check(pivot_guard.flip_streak() == 0 && pivot_guard.pivot_ticks() == 0,
          "pivot escape guard resets after breaking deadlock");

    // 2. #737 原地卡转 >=10 帧且 |bearing| <= 35° 触发破除
    for (int i = 0; i < 9; ++i) {
        check(!pivot_guard.observe(true, 28.0), "ticks 1..9 do not trigger max-tick escape");
    }
    check(pivot_guard.observe(true, 28.0), "tick 10 at <=35 deg triggers max-tick escape");

    // 3. #737 单帧丢线（前帧直行稳定 <=45°）不重置方向锁，连续 2 帧才重置
    petit::PondMissingLineResetGuard miss_guard;
    miss_guard.observe_follow(12.0);
    check(!miss_guard.observe_missing(), "single missing frame after stable follow is tolerated");
    check(miss_guard.observe_missing(), "2 consecutive missing frames confirm reset");
    miss_guard.observe_follow(60.0);
    check(miss_guard.observe_missing(), "missing frame after >45 deg bend resets immediately");

    // 4. #737 距离跳变与渐进扇区扫描校验
    check(petit::pond_calibration_jump_valid(100.0, 145.0, 45.0), "moderate dist jump & bearing accepted");
    check(!petit::pond_calibration_jump_valid(100.0, 175.0, 45.0), ">60px dist jump rejected");
    check(!petit::pond_calibration_jump_valid(100.0, 110.0, 95.0), ">91.5 deg synthetic bearing rejected");
    check(petit::pond_progressive_search_sector_step(0) == 1 &&
              petit::pond_progressive_search_sector_step(2) == -3 &&
              petit::pond_progressive_search_sector_step(16) == 0,
          "progressive sector sweep matches #737 pattern and caps at 16");
}

}  // namespace

int main() {
    test_patrol_source_config_and_tuning_isolation();
    test_water_edge_ribbon_and_side();
    test_observe_water_edge_route_and_uturn();
    test_cast_reach_gate_and_fast_aim();
    test_unified_stall_watchdog();
    test_swing_deadlock_and_missing_line_guards();
    if (g_failed == 0) {
        std::cout << "[PASS] test_pond_water_edge\n";
        return 0;
    }
    std::cerr << "[FAIL] test_pond_water_edge: " << g_failed << " assertion(s) failed\n";
    return 1;
}
