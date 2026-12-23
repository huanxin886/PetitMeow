#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <numbers>

#include "petit/image.hpp"
#include "tasks/fishing/pond_cast_audit.hpp"

using namespace petit;

namespace {

int g_failed = 0;

void check(bool cond, const char* msg) {
    if (!cond) {
        std::cerr << "[FAIL] " << msg << "\n";
        ++g_failed;
    }
}

Image make_vertical_white_line_mask(int w, int h, int wl_x, int half_w = 4) {
    Image m(w, h, 1, 0);
    const int x0 = std::max(0, wl_x - half_w);
    const int x1 = std::min(w - 1, wl_x + half_w);
    for (int y = 0; y < h; ++y) {
        std::uint8_t* row = m.row(y);
        for (int x = x0; x <= x1; ++x) {
            row[x] = 255;
        }
    }
    return m;
}

void test_measure_dx() {
    const Image wl = make_vertical_white_line_mask(1280, 720, 640);
    const double dx = measure_dx_to_white_line_720(Point{480, 350}, Point{640, 420}, 1.0, wl.view(), Size{1280, 720});
    check(dx >= 155.0 && dx <= 165.0, "measure_dx_to_white_line_720 near 160px");
}

void test_side_level_band() {
    const Image wl = make_vertical_white_line_mask(1280, 720, 640);
    const Point feet{640, 420};
    check(is_wl_side_level_band_reachable_720(Point{400, 360}, feet, 1.0, 265.0, -1, true, wl.view(), Size{1280, 720}),
          "side_level_band allows mid-bank <=300px");
    check(!is_wl_side_level_band_reachable_720(Point{300, 360}, feet, 1.0, 265.0, -1, true, wl.view(), Size{1280, 720}),
          "side_level_band blocks >300px");
    check(!is_wl_side_level_band_reachable_720(Point{880, 360}, feet, 1.0, 265.0, -1, true, wl.view(), Size{1280, 720}),
          "side_level_band blocks opposite side");
    check(!is_wl_side_level_band_reachable_720(Point{500, 240}, feet, 1.0, 265.0, -1, true, wl.view(), Size{1280, 720}),
          "side_level_band blocks cy<285");
}

void test_ahead_near_bank() {
    const Image wl = make_vertical_white_line_mask(1280, 720, 640);
    const Point feet{640, 420};
    check(is_ahead_near_bank_fish_720(Point{500, 190}, feet, 1.0, 250.0, -1, true, wl.view(), Size{1280, 720}, 265.0),
          "ahead_near_bank covers upper band");
    check(is_ahead_near_bank_fish_720(Point{425, 255}, feet, 1.0, 250.0, -1, true, wl.view(), Size{1280, 720}, 265.0),
          "ahead_near_bank covers oblique band");
    check(!is_ahead_near_bank_fish_720(Point{500, 120}, feet, 1.0, 250.0, -1, true, wl.view(), Size{1280, 720}, 265.0),
          "ahead_near_bank blocks cy=120");
    check(!is_ahead_near_bank_fish_720(Point{500, 190}, feet, 1.0, 250.0, -1, false, wl.view(), Size{1280, 720}, 265.0),
          "ahead_near_bank blocks non-single-shore");
}

void test_corner_turn_guard() {
    PondCornerTurnGuard g;
    check(g.evaluate(10.0, 1) == PondCornerTurnBlockReason::Allowed, "initial turn allowed");
    g.record_turn(10.0, 1);
    check(g.evaluate(12.0, -1) == PondCornerTurnBlockReason::BounceReversed, "reverse within 7.5s blocked");
    check(g.evaluate(12.0, 1) == PondCornerTurnBlockReason::Allowed, "same sign allowed");
    g.record_turn(12.0, 1);
    g.record_turn(14.0, 1);
    check(g.evaluate(15.0, 1) == PondCornerTurnBlockReason::BurstWindowLimit, "burst >=3 within 12s blocked");

    g.reset_all();
    g.record_180_flip(20.0);
    check(g.evaluate(21.0, 1) == PondCornerTurnBlockReason::PostFlipCooldown, "post-flip cooldown blocks");
    check(g.evaluate(22.0, 1) == PondCornerTurnBlockReason::Allowed, "after cooldown allowed");
}

void test_corner_straight_reset() {
    PondCornerTurnGuard g;
    g.record_turn(10.0, 1);
    check(!g.observe_straight_aligned(11.0, 10.0), "1st straight frame insufficient");
    check(!g.observe_straight_aligned(11.5, 10.0), "age <1.8s insufficient");
    check(g.observe_straight_aligned(12.0, 10.0), "2+ frames & >=1.8s resets reverse lock");
    check(g.evaluate(12.1, -1) == PondCornerTurnBlockReason::Allowed, "reverse unlocked after straight reset");
}

void test_clamp_large_turn_water_normal() {
    constexpr double kPi = std::numbers::pi;
    constexpr double kDeg = kPi / 180.0;
    // 1. 正常沿直岸（heading=-90° 向上，水在右侧 water_normal=0°），沿岸后撤角 +70° 与 +90° 必须钳制到 +35° 防止倒跑。
    const double c70 = clamp_pond_large_turn_to_water_normal(70.0 * kDeg, -90.0 * kDeg, +1, 130.0);
    check(std::abs(std::remainder(c70 - 35.0 * kDeg, 2.0 * kPi)) < 1e-6,
          "coastal backward turn +70 deg must clamp to water_normal+35");
    const double c90 = clamp_pond_large_turn_to_water_normal(90.0 * kDeg, -90.0 * kDeg, +1, 160.0);
    check(std::abs(std::remainder(c90 - 35.0 * kDeg, 2.0 * kPi)) < 1e-6,
          "coastal backward turn +90 deg must clamp to water_normal+35");

    // 2. Run 24 实录回归：90° 拐角转镜后旧 heading=0°（水侧法线=+90° 朝下），真鱼在屏幕前上方 -127°（|rel_deg|=143° > 95°），
    //    绝不可强行掰向 +125° 背离真鱼，必须保留原始 fish_turn_ang 直接面向真鱼。
    const double front_fish = -127.0 * kDeg;
    const double kept = clamp_pond_large_turn_to_water_normal(front_fish, 0.0, +1, 143.0);
    check(std::abs(std::remainder(kept - front_fish, 2.0 * kPi)) < 1e-6,
          "opposite-hemisphere fish after 90-deg corner turn must NOT be clamped away from fish");
}

} // namespace

int main() {
    test_measure_dx();
    test_side_level_band();
    test_ahead_near_bank();
    test_corner_turn_guard();
    test_corner_straight_reset();
    test_clamp_large_turn_water_normal();
    if (g_failed == 0) {
        std::cout << "[test_pond_p1_fixes] ALL PASSED (6/6)\n";
        return 0;
    }
    std::cerr << "[test_pond_p1_fixes] FAILED count=" << g_failed << "\n";
    return 1;
}
