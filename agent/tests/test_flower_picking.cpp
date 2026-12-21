#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <numbers>

#include "petit/coastal_ai.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/line_route.hpp"
#include "petit/nav/task_nav_actions.hpp"
#include "petit/png_loader.hpp"
#include "petit/resource_resolver.hpp"

using namespace petit::nav;

namespace {

int g_failed = 0;

void check(bool cond, const char* msg) {
    if (!cond) {
        std::cerr << "[FAIL] " << msg << "\n";
        ++g_failed;
    }
}

std::filesystem::path find_resource_root() {
    namespace fs = std::filesystem;
    if (const char* env_dir = std::getenv("PETIT_REPO_RESOURCE_DIR"); env_dir != nullptr && env_dir[0] != '\0') {
        return fs::path(env_dir);
    }
    for (const auto& candidate : {fs::current_path() / "resource" / "resource",
                                  fs::current_path() / ".." / "resource" / "resource",
                                  fs::current_path() / ".." / ".." / "resource" / "resource"}) {
        std::error_code ec;
        if (fs::exists(candidate, ec)) return fs::weakly_canonical(candidate, ec);
    }
    return {};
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
        "sun_hours": "06:30-17:30"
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

    const auto bad_json = AutoFlowerPickingConfig::from_json("{bad");
    check(!bad_json.valid, "invalid json marks valid=false");

    const auto bad_sun = AutoFlowerPickingConfig::from_json(R"({"sun_hours":"invalid"})");
    check(!bad_sun.valid, "invalid sun_hours marks valid=false");
}

void test_geometry_and_corner_helpers() {
    constexpr double kPi = std::numbers::pi;
    // Small yaw below deadzone returns 0
    check(flower_corner_yaw_dx(5.0) == 0.0, "yaw < 12 deg returns 0");
    check(flower_corner_yaw_dx(-11.0) == 0.0, "yaw > -12 deg returns 0");
    // 90 deg right turn ~ +239.5px, left turn ~ -239.5px
    const double dx_r90 = flower_corner_yaw_dx(90.0);
    const double dx_l90 = flower_corner_yaw_dx(-90.0);
    check(dx_r90 > 230.0 && dx_r90 < 250.0, "right 90 deg yaw dx in expected range");
    check(std::abs(dx_r90 + dx_l90) < 1e-6, "left/right 90 deg yaw symmetric");

    // Facing angles relative to upward heading (-PI/2):
    // left (-1) => -PI (or +PI), right (+1) => 0
    const double left_ang = flower_side_facing_angle(-kPi * 0.5, -1);
    const double right_ang = flower_side_facing_angle(-kPi * 0.5, 1);
    check(std::abs(std::abs(left_ang) - kPi) < 1e-6, "left perpendicular of up is PI/-PI");
    check(std::abs(right_ang) < 1e-6, "right perpendicular of up is 0");

    // Corner turn sign selection
    check(flower_choose_corner_turn_sign(4, 5, 12) == 0, "both arms below threshold => 0");
    check(flower_choose_corner_turn_sign(30, 5, 12) == -1, "left arm only => -1");
    check(flower_choose_corner_turn_sign(5, 30, 12) == 1, "right arm only => +1");
    check(flower_choose_corner_turn_sign(40, 20, 12) == -1, "stronger left arm => -1");
    check(flower_choose_corner_turn_sign(20, 40, 12) == 1, "stronger right arm => +1");
}

void test_optional_diag_png() {
    const char* env_png = std::getenv("PETIT_FLOWER_DIAG_PNG");
    if (env_png == nullptr || env_png[0] == '\0') return;
    const auto loaded = petit::load_png_file(std::filesystem::path(env_png));
    if (!loaded.ok()) {
        std::cerr << "[DIAG] failed to load " << env_png << "\n";
        return;
    }
    const auto res_root = find_resource_root();
    if (res_root.empty()) {
        std::cerr << "[DIAG] resource root not found\n";
        return;
    }
    const petit::ResourceResolver resolver(res_root, std::filesystem::path{});
    petit::CoastalAiBundle bundle;
    petit::CoastalAiLoadOptions opts{};
    opts.enable_beach_seg = false;
    opts.load_beachcombing_detectors = false;
    opts.inland_seg_precision = "auto";
    bundle.load_from_resolver_with_options(resolver, opts);
    const auto* inland = bundle.resolve_inland_segmenter("v7", &resolver);
    if (!inland || !inland->ready()) {
        std::cerr << "[DIAG] inland_seg unavailable\n";
        return;
    }
    const petit::CoordMapper mapper(loaded.value.width(), loaded.value.height());
    const auto seg = inland->segment(loaded.value.view(), loaded.value.width(), loaded.value.height());
    if (!seg.has_value()) {
        std::cerr << "[DIAG] inland_seg failed\n";
        return;
    }
    const petit::Image fused = petit::fuse_inland_white_line_mask(
        loaded.value.view(), seg->white_line_mask.view(), seg->water_mask_small.view(),
        &mapper, true, seg->soil_mask.view());
    const petit::Point feet = petit::route_feet(mapper);
    int foot_px = 0;
    for (int y = feet.y - 16; y <= feet.y + 16; ++y) {
        for (int x = feet.x - 16; x <= feet.x + 16; ++x) {
            if (fused.row(y)[x] != 0) ++foot_px;
        }
    }
    int min_ahead_dy = 999, min_behind_dy = 999;
    int ahead_x = -1, behind_x = -1;
    for (int y = feet.y - 200; y <= feet.y + 200; ++y) {
        if (y < 0 || y >= fused.height()) continue;
        for (int x = feet.x - 68; x <= feet.x + 68; ++x) {
            if (x < 0 || x >= fused.width()) continue;
            if (fused.row(y)[x] == 0) continue;
            if (y < feet.y - 16 && (feet.y - y) < min_ahead_dy) {
                min_ahead_dy = feet.y - y;
                ahead_x = x;
            }
            if (y > feet.y + 8 && (y - feet.y) < min_behind_dy) {
                min_behind_dy = y - feet.y;
                behind_x = x;
            }
        }
    }
    std::cout << "[DIAG] file=" << env_png
              << " nn_wl=" << petit::count_nonzero(seg->white_line_mask.view())
              << " nn_soil=" << petit::count_nonzero(seg->soil_mask.view())
              << " fused=" << petit::count_nonzero(fused.view())
              << " feet=(" << feet.x << "," << feet.y << ")"
              << " foot_px=" << foot_px
              << " ahead_dy=" << min_ahead_dy << "(x=" << ahead_x << ")"
              << " behind_dy=" << min_behind_dy << "(x=" << behind_x << ")\n";
    constexpr double kUp = -std::numbers::pi * 0.5;
    for (bool ret : {false, true}) {
        for (bool pnn : {true, false}) {
            const auto obs = petit::observe_route(
                loaded.value.view(), mapper, kUp, "white_line", {}, 1390, 420, 960,
                false, ret, seg->white_line_mask.view(), seg->water_mask_small.view(),
                seg->soil_mask.view(), pnn);
            std::cout << "  [obs ret=" << ret << " pnn=" << pnn << "] status="
                      << static_cast<int>(obs.status)
                      << " nearest=(" << obs.nearest.x << "," << obs.nearest.y << ")"
                      << " ang=" << (obs.angle * 180.0 / std::numbers::pi)
                      << " hdg=" << (obs.heading * 180.0 / std::numbers::pi)
                      << " bend=" << obs.bend << "\n";
        }
    }
}

} // namespace

int main() {
    test_config_defaults_and_parsing();
    test_geometry_and_corner_helpers();
    test_optional_diag_png();
    if (g_failed != 0) {
        std::cerr << "test_flower_picking failed: " << g_failed << " assertion(s)\n";
        return 1;
    }
    std::cout << "test_flower_picking passed!\n";
    return 0;
}
