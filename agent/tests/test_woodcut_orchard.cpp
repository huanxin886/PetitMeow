#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

#include "petit/nav/task_nav_actions.hpp"
#include "petit/nav/woodcut_orchard.hpp"

#define REQUIRE(cond)                                                                           \
    do {                                                                                        \
        if (!(cond)) {                                                                          \
            std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " (" << #cond << ")\n";   \
            std::exit(1);                                                                       \
        }                                                                                       \
    } while (0)
#ifdef assert
#undef assert
#endif
#define assert(cond) REQUIRE(cond)

using namespace petit;
using namespace petit::nav;

namespace {

Image make_grass_atlas(int w, int h) {
    Image img(w, h, 3);
    for (int y = 0; y < h; ++y) {
        std::uint8_t* row = img.row(y);
        for (int x = 0; x < w; ++x) {
            // Walkable bright green grass in BGR: (B=40, G=150, R=60)
            row[x * 3 + 0] = 40;
            row[x * 3 + 1] = 150;
            row[x * 3 + 2] = 60;
        }
    }
    return img;
}

void test_selection_parse_and_validate() {
    std::string err;
    const auto ok = OrchardSelection::parse("a1b2c3d4e5f6|100,200;140,200;100,240|120,220", &err);
    assert(ok.has_value());
    assert(ok->version == "a1b2c3d4e5f6");
    assert(ok->trees.size() == 3);
    assert(ok->blocked.size() == 1);
    assert(ok->encode() == "a1b2c3d4e5f6|100,200;140,200;100,240|120,220");

    // Empty blocked list is valid
    const auto ok_no_blocked = OrchardSelection::parse("0123456789ab|100,200|", &err);
    assert(ok_no_blocked.has_value());
    assert(ok_no_blocked->blocked.empty());

    // Invalid version (uppercase / wrong length)
    assert(!OrchardSelection::parse("A1B2C3D4E5F6|100,200|", &err).has_value());
    assert(!OrchardSelection::parse("a1b2c3|100,200|", &err).has_value());

    // Too close trees (< 16px)
    assert(!OrchardSelection::parse("a1b2c3d4e5f6|100,200;108,200|", &err).has_value());

    // Out of bounds (including tree foot y + 15 >= 2320)
    assert(!OrchardSelection::parse("a1b2c3d4e5f6|3328,200|", &err).has_value());
    assert(!OrchardSelection::parse("a1b2c3d4e5f6|-1,200|", &err).has_value());
    assert(!OrchardSelection::parse("a1b2c3d4e5f6|100,2305|", &err).has_value());
    assert(OrchardSelection::parse("a1b2c3d4e5f6|100,2304|", &err).has_value());

    // > 64 trees rejected
    std::string too_many = "a1b2c3d4e5f6|";
    for (int i = 0; i < 65; ++i) {
        if (i > 0) too_many += ';';
        too_many += std::to_string(20 + i * 30) + ",100";
    }
    too_many += "|";
    assert(!OrchardSelection::parse(too_many, &err).has_value());
    std::cout << "[PASS] test_selection_parse_and_validate\n";
}

void test_terrain_blocked_and_dijkstra() {
    Image atlas = make_grass_atlas(600, 400);
    // Paint a water river barrier at x in [240, 270), y in [0, 300) -> B > G + 18
    for (int y = 0; y < 300; ++y) {
        std::uint8_t* row = atlas.row(y);
        for (int x = 240; x < 270; ++x) {
            row[x * 3 + 0] = 220;
            row[x * 3 + 1] = 120;
            row[x * 3 + 2] = 40;
        }
    }

    OrchardSelection sel;
    sel.version = "deadbeefcafe";
    sel.trees = {{120, 120}, {360, 120}};
    sel.blocked = {{180, 180}};

    OrchardTerrain terrain;
    std::string err;
    assert(terrain.build_from_atlas(atlas.view(), sel, &err));
    assert(!terrain.is_walkable({180, 180}, false));
    assert(!terrain.clear_segment({120, 135}, {360, 135}, false)); // blocked by river

    OrchardRoute route = OrchardRoute::from_selection(sel, kOrchardHeadingNorth);
    const auto plan = terrain.next_stop({108, 135}, route.trees[1], route.trees, route.spacing, false);
    assert(plan.reachable);
    assert(plan.path.size() > 10);
    // Path must route around river (y >= 300)
    bool went_south = false;
    for (const auto& p : plan.path) {
        if (p.y >= 295.0) went_south = true;
    }
    assert(went_south);

    // Reject selection if a tree foot falls inside a blocked zone
    OrchardSelection bad_sel = sel;
    bad_sel.blocked.push_back({120, 135});
    OrchardTerrain bad_terrain;
    assert(!bad_terrain.build_from_atlas(atlas.view(), bad_sel, &err));
    std::cout << "[PASS] test_terrain_blocked_and_dijkstra\n";
}

void test_motion_history_and_route_successor() {
    OrchardMotionHistory hist;
    // Simulate +0.15 rad yaw bias and 1.2x gain on x, 0.8x gain on y across cardinal moves
    const double yaw = 0.15;
    const double c = std::cos(yaw);
    const double s = std::sin(yaw);
    const std::vector<std::pair<double, double>> cmds = {
        {20.0, 0.0}, {0.0, 20.0}, {-20.0, 0.0}, {0.0, -20.0}, {20.0, 0.0}, {0.0, 20.0},
    };
    for (const auto& [cx, cy] : cmds) {
        const double gx = cx * 1.2;
        const double gy = cy * 0.8;
        const double mx = gx * c - gy * s;
        const double my = gx * s + gy * c;
        hist.record(cx, cy, mx, my);
    }
    assert(hist.size() == 6);
    assert(std::abs(hist.yaw_offset_rad() - yaw) < 0.05);
    assert(std::abs(hist.gain_x() - 1.2) < 0.08);
    assert(std::abs(hist.gain_y() - 0.8) < 0.08);
    const auto comp = hist.compensate(20.0, 0.0);
    assert(comp.x < 20.0);

    // Successor priority: same-column adjacent along heading first
    Image atlas = make_grass_atlas(600, 400);
    OrchardSelection sel;
    sel.version = "0123456789ab";
    sel.trees = {
        {200, 200}, // 0: current
        {202, 165}, // 1: same-col north (dy = -35)
        {201, 235}, // 2: same-col south (dy = +35)
        {240, 200}, // 3: across-col east (dx = +40)
    };
    OrchardTerrain terrain;
    std::string err;
    assert(terrain.build_from_atlas(atlas.view(), sel, &err));

    OrchardRoute north_route = OrchardRoute::from_selection(sel, kOrchardHeadingNorth);
    std::vector<bool> done(4, false);
    done[0] = true;
    const auto next_n = north_route.select_successor(0, done, terrain);
    assert(next_n.has_value() && *next_n == 1);

    OrchardRoute south_route = OrchardRoute::from_selection(sel, kOrchardHeadingSouth);
    const auto next_s = south_route.select_successor(0, done, terrain);
    assert(next_s.has_value() && *next_s == 2);

    // Stall detour test
    const auto detour = north_route.plan_step({150, 215}, north_route.trees[0], terrain, true);
    assert(detour.kind == OrchardStepDirective::Kind::Detour);
    std::cout << "[PASS] test_motion_history_and_route_successor\n";
}

void test_receipts_and_attempt_statuses() {
    assert(orchard_wood_names().size() == 8);
    assert(is_orchard_wood_name("获得 银杏木 x2"));
    assert(is_orchard_wood_name("龙血树木"));
    assert(!is_orchard_wood_name("苹果"));

    // 2-frame stability + dedup + page-left reset
    OrchardReceipts receipts;
    Image roi_a(64, 32, 3);
    Image roi_b(64, 32, 3);
    for (int y = 0; y < 32; ++y) {
        for (int x = 0; x < 64; ++x) {
            const std::uint8_t va = static_cast<std::uint8_t>((x * 4) % 256);
            const std::uint8_t vb = static_cast<std::uint8_t>(255 - ((y * 8) % 256));
            roi_a.row(y)[x * 3 + 0] = va;
            roi_a.row(y)[x * 3 + 1] = va;
            roi_a.row(y)[x * 3 + 2] = va;
            roi_b.row(y)[x * 3 + 0] = vb;
            roi_b.row(y)[x * 3 + 1] = vb;
            roi_b.row(y)[x * 3 + 2] = vb;
        }
    }
    const std::vector<OrchardWoodRow> r1 = {{"杉木", 2}};
    assert(receipts.observe(r1, roi_a.view()).empty()); // frame 1: not yet stable
    auto added2 = receipts.observe(r1, roi_a.view());   // frame 2: stable -> credited
    assert(added2.size() == 1 && added2[0].name == "杉木" && added2[0].count == 2);
    assert(receipts.observe(r1, roi_a.view()).empty()); // frame 3: already credited

    // Page left (different visual pattern -> NCC < 0.52) clears previous_rows_ too:
    // frame 1 of new page must NOT immediately credit; frame 2 confirms and credits.
    assert(receipts.observe(r1, roi_b.view()).empty());
    assert(receipts.observe(r1, roi_b.view()).size() == 1);
    assert(receipts.total_credited() == 4);

    // NCC: flat vs textured must return 0.0 (not 1.0); flat vs same-flat returns 1.0
    const std::vector<std::uint8_t> flat_dark(64, 20);
    const std::vector<std::uint8_t> flat_bright(64, 200);
    std::vector<std::uint8_t> textured(64, 0);
    for (std::size_t i = 0; i < 64; ++i) textured[i] = static_cast<std::uint8_t>(i * 3);
    assert(OrchardReceipts::normalized_cross_correlation(flat_dark, textured) == 0.0);
    assert(OrchardReceipts::normalized_cross_correlation(flat_dark, flat_bright) == 0.0);
    assert(OrchardReceipts::normalized_cross_correlation(flat_dark, flat_dark) == 1.0);

    // Settle after 3 blank frames + >= 4.25s
    assert(!receipts.settled(5.0));
    (void)receipts.observe({});
    (void)receipts.observe({});
    (void)receipts.observe({});
    assert(receipts.settled(4.30));

    // Attempt statuses
    OrchardAttempt a_unconf{3, {3, 3}, 0, 0};
    assert(a_unconf.status() == "unconfirmed");

    OrchardAttempt a_norec{3, {3, 2, 1}, 0, 0};
    assert(a_norec.hit() && !a_norec.confirmed() && a_norec.status() == "no_receipt");

    OrchardAttempt a_part{3, {3, 1}, 1, 0};
    assert(a_part.confirmed() && a_part.status() == "partial");

    OrchardAttempt a_ver{3, {3, 2, 1, 0}, 2, 1};
    assert(a_ver.confirmed() && a_ver.status() == "verified");

    OrchardHarvestLog log;
    log.record(0, a_ver, {{"杉木", 3}});
    log.record(1, a_part, {{"原木", 1}});
    const auto sum = log.summary();
    assert(sum.verified == 1 && sum.partial == 1 && sum.total_wood == 4);
    std::cout << "[PASS] test_receipts_and_attempt_statuses\n";
}

void test_ledger_persistence_and_zero_pii() {
    // Raw 9-digit UID must NEVER survive sanitize_account_hash; arbitrary/truncated strings map to "default"
    const std::string sanitized = OrchardLedger::sanitize_account_hash("123456789");
    assert(sanitized.rfind("acct_", 0) == 0);
    assert(sanitized.find("123456789") == std::string::npos);
    assert(OrchardLedger::sanitize_account_hash("acct_0123456789abcdef") == "acct_0123456789abcdef");
    assert(OrchardLedger::sanitize_account_hash("12345678") == "default");
    assert(OrchardLedger::sanitize_account_hash("raw_user_name") == "default");
    assert(OrchardLedger::sanitize_account_hash("acct_ABCDEF0123456789") == "default");

    const auto tmp_dir = std::filesystem::temp_directory_path() / "petit_test_orchard_ledger";
    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);
    const auto path = OrchardLedger::ledger_file_path(tmp_dir, "acct_abcdef0123456789");

    OrchardLedger l1;
    l1.day_key = "2026-12-20";
    l1.account_hash = "acct_abcdef0123456789";
    assert(l1.reserve_tree({100, 200}, 3) == 3);
    // Radius < 12px matches same key
    assert(l1.find_matching_key({105, 204}).has_value());
    l1.set_return({100, 200}, "tok1", 1);
    // 1 hit yielding 2 wood decrements reserved hits by 1 (3 -> 2), NOT by wood count (2)
    l1.record_result({100, 200}, "tok1", "verified", 2, 1);
    assert(l1.reserve_tree({100, 200}, 3) == 2);
    // Remaining 2 hits exhaust the tree (2 -> 0)
    l1.record_result({100, 200}, "tok1", "verified", 4, 2);
    assert(l1.save_to_file(path));

    OrchardLedger l2;
    assert(l2.load_from_file(path, "2026-12-20"));
    assert(l2.reserve_tree({104, 203}, 3) == 0);
    assert(l2.results.size() == 1 && l2.results.begin()->second.status == "verified");

    // Different day resets ledger cleanly
    OrchardLedger l3;
    assert(!l3.load_from_file(path, "2026-12-21"));
    assert(l3.trees.empty());

    std::filesystem::remove_all(tmp_dir, ec);
    std::cout << "[PASS] test_ledger_persistence_and_zero_pii\n";
}

void test_config_from_json_orchard() {
    const auto c1 = AutoWoodcuttingConfig::from_json(
        R"({"route_style":"orchard_select","orchard_code":"a1b2c3d4e5f6|100,200|","orchard_heading":"south","orchard_fast":true})");
    assert(c1.valid);
    assert(c1.route_style == "orchard_select");
    assert(c1.orchard_code == "a1b2c3d4e5f6|100,200|");
    assert(c1.orchard_heading == "south");
    assert(c1.orchard_fast);

    const auto c_bad_fast = AutoWoodcuttingConfig::from_json(
        R"({"route_style":"orchard_select","orchard_fast":"yes"})");
    assert(!c_bad_fast.valid);

    const auto c_bad = AutoWoodcuttingConfig::from_json(
        R"({"route_style":"orchard_select","orchard_heading":"east"})");
    assert(!c_bad.valid);

    const auto c_bad_code = AutoWoodcuttingConfig::from_json(
        R"({"route_style":"orchard_select","orchard_code":"not_a_valid_code"})");
    assert(!c_bad_code.valid);
    std::cout << "[PASS] test_config_from_json_orchard\n";
}

void test_pr1128_unselected_obstacles_and_pr957_fast_lane() {
    const auto tmp_dir = std::filesystem::temp_directory_path() / "petit_test_orchard_c6";
    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);

    const std::string ver = "0123456789ab";
    const std::vector<OrchardPoint> candidates = {{200, 120}, {200, 156}, {200, 192}};
    REQUIRE(OrchardSelection::save_candidates(tmp_dir, ver, candidates));

    const auto sel = OrchardSelection::parse("0123456789ab|200,120;200,192|");
    REQUIRE(sel.has_value());
    std::string err;
    const auto obs = sel->load_obstacles(tmp_dir, &err);
    REQUIRE(obs.has_value());
    REQUIRE(obs->size() == 1);
    REQUIRE(std::abs((*obs)[0].y - 156.0) < 1e-6);

    // Build flat green atlas and verify unselected middle trunk blocks grid_mask but stays walkable on floor_mask
    Image atlas(420, 320, PixelFormat::BGR24, 0);
    for (int y = 0; y < atlas.height(); ++y) {
        std::uint8_t* row = atlas.row(y);
        for (int x = 0; x < atlas.width(); ++x) {
            row[x * 3 + 0] = 30;
            row[x * 3 + 1] = 140;
            row[x * 3 + 2] = 50;
        }
    }
    OrchardTerrain terrain;
    REQUIRE(terrain.build_from_atlas(atlas.view(), *sel, &err, *obs));
    const OrchardPoint mid_foot = OrchardPoint{200, 156}.tree_foot();
    const auto [mgx, mgy] = terrain.to_grid(mid_foot);
    REQUIRE(terrain.is_floor(mgx, mgy));
    REQUIRE(!terrain.is_walkable_cell(mgx, mgy, false));

    // Route includes obstacle_trees for avoidance without making them targets
    OrchardRoute route = OrchardRoute::from_selection(*sel, kOrchardHeadingNorth, *obs);
    REQUIRE(route.trees.size() == 2);
    REQUIRE(route.obstacle_trees.size() == 1);
    REQUIRE(!OrchardTerrain::clear_of_neighbours(mid_foot, route.trees[0], route.all_trees_with_obstacles()));

    // plan_step must pass all_trees_with_obstacles() into terrain.next_stop so unselected obstacles
    // covering the target's stand side are never ignored.
    {
        const auto sel_one = OrchardSelection::parse("0123456789ab|200,120|");
        REQUIRE(sel_one.has_value());
        const std::vector<OrchardPoint> ring_obs = {
            {188, 120}, {168, 120}, {172, 108}, {172, 132}, {192, 102}, {192, 138},
        };
        OrchardTerrain terrain_no_obs;
        REQUIRE(terrain_no_obs.build_from_atlas(atlas.view(), *sel_one, &err));
        OrchardRoute route_with_obs = OrchardRoute::from_selection(*sel_one, kOrchardHeadingNorth, ring_obs);
        const OrchardStepDirective step =
            route_with_obs.plan_step({130, 135}, route_with_obs.trees[0], terrain_no_obs, false);
        REQUIRE(step.kind == OrchardStepDirective::Kind::Blocked);
    }

    // Fast column travel: same-column regular pair (200,192) -> (200,156) when clear and wood_received=true
    const auto sel_adj = OrchardSelection::parse("0123456789ab|200,156;200,192|");
    REQUIRE(sel_adj.has_value());
    OrchardTerrain terrain_adj;
    REQUIRE(terrain_adj.build_from_atlas(atlas.view(), *sel_adj, &err));
    OrchardRoute route_adj = OrchardRoute::from_selection(*sel_adj, kOrchardHeadingNorth);
    const OrchardPoint start_stand = route_adj.trees[1].stand(kOrchardDefaultSpacing);
    // Without wood receipt -> no fast lane
    REQUIRE(!route_adj.plan_fast_lane_step(1, 0, start_stand, terrain_adj, false).has_value());
    // With wood receipt -> valid fast lane step <= 1100ms
    const auto lane = route_adj.plan_fast_lane_step(1, 0, start_stand, terrain_adj, true);
    REQUIRE(lane.has_value());
    REQUIRE(lane->target_index == 0);
    REQUIRE(lane->direction == kOrchardHeadingNorth);
    REQUIRE(lane->duration_ms >= 180 && lane->duration_ms <= 1100);

    std::filesystem::remove_all(tmp_dir, ec);
    std::cout << "[PASS] test_pr1128_unselected_obstacles_and_pr957_fast_lane\n";
}

void test_pr1131_and_pr860_helpers() {
    // 1. Map notice banner detection (PR #1131)
    Image clear_map(1280, 720, PixelFormat::BGR24, 0);
    for (int y = 0; y < clear_map.height(); ++y) {
        std::uint8_t* row = clear_map.row(y);
        for (int x = 0; x < clear_map.width(); ++x) {
            row[x * 3 + 0] = 35;
            row[x * 3 + 1] = 120;
            row[x * 3 + 2] = 55;
        }
    }
    REQUIRE(!orchard_map_notice_visible(clear_map.view()));
    Image notice_map = Image::from_view(clear_map.view());
    for (int y = 148; y < 252; ++y) {
        std::uint8_t* row = notice_map.row(y);
        for (int x = 874; x < 1171; ++x) {
            row[x * 3 + 0] = 218;
            row[x * 3 + 1] = 230;
            row[x * 3 + 2] = 235;
        }
    }
    REQUIRE(orchard_map_notice_visible(notice_map.view()));

    // 2. Repeated path loop detection (PR #1131)
    REQUIRE(!orchard_repeats_path({{653, 244}, {658, 249}, {652, 244}}));
    REQUIRE(orchard_repeats_path({{653, 244}, {658, 249}, {652, 244}, {659, 250}, {653, 244}}));

    // 3. Short-step landing verification (PR #1131)
    Image atlas(420, 320, PixelFormat::BGR24, 0);
    for (int y = 0; y < atlas.height(); ++y) {
        std::uint8_t* row = atlas.row(y);
        for (int x = 0; x < atlas.width(); ++x) {
            row[x * 3 + 0] = 30;
            row[x * 3 + 1] = 140;
            row[x * 3 + 2] = 50;
        }
    }
    const auto sel = OrchardSelection::parse("0123456789ab|200,156|");
    OrchardTerrain terrain;
    REQUIRE(terrain.build_from_atlas(atlas.view(), *sel));
    OrchardRoute route = OrchardRoute::from_selection(*sel, kOrchardHeadingNorth);
    const OrchardPoint s{186, 224};
    const OrchardPoint g{186, 185};
    REQUIRE(route.correctable_landing(s, g, {186, 219}, terrain));  // forward 5px
    REQUIRE(!route.correctable_landing(s, g, {186, 222}, terrain)); // too short (2px < 4px)
    REQUIRE(!route.correctable_landing(s, g, {186, 230}, terrain)); // backward

    // 4. Low-light orange center & outlined nameplate (PR #860)
    Image arrow_img(64, 64, PixelFormat::BGR24, 0);
    for (int y = 28; y <= 36; ++y) {
        std::uint8_t* row = arrow_img.row(y);
        for (int x = 28; x <= 36; ++x) {
            row[x * 3 + 0] = 20;  // B
            row[x * 3 + 1] = 110; // G
            row[x * 3 + 2] = 190; // R
        }
    }
    REQUIRE(orchard_has_orange_center(arrow_img.view(), 32, 32));
    REQUIRE(!orchard_has_orange_center(arrow_img.view(), 5, 5));

    // Light plaza background with a dark-outlined white nameplate band at (600..660, 200..214)
    Image plaza(1280, 720, PixelFormat::BGR24, 0);
    for (int y = 0; y < plaza.height(); ++y) {
        std::uint8_t* row = plaza.row(y);
        for (int x = 0; x < plaza.width(); ++x) {
            row[x * 3 + 0] = 210;
            row[x * 3 + 1] = 210;
            row[x * 3 + 2] = 210;
        }
    }
    // Dark outline box + thin bright strokes (width 2px each) so 1x15 horizontal top-hat >= 55
    for (int y = 200; y < 214; ++y) {
        std::uint8_t* row = plaza.row(y);
        for (int x = 600; x < 656; ++x) {
            const bool stroke = ((x - 600) % 6 < 2) && (y >= 202 && y < 212);
            const std::uint8_t v = stroke ? 245 : 60;
            row[x * 3 + 0] = v;
            row[x * 3 + 1] = v;
            row[x * 3 + 2] = v;
        }
    }
    const auto plates = orchard_outlined_nameplates(plaza.view());
    REQUIRE(!plates.empty());
    std::cout << "[PASS] test_pr1131_and_pr860_helpers\n";
}

} // namespace

int main() {
    test_selection_parse_and_validate();
    test_terrain_blocked_and_dijkstra();
    test_motion_history_and_route_successor();
    test_receipts_and_attempt_statuses();
    test_ledger_persistence_and_zero_pii();
    test_config_from_json_orchard();
    test_pr1128_unselected_obstacles_and_pr957_fast_lane();
    test_pr1131_and_pr860_helpers();
    std::cout << "ALL test_woodcut_orchard PASSED\n";
    return 0;
}
