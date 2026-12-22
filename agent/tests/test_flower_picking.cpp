#include <cmath>
#include <iostream>
#include <numbers>

#include "petit/nav/task_nav_actions.hpp"
#include "petit/nav/white_line_navigator.hpp"

using namespace petit::nav;

namespace {

int g_failed = 0;

void check(bool cond, const char* msg) {
    if (!cond) {
        std::cerr << "[FAIL] " << msg << "\n";
        ++g_failed;
    }
}

void test_config_defaults_and_parsing() {
    const auto def = AutoFlowerPickingConfig::from_json("");
    check(def.valid, "default config valid");
    check(def.line_detector == "ai", "default line_detector is ai");
    check(def.harvest_sides == "both", "default harvest_sides is both");
    check(!def.patrol_only, "default patrol_only is false");
    check(def.steps_per_stop == 2, "default steps_per_stop is 2");
    check(std::abs(def.hold_pickup_seconds - 0.85) < 1e-6, "default hold_pickup_seconds is 0.85");
    check(def.dead_end_mode == "stop", "default dead_end_mode is stop");

    const auto custom = AutoFlowerPickingConfig::from_json(R"({
        "line_detector": "cv",
        "harvest_sides": "left",
        "patrol_only": true,
        "steps_per_stop": 3,
        "hold_pickup_seconds": 1.1,
        "max_total_minutes": 45,
        "max_steps": 120,
        "max_harvests": 50,
        "dead_end_mode": "uturn",
        "auto_jump": true,
        "sun_hours": "06:30-17:30",
        "now_epoch_sec_override": 1700000000
    })");
    check(custom.valid, "custom config valid");
    check(custom.line_detector == "cv", "parsed line_detector");
    check(custom.harvest_sides == "left", "parsed harvest_sides");
    check(custom.patrol_only, "parsed patrol_only");
    check(custom.steps_per_stop == 3, "parsed steps_per_stop");
    check(std::abs(custom.hold_pickup_seconds - 1.1) < 1e-6, "parsed hold_pickup_seconds");
    check(std::abs(custom.max_total_minutes - 45.0) < 1e-6, "parsed max_total_minutes");
    check(custom.max_steps == 120, "parsed max_steps");
    check(custom.max_harvests == 50, "parsed max_harvests");
    check(custom.dead_end_mode == "uturn", "parsed dead_end_mode");
    check(custom.auto_jump, "parsed auto_jump");
    check(custom.sunrise == 390 && custom.sunset == 1050, "parsed sun_hours");
    check(custom.now_epoch_sec_override == 1700000000LL, "parsed now_epoch_sec_override");

    const auto bad_json = AutoFlowerPickingConfig::from_json("{bad");
    check(!bad_json.valid, "invalid json marks valid=false");

    const auto bad_sun = AutoFlowerPickingConfig::from_json(R"({"sun_hours":"invalid"})");
    check(!bad_sun.valid, "invalid sun_hours marks valid=false");

    const auto bad_sun_garbage = AutoFlowerPickingConfig::from_json(R"({"sun_hours":"06x:30-17:30"})");
    check(!bad_sun_garbage.valid, "trailing garbage in sun_hours marks valid=false");

    const auto bad_sun_range = AutoFlowerPickingConfig::from_json(R"({"sun_hours":"24:00-17:30"})");
    check(!bad_sun_range.valid, "out-of-range hour in sun_hours marks valid=false");
}

void test_nav_config_sun_and_time_forwarding() {
    // 默认配置：server_minute = -1，日出/日落沿用默认 07:00 / 16:00
    const auto def_cfg = AutoFlowerPickingConfig::from_json("{}");
    const WhiteLineNavConfig def_nav = build_flower_picking_nav_config(def_cfg);
    check(def_nav.server_minute == -1, "default nav_cfg server_minute is -1");
    check(def_nav.sunrise == 420 && def_nav.sunset == 960, "default nav_cfg sunrise/sunset preserved");

    // 自定义日照时段与时间覆写必须透传到 WhiteLineNavConfig（按 UTC+8 分钟同口径）
    const auto custom = AutoFlowerPickingConfig::from_json(R"({
        "sun_hours": "05:45-18:15",
        "now_epoch_sec_override": 1700000000
    })");
    check(custom.valid, "custom sun+time config valid");
    const WhiteLineNavConfig nav_cfg = build_flower_picking_nav_config(custom);
    const int expected_minute =
        static_cast<int>(((1700000000LL / 60 + 480) % 1440 + 1440) % 1440);
    check(nav_cfg.sunrise == 345, "custom sunrise forwarded to nav_cfg");
    check(nav_cfg.sunset == 1095, "custom sunset forwarded to nav_cfg");
    check(nav_cfg.server_minute == expected_minute, "now_epoch_sec_override forwarded as UTC+8 server_minute");
}

void test_geometry_and_corner_helpers() {
    constexpr double kPi = std::numbers::pi;
    // Facing angles relative to upward heading (-PI/2):
    // left (-1) => -PI (or +PI), right (+1) => 0
    const double left_ang = flower_side_facing_angle(-kPi * 0.5, -1);
    const double right_ang = flower_side_facing_angle(-kPi * 0.5, 1);
    check(std::abs(std::abs(left_ang) - kPi) < 1e-6, "left perpendicular of up is PI/-PI");
    check(std::abs(right_ang) < 1e-6, "right perpendicular of up is 0");
}

} // namespace

int main() {
    test_config_defaults_and_parsing();
    test_nav_config_sun_and_time_forwarding();
    test_geometry_and_corner_helpers();
    if (g_failed != 0) {
        std::cerr << "test_flower_picking failed: " << g_failed << " assertion(s)\n";
        return 1;
    }
    std::cout << "test_flower_picking passed!\n";
    return 0;
}
