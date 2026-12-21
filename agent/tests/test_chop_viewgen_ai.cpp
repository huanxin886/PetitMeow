#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

#include "chop_viewgen_ai.hpp"
#include "petit/nav/task_nav_actions.hpp"

namespace {

int g_failures = 0;

#define EXPECT_TRUE(cond)                                                                      \
    do {                                                                                       \
        if (!(cond)) {                                                                         \
            std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " EXPECT_TRUE(" #cond ")\n"; \
            ++g_failures;                                                                      \
        }                                                                                      \
    } while (0)

#define EXPECT_EQ(a, b)                                                                        \
    do {                                                                                       \
        if ((a) != (b)) {                                                                      \
            std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " EXPECT_EQ(" #a ", " #b  \
                      << ") got " << (a) << " vs " << (b) << "\n";                             \
            ++g_failures;                                                                      \
        }                                                                                      \
    } while (0)

#define EXPECT_NEAR(a, b, eps)                                                                 \
    do {                                                                                       \
        if (std::abs((a) - (b)) > (eps)) {                                                     \
            std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " EXPECT_NEAR(" #a ", " #b \
                      << ") got " << (a) << " vs " << (b) << "\n";                             \
            ++g_failures;                                                                      \
        }                                                                                      \
    } while (0)

void fill_rect(petit::Image& img, int x0, int y0, int x1, int y1, std::uint8_t val = 255) {
    const int cx0 = std::clamp(x0, 0, img.width());
    const int cy0 = std::clamp(y0, 0, img.height());
    const int cx1 = std::clamp(x1, cx0, img.width());
    const int cy1 = std::clamp(y1, cy0, img.height());
    for (int y = cy0; y < cy1; ++y) {
        std::uint8_t* row = img.row(y);
        for (int x = cx0; x < cx1; ++x) {
            row[x] = val;
        }
    }
}

void test_pitch_u_and_config_parsing() {
    using namespace petit;
    EXPECT_TRUE(parse_low_angle_pitch_u("0").has_value());
    EXPECT_NEAR(*parse_low_angle_pitch_u("0"), 0.0, 1e-6);
    EXPECT_NEAR(*parse_low_angle_pitch_u("0.55"), 0.55, 1e-6);
    EXPECT_NEAR(*parse_low_angle_pitch_u("55"), 0.55, 1e-6);
    EXPECT_NEAR(*parse_low_angle_pitch_u("924"), 924.0 / 1680.0, 1e-6);
    EXPECT_TRUE(!parse_low_angle_pitch_u("0.05").has_value());
    EXPECT_TRUE(!parse_low_angle_pitch_u("0.99").has_value());
    EXPECT_TRUE(!parse_low_angle_pitch_u("abc").has_value());

    const auto def_cfg = nav::AutoWoodcuttingConfig::from_json(R"({})");
    EXPECT_TRUE(def_cfg.valid);
    EXPECT_EQ(def_cfg.route_style, "white_line");
    EXPECT_NEAR(def_cfg.low_angle_pitch_u, 0.55, 1e-6);

    const auto low_cfg = nav::AutoWoodcuttingConfig::from_json(
        R"({"route_style":"low_angle_backward","low_angle_pitch_u":"0.60"})");
    EXPECT_TRUE(low_cfg.valid);
    EXPECT_EQ(low_cfg.route_style, "low_angle_backward");
    EXPECT_NEAR(low_cfg.low_angle_pitch_u, 0.60, 1e-6);

    const auto bad_style = nav::AutoWoodcuttingConfig::from_json(R"({"route_style":"zigzag"})");
    EXPECT_TRUE(!bad_style.valid);

    const auto bad_pitch = nav::AutoWoodcuttingConfig::from_json(R"({"low_angle_pitch_u":0.05})");
    EXPECT_TRUE(!bad_pitch.valid);
}

void test_postprocess_5class_and_masks() {
    using namespace petit;
    constexpr int gw = 80;
    constexpr int gh = 48;
    constexpr std::size_t hw = static_cast<std::size_t>(gw) * static_cast<std::size_t>(gh);
    std::vector<float> logits(5u * hw, -2.0f);
    // Default background strong everywhere.
    for (std::size_t i = 0; i < hw; ++i) logits[i] = 3.0f;

    // Place white_line at bottom center (y ~ 0.85, x ~ 0.50 -> outside player mask y > 0.808).
    for (int y = 40; y < 46; ++y) {
        for (int x = 38; x < 42; ++x) {
            const std::size_t idx = static_cast<std::size_t>(y) * gw + static_cast<std::size_t>(x);
            logits[0u * hw + idx] = -2.0f;
            logits[1u * hw + idx] = 5.0f; // white_line
        }
    }
    // Place chop_tile inside player cutout (x ~ 0.50, y ~ 0.50) -> should be masked out!
    for (int y = 22; y < 26; ++y) {
        for (int x = 38; x < 42; ++x) {
            const std::size_t idx = static_cast<std::size_t>(y) * gw + static_cast<std::size_t>(x);
            logits[0u * hw + idx] = -2.0f;
            logits[4u * hw + idx] = 5.0f; // chop_tile inside player cutout
        }
    }
    // Place chop_tile on right side inside chop ROI (x ~ 0.68, y ~ 0.75).
    for (int y = 34; y < 38; ++y) {
        for (int x = 52; x < 58; ++x) {
            const std::size_t idx = static_cast<std::size_t>(y) * gw + static_cast<std::size_t>(x);
            logits[0u * hw + idx] = -2.0f;
            logits[4u * hw + idx] = 5.0f;
        }
    }

    const auto res = ChopViewGenSegmenterAI::postprocess_logits(
        logits.data(), gw, gh, 1280, 720, 0.45, 0.50, 0.45, 0.48, /*apply_roi_and_hud=*/true, nullptr);
    EXPECT_TRUE(res.has_value());
    EXPECT_TRUE(res->white_line_px > 0);
    EXPECT_TRUE(res->chop_tile_px > 0);
    // Player cutout center (640, 360) must be zeroed in chop_tile_mask.
    EXPECT_EQ(res->chop_tile_mask.row(360)[640], 0);
}

void test_rail_fit_corner_deadend_and_tiles() {
    using namespace petit;
    Image wl(1280, 720, PixelFormat::Gray8, 0);
    Image soil(1280, 720, PixelFormat::Gray8, 0);
    Image tiles(1280, 720, PixelFormat::Gray8, 0);

    // 1. Straight vertical rail at x=650 from y=585 to y=715 + ready tile on right + approach tile on left.
    fill_rect(wl, 646, 585, 655, 715);
    fill_rect(soil, 600, 585, 700, 715);
    // Split ready tile on right into 2 fragments within merge window (dx=20, dy=0) to verify morph+merge.
    fill_rect(tiles, 790, 535, 830, 565);
    fill_rect(tiles, 845, 537, 885, 565);
    // Approach tile on left at cy ~ 620.
    fill_rect(tiles, 440, 605, 500, 635);

    const LowAngleObs obs1 = analyze_low_angle_masks(wl.view(), soil.view(), tiles.view(), nullptr);
    EXPECT_TRUE(obs1.valid_rail);
    EXPECT_TRUE(obs1.bottom_continues);
    EXPECT_NEAR(obs1.rail_x_at_feet, 650.0, 2.0);
    EXPECT_NEAR(obs1.rail_angle_deg, 0.0, 1.0);
    EXPECT_TRUE(!obs1.dead_end);
    EXPECT_EQ(obs1.branch_side, 0);
    EXPECT_TRUE(obs1.ready_tile.has_value());
    EXPECT_EQ(obs1.ready_tile->side, +1);
    EXPECT_TRUE(obs1.approach_tile.has_value());
    EXPECT_EQ(obs1.approach_tile->side, -1);

    // Verify BackwardChopMemory suppresses re-chopping the ready tile, then forgets after scrolling up.
    BackwardChopMemory mem;
    mem.remember_chopped(*obs1.ready_tile);
    const LowAngleObs obs_after_mem = analyze_low_angle_masks(wl.view(), soil.view(), tiles.view(), &mem);
    EXPECT_TRUE(!obs_after_mem.ready_tile.has_value());
    mem.advance_backward(62.0);
    mem.advance_backward(62.0);
    mem.advance_backward(62.0);
    EXPECT_EQ(mem.size(), 0u);

    // 2. Right 90-degree corner branch (x in [640..960], y in [580..615]).
    Image wl_corner(1280, 720, PixelFormat::Gray8, 0);
    fill_rect(wl_corner, 640, 580, 960, 615);
    const LowAngleObs obs_corner = analyze_low_angle_masks(wl_corner.view(), soil.view(), tiles.view(), nullptr);
    EXPECT_EQ(obs_corner.branch_side, +1);
    EXPECT_EQ(obs_corner.turn_sign, -1);

    // 3. Dead-end: white line stops at y=650, no branch, no bottom soil.
    Image wl_end(1280, 720, PixelFormat::Gray8, 0);
    Image soil_empty(1280, 720, PixelFormat::Gray8, 0);
    fill_rect(wl_end, 635, 590, 645, 650);
    const LowAngleObs obs_end = analyze_low_angle_masks(wl_end.view(), soil_empty.view(), tiles.view(), nullptr);
    EXPECT_TRUE(obs_end.dead_end);
}

void test_classify_low_angle_route_end() {
    using namespace petit;
    auto fill_bgr = [](Image& img, int x0, int y0, int x1, int y1, std::uint8_t b, std::uint8_t g, std::uint8_t r) {
        const int cx0 = std::clamp(x0, 0, img.width());
        const int cy0 = std::clamp(y0, 0, img.height());
        const int cx1 = std::clamp(x1, cx0, img.width());
        const int cy1 = std::clamp(y1, cy0, img.height());
        for (int y = cy0; y < cy1; ++y) {
            std::uint8_t* row = img.row(y);
            for (int x = cx0; x < cx1; ++x) {
                row[x * 3 + 0] = b;
                row[x * 3 + 1] = g;
                row[x * 3 + 2] = r;
            }
        }
    };

    LowAngleObs obs{};
    obs.valid_rail = true;
    obs.rail_x_at_feet = 640.0;
    obs.rail_angle_deg = 0.0;
    obs.wl_y_max = 650;
    obs.dead_end = true;

    // 1. Continuation: pale white stripe at x=[628..652) flanked by darker brown soil shoulders.
    Image frame_cont(1280, 720, PixelFormat::BGR24, 0);
    fill_bgr(frame_cont, 0, 0, 1280, 720, 40, 80, 120); // warm brown soil
    fill_bgr(frame_cont, 628, 678, 652, 720, 225, 225, 225); // pale white stripe
    EXPECT_TRUE(classify_low_angle_route_end(frame_cont.view(), obs) == LowAngleRouteEndKind::Continuation);

    // 2. ClearEnd on uniform green grass.
    Image frame_grass(1280, 720, PixelFormat::BGR24, 0);
    fill_bgr(frame_grass, 0, 0, 1280, 720, 40, 145, 55); // H~56, S~185, V~145
    EXPECT_TRUE(classify_low_angle_route_end(frame_grass.view(), obs) == LowAngleRouteEndKind::ClearEnd);

    // 3. ClearEnd on uniform snow.
    Image frame_snow(1280, 720, PixelFormat::BGR24, 0);
    fill_bgr(frame_snow, 0, 0, 1280, 720, 220, 225, 220); // S~6, V~225
    EXPECT_TRUE(classify_low_angle_route_end(frame_snow.view(), obs) == LowAngleRouteEndKind::ClearEnd);

    // 4. Uncertain when dropped fruits occlude the middle ground band.
    Image frame_occluded(1280, 720, PixelFormat::BGR24, 0);
    fill_bgr(frame_occluded, 0, 0, 1280, 720, 40, 145, 55); // grass
    fill_bgr(frame_occluded, 615, 678, 665, 720, 25, 55, 215); // bright orange/red dropped fruit clutter
    EXPECT_TRUE(classify_low_angle_route_end(frame_occluded.view(), obs) == LowAngleRouteEndKind::Uncertain);

    // 5. Uncertain when rail is missing.
    LowAngleObs no_rail{};
    EXPECT_TRUE(classify_low_angle_route_end(frame_grass.view(), no_rail) == LowAngleRouteEndKind::Uncertain);
}

void test_real_onnx_model_load_if_present() {
    using namespace petit;
    const char* filenames[] = {
        "chop_viewgen_seg.onnx",
        "chop_viewgen_seg_int8.onnx",
    };
    const std::filesystem::path prefixes[] = {
        "resource/resource/model/tree",
        "../resource/resource/model/tree",
        "../../resource/resource/model/tree",
    };
    for (const char* fname : filenames) {
        std::filesystem::path model_path;
        for (const auto& dir : prefixes) {
            const auto candidate = dir / fname;
            if (std::filesystem::exists(candidate)) {
                model_path = candidate;
                break;
            }
        }
        if (model_path.empty()) {
            std::cout << "[INFO] " << fname << " not found in relative paths, skipping live ONNX load.\n";
            continue;
        }
        ChopViewGenSegmenterAI ai;
        std::string err;
        EXPECT_TRUE(ai.load(model_path, 1, &err));
        if (!err.empty()) {
            std::cerr << "[INFO] load err (" << fname << "): " << err << "\n";
        }
        if (ai.ready()) {
            Image dummy(1280, 720, PixelFormat::BGR24, 64);
            const auto seg = ai.segment(dummy.view(), 1280, 720);
            EXPECT_TRUE(seg.has_value());
            if (seg.has_value()) {
                EXPECT_EQ(seg->white_line_mask.width(), 1280);
                EXPECT_EQ(seg->white_line_mask.height(), 720);
                EXPECT_EQ(seg->grid_width, 480);
                EXPECT_EQ(seg->grid_height, 288);
            }
        }
    }
}

} // namespace

int main() {
    test_pitch_u_and_config_parsing();
    test_postprocess_5class_and_masks();
    test_rail_fit_corner_deadend_and_tiles();
    test_classify_low_angle_route_end();
    test_real_onnx_model_load_if_present();
    if (g_failures > 0) {
        std::cerr << "test_chop_viewgen_ai FAILED with " << g_failures << " failure(s)\n";
        return 1;
    }
    std::cout << "test_chop_viewgen_ai PASSED\n";
    return 0;
}
