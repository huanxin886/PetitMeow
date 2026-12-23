#include <cmath>
#include <iostream>
#include <numbers>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/pond.hpp"
#include "../src/tasks/fishing/pond/pond_inner_bank.hpp"
#include "../src/tasks/fishing/pond_water_edge.hpp"

namespace {

using petit::FishShadow;
using petit::Image;
using petit::Point;
using petit::Rect;
using petit::Size;

int g_failed = 0;

void check(bool cond, const char* msg) {
    if (!cond) {
        std::cerr << "[FAIL] " << msg << "\n";
        ++g_failed;
    }
}

Image make_small_water(int w = 320, int h = 180) {
    return Image(w, h, 1);
}

void fill_rect(Image& img, int x0, int y0, int x1, int y1, std::uint8_t val = 255) {
    for (int y = std::max(0, y0); y < std::min(img.height(), y1); ++y) {
        std::uint8_t* row = img.row(y);
        for (int x = std::max(0, x0); x < std::min(img.width(), x1); ++x) {
            row[x] = val;
        }
    }
}

FishShadow make_fish(int cx, int cy, bool gold = false, int area = 900, double contrast = 70.0) {
    FishShadow f{};
    f.cx = cx;
    f.cy = cy;
    f.box = Rect{cx - 30, cy - 20, 60, 40};
    f.area_px_720 = area;
    f.peak_contrast = contrast;
    f.score = 80.0;
    f.is_gold = gold;
    f.from_onnx = true;
    return f;
}

void test_patrol_source_normalization() {
    check(petit::normalize_pond_patrol_source("inner_bank") == "inner_bank",
          "inner_bank normalized");
    check(petit::normalize_pond_patrol_source("InnerBank") == "inner_bank",
          "InnerBank case-insensitive normalized");
    check(petit::normalize_pond_patrol_source("official") == "white_line",
          "official aliases to white_line");
    check(petit::normalize_pond_patrol_source("water_edge") == "water_edge",
          "water_edge normalized");
    check(petit::normalize_pond_patrol_source("unknown_mode").empty(),
          "invalid patrol_source rejected");

    const auto cfg = petit::PondFishingConfig::from_json(R"({"patrol_source":"inner_bank"})");
    check(cfg.error.empty(), "inner_bank json valid");
    check(cfg.patrol_source == "inner_bank", "patrol_source parsed as inner_bank");
}

void test_convex_hull_and_envelope() {
    std::vector<Point> pts = {{0, 0}, {10, 0}, {10, 10}, {0, 10}, {5, 5}, {5, 2}};
    const auto hull = petit::convex_hull_2d(pts);
    check(hull.size() == 4, "convex_hull_2d returns 4 corners for square with interior points");

    // 含局部小凹陷的左侧池塘：凹陷对角 <= 88 应被凸包弦填平。
    Image mask = make_small_water();
    fill_rect(mask, 20, 20, 145, 165, 255);
    fill_rect(mask, 120, 75, 145, 110, 0);  // 25x35 小凹口，对角 ~43 <= 88
    petit::apply_inner_bank_envelope(mask);
    check(mask.row(92)[135] != 0, "local recess inside pond bank is bridged by convex hull chord");
}

void test_inner_bank_cw_ccw_and_divider_rejoin() {
    const petit::CoordMapper mapper(1280, 720);
    const double heading_up = -std::numbers::pi * 0.5;

    // 1. 水在左侧 -> 顺时针 (inward == +1)
    Image water_left = make_small_water();
    fill_rect(water_left, 20, 18, 146, 168, 255);
    petit::InnerBankRoute cw_route;
    const auto cw_plan = cw_route.plan(water_left.view(), mapper, heading_up);
    check(cw_plan.observation.status == petit::RouteStatus::Follow, "CW straight bank follows");
    check(cw_route.inward == 1, "CW latches inward = +1");
    check(std::abs(cw_plan.bearing_deg) < 25.0, "CW straight bank bearing near 0");

    // 2. 水在右侧 -> 逆时针 (inward == -1)
    Image water_right = make_small_water();
    fill_rect(water_right, 174, 18, 300, 168, 255);
    petit::InnerBankRoute ccw_route;
    const auto ccw_plan = ccw_route.plan(water_right.view(), mapper, heading_up);
    check(ccw_plan.observation.status == petit::RouteStatus::Follow, "CCW straight bank follows");
    check(ccw_route.inward == -1, "CCW latches inward = -1");
    check(std::abs(ccw_plan.bearing_deg) < 25.0, "CCW straight bank bearing near 0");

    // 3. 分段双塘窄路岔口：上塘 [20..145, 20..76]，下塘 [20..145, 110..168]，中间 34 格窄路
    Image split_ponds = make_small_water();
    fill_rect(split_ponds, 20, 20, 145, 76, 255);
    fill_rect(split_ponds, 20, 110, 145, 168, 255);
    const auto geom = petit::InnerBankGeometry::build(split_ponds.view(), 1);
    check(geom.has_value(), "split ponds build InnerBankGeometry");
    if (geom.has_value()) {
        check(geom->raw_water.row(92)[120] == 0, "raw water mask stays dry in divider mouth");
        check(geom->steering.row(92)[120] != 0, "steering mask bridges divider mouth");
    }

    // 4. 误入岔路时验证内侧干地并输出 rejoin_dx_720 > 0
    Image in_divider = make_small_water();
    fill_rect(in_divider, 20, 20, 185, 78, 255);
    fill_rect(in_divider, 20, 128, 185, 170, 255);
    petit::InnerBankRoute rejoin_route;
    rejoin_route.inward = 1;
    const auto rplan = rejoin_route.plan(in_divider.view(), mapper, heading_up);
    check(rplan.observation.status == petit::RouteStatus::Lost, "standing inside divider triggers Lost+rejoin");
    check(rplan.rejoin_dx_720 > 0, "verified dry inward strip produces positive rejoin_dx_720");
}

void test_inner_bank_fish_ordering_position_and_memory() {
    const Size fsz{1280, 720};
    Image water_left = make_small_water();
    fill_rect(water_left, 20, 18, 144, 168, 255);

    // 两条鱼都在左侧水域，一条偏下（即将经过），一条偏上（较远）。
    const FishShadow lower_fish = make_fish(450, 440, false);
    const FishShadow upper_fish = make_fish(450, 250, false);
    const FishShadow gold_upper = make_fish(450, 250, true);

    const auto ordered = petit::order_fish_along_inner_bank(
        {upper_fish, lower_fish}, water_left.view(), fsz, 1, "all", 1.0);
    check(ordered.size() == 2 && ordered[0].cy == 440,
          "order_fish_along_inner_bank prioritizes earlier casting point along bank");

    const auto gold_ordered = petit::order_fish_along_inner_bank(
        {lower_fish, gold_upper}, water_left.view(), fsz, 1, "gold_priority", 1.0);
    check(gold_ordered.size() == 2 && gold_ordered[0].is_gold,
          "order_fish_along_inner_bank respects gold_priority");

    // 靠岸钓位计算：远上方鱼影应给出沿岸推进步进，正侧方近鱼可原地抛竿。
    const auto far_pos = petit::compute_inner_bank_position(
        make_fish(430, 200, false), water_left.view(), fsz, 1, 0.0, 0.0, 1.0);
    check(far_pos.has_value() && far_pos->needs_move,
          "compute_inner_bank_position generates safe stride for far fish");

    // 短期记忆与移动补偿匹配
    petit::BankSightings mem;
    const FishShadow passed = make_fish(450, 560, false, 900, 65.0);
    check(mem.remember_passed(passed, 10.0, /*moving=*/false, 1.0),
          "remember_passed accepts trailing high-contrast fish");
    const auto taken = mem.take(15.0);
    check(taken.has_value() && taken->cy == 560, "take returns remembered fish within 15s TTL");
    check(!mem.take(16.0).has_value(), "take clears memory after consumption");

    const FishShadow moved_fish = make_fish(458, 520, false, 920, 62.0);
    const FishShadow wrong_side = make_fish(820, 440, false, 900, 70.0);
    const auto matched = petit::match_fish_on_inner_bank({lower_fish}, {wrong_side, moved_fish}, 1, 1.0);
    check(matched.has_value() && matched->cx == 458,
          "match_fish_on_inner_bank tracks fish along travel direction and rejects cross-water jump");

    // 双鱼相对矢量匹配
    const FishShadow f1 = make_fish(420, 320, false);
    const FishShadow f2 = make_fish(480, 460, false);
    // 镜头整体平移 (+40, -30)
    const FishShadow p1 = make_fish(460, 290, false);
    const FishShadow p2 = make_fish(520, 430, false);
    const auto paired = petit::select_paired_inner_bank_fish({p2, p1}, f1, f2);
    check(paired.has_value() && paired->cx == 460 && paired->cy == 290,
          "select_paired_inner_bank_fish preserves target under camera pan");
}

void test_pr900_shore_face_turn_before_early_exit() {
    const Size fsz{1280, 720};
    const Point feet{640, 450};

    // 1. 已贴近右岸（80px <= 95px）且鱼影在右上方 -> 触发 0.10s 朝水面转身
    Image wm_right = make_small_water();
    fill_rect(wm_right, 180, 35, 310, 155, 255);  // x=720px (80px to the right of feet x=640)
    const Point oblique_fish{820, 280};
    const auto plan_right = petit::detail::plan_pond_shore_face_turn(feet, oblique_fish, wm_right.view(), fsz, 1.0);
    check(plan_right.already_at_edge, "#900 detects already_at_edge on right bank (80px <= 95px)");
    check(plan_right.needs_face_turn, "#900 triggers face turn for lateral fish");
    check(std::abs(plan_right.turn_pulse_s - petit::detail::kShoreFaceTurnPulseS) < 1e-6,
          "#900 turn pulse is 0.10s");
    check(plan_right.approach.right, "#900 turns right toward water");

    // 2. 已贴近正前岸（60px <= 95px）且鱼影在正前方 -> 0 按键直接早退
    Image wm_front = make_small_water();
    fill_rect(wm_front, 120, 30, 200, 98, 255);  // y<=392px (~58px ahead of feet y=450)
    const Point front_fish{650, 250};
    const auto plan_front = petit::detail::plan_pond_shore_face_turn(feet, front_fish, wm_front.view(), fsz, 1.0);
    check(plan_front.already_at_edge, "#900 detects already_at_edge on front bank");
    check(!plan_front.needs_face_turn && plan_front.turn_pulse_s == 0.0,
          "#900 performs 0-key early exit when target is straight ahead");

    // 3. 离岸较远（160px > 95px）-> 不触发贴岸早退转身
    Image wm_far = make_small_water();
    fill_rect(wm_far, 200, 35, 310, 155, 255);  // x=800px (160px right of feet)
    const auto plan_far = petit::detail::plan_pond_shore_face_turn(feet, oblique_fish, wm_far.view(), fsz, 1.0);
    check(!plan_far.already_at_edge && !plan_far.needs_face_turn,
          "#900 does not trigger early-exit turn when far from bank");

    // 4. 有效水掩膜但 260px 内无水（纯陆地）-> 不误触 already_close_no_mask
    Image wm_dry = make_small_water();
    const Point close_side_fish{780, 440};  // 140px <= 260px
    const auto plan_dry = petit::detail::plan_pond_shore_face_turn(feet, close_side_fish, wm_dry.view(), fsz, 1.0);
    check(!plan_dry.already_close_no_mask && !plan_dry.needs_face_turn,
          "#900 does not treat valid dry mask as no-mask close fish");

    // 5. 空掩膜且侧方近鱼（<= 260px）-> 触发 already_close_no_mask + 0.10s 转身
    const auto plan_nomask =
        petit::detail::plan_pond_shore_face_turn(feet, close_side_fish, petit::ImageView{}, fsz, 1.0);
    check(plan_nomask.already_close_no_mask && plan_nomask.needs_face_turn,
          "#900 triggers face turn when mask is absent and lateral fish is within 260px");
}

void test_audit_regressions() {
    // 1. screen_xy_720 镜像对称性（inward = -1 按 kGridW - 1 镜像，不越界到 1280）
    petit::InnerBankGeometry g_left{};
    g_left.inward = 1;
    petit::InnerBankGeometry g_right{};
    g_right.inward = -1;
    const Point p_edge = g_right.screen_xy_720(Point{0, 100});
    check(p_edge.x == 319 * 4 && p_edge.x < 1280,
          "screen_xy_720 mirrors x=0 to 319*4 (<1280) for inward=-1");
    const Point p_l = g_left.screen_xy_720(Point{120, 90});
    const Point p_r = g_right.screen_xy_720(Point{120, 90});
    check(p_l.x + p_r.x == 319 * 4, "screen_xy_720 left/right mirror sums to 319*4");

    // 2. InnerBankDivider::bridge 空掩膜保护与斜岔路逐行插值
    petit::InnerBankDivider sloped{60, 120, 100, 140};
    Image empty_img;
    sloped.bridge(empty_img);  // must not crash or UB
    Image mask = make_small_water();
    sloped.bridge(mask);
    check(mask.row(60)[100] != 0 && mask.row(60)[125] == 0,
          "sloped divider bridge respects upper_lip at top row");
    check(mask.row(120)[140] != 0 && mask.row(120)[145] == 0,
          "sloped divider bridge interpolates to lower_lip at bottom row");
}

void test_run88_pre_cast_shore_approach() {
    const Size fsz{1280, 720};
    const Point feet{640, 450};

    // 1. 角色踩在内陆棕砖（左岸水面距脚 96px > 58px），鱼影在左上方 -> 必须垂直向左迈步贴上临水石坎
    Image wm_inland = make_small_water();
    fill_rect(wm_inland, 10, 35, 136, 155, 255);  // x<=544px -> 距脚 96px
    const Point left_fish{380, 310};
    const auto p_inland = petit::detail::plan_pond_pre_cast_shore_approach(
        feet, left_fish, wm_inland.view(), fsz, 1.0, std::numbers::pi, 58.0, 36.0);
    check(p_inland.needs_step, "Run88: inland stance (96px > 58px) triggers shore approach step");
    check(p_inland.shore_dist_px_720.has_value() && *p_inland.shore_dist_px_720 > 80.0,
          "Run88: measures accurate shore distance >80px");
    check(std::cos(p_inland.step_angle - std::numbers::pi) > 0.85,
          "Run88: steps straight left toward water curb (pi rad)");
    check(p_inland.step_dur_s >= 0.14 && p_inland.step_dur_s <= 0.44,
          "Run88: step duration bounded in [0.14, 0.44]s");

    // 2. 角色已踩上临水白石坎（距水面 36px <= 58px）-> 0 步零开销直抛
    Image wm_curb = make_small_water();
    fill_rect(wm_curb, 10, 35, 151, 155, 255);  // x<=604px -> 距脚 36px
    const auto p_curb = petit::detail::plan_pond_pre_cast_shore_approach(
        feet, left_fish, wm_curb.view(), fsz, 1.0, std::numbers::pi, 58.0, 36.0);
    check(!p_curb.needs_step, "Run88: already on curb (36px <= 58px) skips shore step");

    // 3. 热更新将 trigger 设为 0.0 -> 禁用靠岸步进
    const auto p_off = petit::detail::plan_pond_pre_cast_shore_approach(
        feet, left_fish, wm_inland.view(), fsz, 1.0, std::numbers::pi, 0.0, 36.0);
    check(!p_off.needs_step, "Run88: trigger=0 disables shore approach via hot tuning");
}

}  // namespace

int main() {
    test_patrol_source_normalization();
    test_convex_hull_and_envelope();
    test_inner_bank_cw_ccw_and_divider_rejoin();
    test_inner_bank_fish_ordering_position_and_memory();
    test_pr900_shore_face_turn_before_early_exit();
    test_audit_regressions();
    test_run88_pre_cast_shore_approach();
    if (g_failed == 0) {
        std::cout << "test_pond_inner_bank: ALL PASSED\n";
        return 0;
    }
    std::cerr << "test_pond_inner_bank: " << g_failed << " FAILED\n";
    return 1;
}
