#include <cmath>
#include <iostream>
#include <numbers>

#include "petit/coord_mapper.hpp"
#include "petit/pond.hpp"
#include "pond_water_edge.hpp"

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

}  // namespace

int main() {
    test_patrol_source_config_and_tuning_isolation();
    test_water_edge_ribbon_and_side();
    test_observe_water_edge_route_and_uturn();
    if (g_failed == 0) {
        std::cout << "[PASS] test_pond_water_edge\n";
        return 0;
    }
    std::cerr << "[FAIL] test_pond_water_edge: " << g_failed << " assertion(s) failed\n";
    return 1;
}
