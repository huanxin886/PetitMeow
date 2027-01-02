#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <optional>
#include <string>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/json_lite.hpp"
#include "petit/task_woodcut_pickup.hpp"
#include "petit/tasks.hpp"
#include "petit/touch_guard.hpp"
#include "../src/tasks/woodcutting/woodcut_low_angle.hpp"
#include "../src/tasks/woodcutting/woodcut_wl_hooks.hpp"

using namespace petit;
using namespace petit::nav;

namespace {

int g_failures = 0;

#define EXPECT_TRUE(cond)                                                                      \
    do {                                                                                       \
        if (!(cond)) {                                                                         \
            std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " EXPECT_TRUE(" << #cond \
                      << ")\n";                                                                \
            ++g_failures;                                                                      \
        }                                                                                      \
    } while (0)

#define EXPECT_FALSE(cond) EXPECT_TRUE(!(cond))

#define EXPECT_EQ(a, b)                                                                        \
    do {                                                                                       \
        const auto _a = (a);                                                                   \
        const auto _b = (b);                                                                   \
        if (!(_a == _b)) {                                                                     \
            std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " EXPECT_EQ(" << #a      \
                      << ", " << #b << ")\n";                                                  \
            ++g_failures;                                                                      \
        }                                                                                      \
    } while (0)

#define EXPECT_NEAR(a, b, eps)                                                                 \
    do {                                                                                       \
        const double _a = static_cast<double>(a);                                              \
        const double _b = static_cast<double>(b);                                              \
        if (std::abs(_a - _b) > (eps)) {                                                       \
            std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " EXPECT_NEAR(" << #a    \
                      << ", " << #b << ", " << (eps) << ") got " << _a << " vs " << _b << "\n";\
            ++g_failures;                                                                      \
        }                                                                                      \
    } while (0)

class FakeClock final : public IClock {
public:
    double now_s() const override { return t_; }
    void sleep_s(double s) override { t_ += std::max(0.0, s); }
    double t_ = 100.0;
};

class CountingTouchBackend final : public ITouchBackend {
public:
    bool touch_down(int, int, int, int) override {
        ++events;
        return true;
    }
    bool touch_move(int, int, int, int) override {
        ++events;
        return true;
    }
    bool touch_up(int) override {
        ++events;
        return true;
    }
    bool click(int, int, int, int) override {
        ++events;
        return true;
    }
    bool swipe(int, int, int, int, int, int, int) override {
        ++events;
        return true;
    }
    int events = 0;
};

class BlankFrameSource final : public IFrameSource {
public:
    Result<Image> capture() override {
        return Result<Image>::success(Image(1280, 720, 3, 0));
    }
};

Image make_textured_ground(std::uint32_t seed, int shift_x = 0, int shift_y = 0) {
    Image img(1280, 720, 3, 0);
    auto hash_u8 = [&](int x, int y) -> std::uint8_t {
        const std::uint32_t ux = static_cast<std::uint32_t>((x - shift_x) / 8 + 4096);
        const std::uint32_t uy = static_cast<std::uint32_t>((y - shift_y) / 8 + 4096);
        std::uint32_t h = seed ^ (ux * 374761393u) ^ (uy * 668265263u);
        h = (h ^ (h >> 13u)) * 1274126177u;
        return static_cast<std::uint8_t>(40u + ((h >> 16u) % 180u));
    };
    for (int y = 0; y < 720; ++y) {
        std::uint8_t* row = img.row(y);
        for (int x = 0; x < 1280; ++x) {
            const std::uint8_t v = hash_u8(x, y);
            row[x * 3 + 0] = v;
            row[x * 3 + 1] = v;
            row[x * 3 + 2] = v;
        }
    }
    return img;
}

void test_drop_pickup_tracker_two_lap_no_more_drops() {
    // 校验全部上游 PR #1713 精确常量。
    EXPECT_NEAR(DropPickupTracker::kHoldSettleS, 0.14, 1e-9);
    EXPECT_NEAR(DropPickupTracker::kKeysAgainS, 0.80, 1e-9);
    EXPECT_NEAR(DropPickupTracker::kOtherSideTapS, 0.10, 1e-9);
    EXPECT_NEAR(DropPickupTracker::kPromptShowsS, 0.45, 1e-9);
    EXPECT_EQ(DropPickupTracker::kBlockedLooks, 30);
    EXPECT_NEAR(DropPickupTracker::kBlockedCells, 2.0, 1e-9);
    EXPECT_NEAR(DropPickupTracker::kJustStartedCells, 3.0, 1e-9);
    EXPECT_NEAR(DropPickupTracker::kSameLapCells, 10.0, 1e-9);
    EXPECT_NEAR(DropPickupTracker::kLongestCells, 3000.0, 1e-9);
    EXPECT_EQ(DropPickupTracker::kDropNameRoi, (Rect{440, 250, 390, 400}));
    EXPECT_EQ(DropPickupTracker::kDropNameTipPx, 18);
    EXPECT_EQ(DropPickupTracker::kSpotHolds, 3);
    EXPECT_EQ(DropPickupTracker::kStayHolds, 3);
    EXPECT_EQ(DropPickupTracker::kEndsKept, 12);

    // 1. 顺时针 4 拐角闭环：前 8 次转角不停止，第 9 次（连续两圈均无掉落且 |208 - 200| <= 10）返回 NoMoreDrops。
    {
        DropPickupTracker tr;
        const double at_cells[9] = {50.0, 100.0, 150.0, 200.0, 250.0, 302.0, 354.0, 406.0, 458.0};
        for (int i = 0; i < 8; ++i) {
            EXPECT_EQ(tr.record_turn(1, at_cells[i]), DropPickupStopReason::None);
        }
        EXPECT_EQ(tr.record_turn(1, at_cells[8]), DropPickupStopReason::NoMoreDrops);
    }

    // 2. 逆时针 4 拐角闭环（sum == -4 -> abs(sum) == 4）同样在第 2 圈结束时终止。
    {
        DropPickupTracker tr;
        for (int i = 0; i < 8; ++i) {
            EXPECT_EQ(tr.record_turn(-1, 30.0 * static_cast<double>(i + 1)), DropPickupStopReason::None);
        }
        EXPECT_EQ(tr.record_turn(-1, 270.0), DropPickupStopReason::NoMoreDrops);
    }

    // 3. 6 拐角 L 形闭环（+1,+1,+1,-1,+1,+1，净转 4）在第 13 次转角（2*6+1）完成连续两圈后终止。
    {
        DropPickupTracker tr;
        const int seq[6] = {1, 1, 1, -1, 1, 1};
        double walked = 20.0;
        for (int i = 0; i < 12; ++i) {
            EXPECT_EQ(tr.record_turn(seq[i % 6], walked), DropPickupStopReason::None);
            walked += 25.0;
        }
        EXPECT_EQ(tr.record_turn(seq[0], walked), DropPickupStopReason::NoMoreDrops);
    }

    // 4. 向内螺旋缩短路线（第一圈 200 格，第二圈 160 格，差 40 > 10）：严禁误判闭环结束。
    {
        DropPickupTracker tr;
        const double spiral[9] = {50.0, 100.0, 150.0, 200.0, 250.0, 290.0, 330.0, 370.0, 410.0};
        for (double c : spiral) {
            EXPECT_EQ(tr.record_turn(1, c), DropPickupStopReason::None);
        }
    }

    // 5. 中途拾取到新掉落物会清空无掉落转角链，之后不会提前触发 NoMoreDrops。
    {
        DropPickupTracker tr;
        for (int i = 0; i < 7; ++i) {
            EXPECT_EQ(tr.record_turn(1, 40.0 * static_cast<double>(i + 1)), DropPickupStopReason::None);
        }
        tr.record_pickup_hold(12.0, 500.0, 640.0);
        EXPECT_EQ(tr.corners().size(), static_cast<std::size_t>(0));
        EXPECT_EQ(tr.record_turn(1, 320.0), DropPickupStopReason::None);
        EXPECT_EQ(tr.record_turn(1, 360.0), DropPickupStopReason::None);
    }
}

void test_full_bag_stuck_spot_and_progress_guards() {
    // 1. kEndsKept=12 滑动淘汰窗口：旧落点滑出 12 次历史后不会误触 kSpotHolds=3。
    {
        DropPickupTracker tr;
        EXPECT_FALSE(tr.record_hold_spot_id(100, 0, false).suspected);
        EXPECT_FALSE(tr.record_hold_spot_id(100, 0, false).suspected);
        for (std::uint64_t id = 201; id <= 211; ++id) {
            EXPECT_FALSE(tr.record_hold_spot_id(id, 0, false).suspected);
        }
        // 此时最早两次 100 已被挤出，再次遇到 100 仅命中 1 次。
        EXPECT_FALSE(tr.record_hold_spot_id(100, 3, true).suspected);
    }

    // 2. 满包/障碍卡点：同落点第 3 次（kSpotHolds=3）且连续 3 次复按仍不动（kStayHolds=3）触发跳过与满包停机。
    {
        DropPickupTracker tr;
        (void)tr.record_look(1.0, true, true, 1.0);
        EXPECT_FALSE(tr.record_hold_spot_id(77, 0, false).suspected);
        (void)tr.record_look(0.5, true, true, 2.0);
        EXPECT_FALSE(tr.record_hold_spot_id(77, 0, false).suspected);

        // 若 stay_holds < 3（如第 2 次复按把大堆掉落物吸完了），只怀疑不确认卡点。
        const auto pile_cleared = tr.record_hold_spot_id(77, 2, true);
        EXPECT_TRUE(pile_cleared.suspected);
        EXPECT_FALSE(pile_cleared.confirmed_stuck);
        EXPECT_EQ(pile_cleared.stop_reason, DropPickupStopReason::None);

        // 首次真卡点：开启 kPassLooks=3 的跳过窗口（先跳过单处障碍掉落物）。
        const auto first_stuck = tr.record_hold_spot_id(77, 3, true);
        EXPECT_TRUE(first_stuck.suspected);
        EXPECT_TRUE(first_stuck.confirmed_stuck);
        EXPECT_TRUE(first_stuck.should_pass_by);
        EXPECT_EQ(first_stuck.stop_reason, DropPickupStopReason::None);
        EXPECT_EQ(tr.pass_looks(), DropPickupTracker::kPassLooks);
        EXPECT_TRUE(tr.should_skip_pickup_look());

        // 跳过窗口后下一处掉落物依旧满包卡点 -> 安全终止 StuckSpot（避免死循环绕 3000 格）。
        EXPECT_FALSE(tr.record_hold_spot_id(88, 0, false).suspected);
        EXPECT_FALSE(tr.record_hold_spot_id(88, 0, false).suspected);
        const auto full_bag_stop = tr.record_hold_spot_id(88, 3, true);
        EXPECT_TRUE(full_bag_stop.confirmed_stuck);
        EXPECT_EQ(full_bag_stop.stop_reason, DropPickupStopReason::StuckSpot);
        EXPECT_EQ(tr.stop_reason(), DropPickupStopReason::StuckSpot);
    }

    // 3. 连续 30 步（kBlockedLooks）累计推进 < 2.0 格（kBlockedCells）触发 Blocked。
    {
        DropPickupTracker tr;
        for (int i = 0; i < 29; ++i) {
            EXPECT_EQ(tr.record_look(0.05, true, false), DropPickupStopReason::None);
        }
        EXPECT_EQ(tr.record_look(0.05, true, false), DropPickupStopReason::Blocked);
    }

    // 4. 累计超过 max_cells（3000 格）触发 TooLong。
    {
        DropPickupTracker tr(3000.0, true);
        EXPECT_EQ(tr.record_look(2999.0, true, false), DropPickupStopReason::None);
        EXPECT_EQ(tr.record_look(1.5, true, false), DropPickupStopReason::TooLong);
    }
}

void test_opposite_side_drop_classification_and_plan() {
    // 1. 左侧掉落物 -> 需轻点右侧 (+1) 0.10s 并等待 0.45s。
    const auto left_cls = classify_drop_side(520.0, 640.0);
    EXPECT_EQ(left_cls.side, DropSide::Left);
    EXPECT_TRUE(left_cls.should_check_other_side);
    EXPECT_EQ(left_cls.other_side_dir, 1);
    EXPECT_NEAR(left_cls.tap_duration_s, 0.10, 1e-9);
    EXPECT_NEAR(left_cls.prompt_wait_s, 0.45, 1e-9);

    // 2. 右侧掉落物 -> 需轻点左侧 (-1) 0.10s 并等待 0.45s。
    const auto right_cls = classify_drop_side(760.0, 640.0);
    EXPECT_EQ(right_cls.side, DropSide::Right);
    EXPECT_TRUE(right_cls.should_check_other_side);
    EXPECT_EQ(right_cls.other_side_dir, -1);
    EXPECT_NEAR(right_cls.tap_duration_s, 0.10, 1e-9);
    EXPECT_NEAR(right_cls.prompt_wait_s, 0.45, 1e-9);

    // 3. 路中掉落物（|dx| < 0.5 * 100 = 50px）与空名签均覆盖两侧，无需轻点对侧。
    const auto mid_cls = classify_drop_side(685.0, 640.0);
    EXPECT_EQ(mid_cls.side, DropSide::Center);
    EXPECT_FALSE(mid_cls.should_check_other_side);
    EXPECT_EQ(mid_cls.other_side_dir, 0);

    const auto none_cls = classify_drop_side(std::nullopt, 640.0);
    EXPECT_EQ(none_cls.side, DropSide::Center);
    EXPECT_FALSE(none_cls.should_check_other_side);

    // 4. 名签 OCR 提取尖端坐标（x + w - 18，过滤低分与非 16..34px 高度）。
    std::vector<OcrHit> hits;
    hits.push_back(OcrHit{"噪点", Rect{500, 300, 60, 10}, 0.95});     // h=10 太矮
    hits.push_back(OcrHit{"低分", Rect{500, 300, 80, 24}, 0.55});     // score < 0.6
    hits.push_back(OcrHit{"软木木材", Rect{460, 320, 96, 24}, 0.92}); // tip_x = 460 + 96 - 18 = 538
    const auto tip_x = extract_offered_drop_x_720(hits, 1.0);
    EXPECT_TRUE(tip_x.has_value());
    if (tip_x.has_value()) {
        EXPECT_NEAR(*tip_x, 538.0, 1e-6);
    }

    // 5. 状态机单侧计划：补足 kKeysAgainS=0.80s 且单次消费后置双侧完成，避免反复横跳。
    DropPickupTracker tr;
    (void)tr.record_look(1.0, true, true, 10.0, 520.0, 640.0);
    const auto plan1 = tr.consume_other_side_plan(10.25);
    EXPECT_TRUE(plan1.should_tap);
    EXPECT_EQ(plan1.tap_dir, 1);
    EXPECT_NEAR(plan1.pre_wait_s, 0.55, 1e-6);
    EXPECT_NEAR(plan1.tap_duration_s, 0.10, 1e-9);
    EXPECT_NEAR(plan1.prompt_wait_s, 0.45, 1e-9);

    const auto plan2 = tr.consume_other_side_plan(11.0);
    EXPECT_FALSE(plan2.should_tap);
}

void test_detour_should_back_to_corner_end() {
    EXPECT_FALSE(should_back_to_corner_end(/*under_feet=*/true, true, 160.0, 30.0, 85.0));
    EXPECT_FALSE(should_back_to_corner_end(false, /*behind_capped=*/false, 160.0, 30.0, 85.0));
    EXPECT_FALSE(should_back_to_corner_end(false, true, 160.0, std::nullopt, 85.0));
    // 80 - 40 = 40 < 0.5 * 85 (42.5) -> 属于横向过道而非刚走完的主腿，不回退。
    EXPECT_FALSE(should_back_to_corner_end(false, true, 80.0, 40.0, 85.0));
    // 刚好达到 0.5 * 85 (42.5) 与明显超过 -> 须退回拐角端头。
    EXPECT_TRUE(should_back_to_corner_end(false, true, 82.5, 40.0, 85.0));
    EXPECT_TRUE(should_back_to_corner_end(false, true, 160.0, 30.0, 85.0));
}

void test_woodcut_pickup_config_from_json() {
    // 默认配置
    const auto def = WoodcutPickupConfig::from_json(JsonValue::object());
    EXPECT_TRUE(def.valid);
    EXPECT_EQ(def.walk_mode, std::string("forward"));
    EXPECT_EQ(def.parsed_walk_mode(), WoodcutPickupWalkMode::Forward);
    EXPECT_FALSE(def.back);
    EXPECT_NEAR(def.max_duration_s, 1800.0, 1e-6);
    EXPECT_NEAR(def.max_cells, 3000.0, 1e-6);

    // A6-1: 校验 nav_map.json 中 PetitWoodcutPickup 默认载荷的精确解析
    {
        const auto nav_def = WoodcutPickupConfig::from_json(std::string_view(
            R"({"walk_mode":"forward","back":true,"max_duration_s":1800,"max_cells":3000.0})"));
        EXPECT_TRUE(nav_def.valid);
        EXPECT_EQ(nav_def.walk_mode, std::string("forward"));
        EXPECT_EQ(nav_def.parsed_walk_mode(), WoodcutPickupWalkMode::Forward);
        EXPECT_TRUE(nav_def.back);
        EXPECT_NEAR(nav_def.max_duration_s, 1800.0, 1e-6);
        EXPECT_NEAR(nav_def.max_cells, 3000.0, 1e-6);

        // UI 选项 max_duration_minutes 必须覆盖默认 pipeline 中的 max_duration_s
        const auto min_override = WoodcutPickupConfig::from_json(std::string_view(
            R"({"walk_mode":"side","max_duration_s":1800,"max_duration_minutes":15})"));
        EXPECT_TRUE(min_override.valid);
        EXPECT_EQ(min_override.parsed_walk_mode(), WoodcutPickupWalkMode::Side);
        EXPECT_NEAR(min_override.max_duration_s, 900.0, 1e-6);
    }

    // 显式参数解析（side / low_angle / back / max_duration_s / max_cells）
    {
        JsonValue j = JsonValue::object();
        j.set("walk_mode", "side");
        j.set("back", true);
        j.set("max_duration_s", 480.0);
        j.set("max_cells", 1200.0);
        j.set("tree_side", "right");
        const auto cfg = WoodcutPickupConfig::from_json(j);
        EXPECT_TRUE(cfg.valid);
        EXPECT_EQ(cfg.walk_mode, std::string("side"));
        EXPECT_EQ(cfg.parsed_walk_mode(), WoodcutPickupWalkMode::Side);
        EXPECT_TRUE(cfg.back);
        EXPECT_NEAR(cfg.max_duration_s, 480.0, 1e-6);
        EXPECT_NEAR(cfg.max_cells, 1200.0, 1e-6);
        EXPECT_EQ(cfg.tree_side, std::string("right"));
    }

    {
        JsonValue j = JsonValue::object();
        j.set("walk_mode", "low_angle");
        j.set("low_angle_pitch_u", 0.62);
        const auto cfg = WoodcutPickupConfig::from_json(j);
        EXPECT_TRUE(cfg.valid);
        EXPECT_EQ(cfg.parsed_walk_mode(), WoodcutPickupWalkMode::LowAngle);
        EXPECT_NEAR(cfg.low_angle_pitch_u, 0.62, 1e-6);
    }

    // 兼容从自动砍树参数推导行走方式
    {
        JsonValue j = JsonValue::object();
        j.set("route_style", "low_angle_backward");
        const auto cfg = WoodcutPickupConfig::from_json(j);
        EXPECT_TRUE(cfg.valid);
        EXPECT_EQ(cfg.walk_mode, std::string("low_angle"));
    }

    // 非法 walk_mode 与非正时长/格数必须显式标记 valid=false
    {
        JsonValue bad_mode = JsonValue::object();
        bad_mode.set("walk_mode", "teleport");
        EXPECT_FALSE(WoodcutPickupConfig::from_json(bad_mode).valid);

        JsonValue bad_dur = JsonValue::object();
        bad_dur.set("max_duration_s", 0.0);
        EXPECT_FALSE(WoodcutPickupConfig::from_json(bad_dur).valid);

        JsonValue bad_cells = JsonValue::object();
        bad_cells.set("max_cells", -10.0);
        EXPECT_FALSE(WoodcutPickupConfig::from_json(bad_cells).valid);
    }
}

void test_pr1803_reconcile_cap_and_initial_no_move_recheck() {
    EXPECT_NEAR(kPostChopFocusSettleS, 0.20, 1e-9);
    EXPECT_NEAR(kPostChopNoMoveRecheckS, 0.10, 1e-9);
    EXPECT_NEAR(kRailOffRoadPx, 34.0, 1e-9);
    EXPECT_NEAR(kLineYawRetrimDeg, 12.0, 1e-9);
    EXPECT_NEAR(kPostChopMemoryReconcileCapPx, 260.0, 1e-9);

    // 1. 砍树后 memory rail_x 对账严格限幅 <= 260px。
    const auto ok_pos = compute_post_chop_memory_reconcile(640.0, 820.0, false);
    EXPECT_TRUE(ok_pos.applied);
    EXPECT_NEAR(ok_pos.dx_720, 180.0, 1e-6);

    const auto ok_edge = compute_post_chop_memory_reconcile(640.0, 380.0, false);
    EXPECT_TRUE(ok_edge.applied);
    EXPECT_NEAR(ok_edge.dx_720, -260.0, 1e-6);

    const auto over_cap = compute_post_chop_memory_reconcile(640.0, 901.0, false);
    EXPECT_FALSE(over_cap.applied);
    EXPECT_NEAR(over_cap.dx_720, 0.0, 1e-9);

    const auto unshifted_wins = compute_post_chop_memory_reconcile(640.0, 740.0, /*unshifted_tiles_match_better=*/true);
    EXPECT_FALSE(unshifted_wins.applied);

    const auto missing_anchor = compute_post_chop_memory_reconcile(std::nullopt, 700.0, false);
    EXPECT_FALSE(missing_anchor.applied);

    // 2. 初始无移动复测（0.10s）：复测见到白线则直接居中或直接回中，绝不消耗横向找线预算。
    const auto centered = evaluate_post_chop_initial_recheck(
        660.0, 640.0, /*leg_rows=*/120, /*line_px=*/2000, /*skew_deg=*/2.0, true);
    EXPECT_EQ(centered.action, PostChopRecheckAction::AlreadyCentered);
    EXPECT_FALSE(centered.consumes_lateral_budget);
    EXPECT_NEAR(centered.recheck_wait_s, 0.10, 1e-9);

    const auto direct_recenter = evaluate_post_chop_initial_recheck(
        710.0, 640.0, /*leg_rows=*/120, /*line_px=*/2000, /*skew_deg=*/3.0, true);
    EXPECT_EQ(direct_recenter.action, PostChopRecheckAction::RecenterDirectly);
    EXPECT_FALSE(direct_recenter.consumes_lateral_budget);
    EXPECT_EQ(direct_recenter.move_side, 1);

    // 3. 主腿偏角 |skew_deg| > 12° 或俯角恢复后仍缺失 rail_x -> 触发偏航重对准重试。
    const auto skewed = evaluate_post_chop_initial_recheck(
        650.0, 640.0, /*leg_rows=*/80, /*line_px=*/2000, /*skew_deg=*/14.5, true);
    EXPECT_EQ(skewed.action, PostChopRecheckAction::NeedsYawRealign);
    EXPECT_FALSE(skewed.consumes_lateral_budget);

    EXPECT_TRUE(needs_post_chop_yaw_realign(
        /*has_rail_x=*/false, 0, 200, std::nullopt, /*after_pitch_restore=*/true));
    EXPECT_TRUE(needs_post_chop_yaw_realign(
        /*has_rail_x=*/true, 80, 2000, -13.0, /*after_pitch_restore=*/false));
    EXPECT_FALSE(needs_post_chop_yaw_realign(
        /*has_rail_x=*/true, 80, 2000, 11.5, /*after_pitch_restore=*/false));

    // 4. 复测后依然无白线且像素不足以偏航估计 -> 才消耗横向找线步数。
    const auto spend_step = evaluate_post_chop_initial_recheck(
        std::nullopt, 640.0, /*leg_rows=*/0, /*line_px=*/40, std::nullopt, true);
    EXPECT_EQ(spend_step.action, PostChopRecheckAction::SpendLateralStep);
    EXPECT_TRUE(spend_step.consumes_lateral_budget);
}

void test_pr1713_peek_leg_and_corner_here_snow_guard() {
    EXPECT_NEAR(kPeekLegMinPx, 150.0, 1e-9);
    EXPECT_FALSE(peek_leg_is_valid(110.0));
    EXPECT_FALSE(peek_leg_is_valid(149.9));
    EXPECT_TRUE(peek_leg_is_valid(150.0));
    EXPECT_TRUE(peek_leg_is_valid(220.0));

    // 雪地路缘误读的记忆残留分支：前方白线在断口后仍延续（ahead=358, gap=40），无当前帧分支不得触发拐角。
    EXPECT_FALSE(should_turn_at_corner_here(
        /*has_branch_here=*/true, /*seen_branch_in_current_frame=*/false, 358.0, 40.0));
    // 记忆分支 + 前方确实无路（ahead=0 < 150）-> 允许转弯。
    EXPECT_TRUE(should_turn_at_corner_here(
        /*has_branch_here=*/true, /*seen_branch_in_current_frame=*/false, 0.0, 40.0));
    // 当前帧实见分支 + 前方存在断口（gap=40 > 30）-> 识别为平行下一段路并拐角。
    EXPECT_TRUE(should_turn_at_corner_here(
        /*has_branch_here=*/true, /*seen_branch_in_current_frame=*/true, 358.0, 40.0));
}

void test_ground_spot_signature_and_task_guards() {
    // 1. 纯 C++ 地面梯度指纹：同点（含 4px 微移）匹配，不同纹理不匹配，纯黑无纹理不误匹配。
    const Image f_a = make_textured_ground(42u, 0, 0);
    const Image f_a_shifted = make_textured_ground(42u, 4, -4);
    const Image f_b = make_textured_ground(9999u, 0, 0);
    const Image f_blank(1280, 720, 3, 0);

    const GroundSpotSignature sig_a = compute_ground_spot_signature(f_a.view());
    const GroundSpotSignature sig_a_shift = compute_ground_spot_signature(f_a_shifted.view());
    const GroundSpotSignature sig_b = compute_ground_spot_signature(f_b.view());
    const GroundSpotSignature sig_blank = compute_ground_spot_signature(f_blank.view());

    EXPECT_TRUE(sig_a.valid);
    EXPECT_TRUE(is_same_ground_spot(sig_a, sig_a, DropPickupTracker::kSpotStillPx));
    EXPECT_TRUE(is_same_ground_spot(sig_a, sig_a_shift, DropPickupTracker::kSpotNearPx));
    EXPECT_FALSE(is_same_ground_spot(sig_a, sig_b, DropPickupTracker::kSpotNearPx));
    EXPECT_FALSE(is_same_ground_spot(sig_blank, sig_blank, DropPickupTracker::kSpotNearPx));

    // 2. run_woodcut_pickup_task 入口边界保护（绝不产生非法触控）。
    FakeClock clock;
    CountingTouchBackend touch_backend;
    TouchGuard touch(touch_backend, capability_for_backend(BackendMode::Shizuku));
    BlankFrameSource frames;
    CoordMapper mapper(1280, 720, Insets{});

    TaskContext ctx{};
    ctx.clock = &clock;
    ctx.touch = &touch;
    ctx.frames = &frames;
    ctx.mapper = &mapper;

    // 缺失 OCR 时直接报 DetectorUnavailable，零触控。
    {
        const TaskResult r = run_woodcut_pickup_task(ctx, WoodcutPickupConfig{});
        EXPECT_FALSE(r.ok);
        EXPECT_FALSE(r.succeeded);
        EXPECT_EQ(r.stop_reason, DropPickupStopReason::DetectorUnavailable);
        EXPECT_EQ(touch_backend.events, 0);
    }

    // 非法配置直接报 InvalidConfig，零触控。
    {
        WoodcutPickupConfig bad{};
        bad.valid = false;
        const TaskResult r = run_woodcut_pickup_task(ctx, bad);
        EXPECT_FALSE(r.ok);
        EXPECT_EQ(r.stop_reason, DropPickupStopReason::InvalidConfig);
        EXPECT_EQ(touch_backend.events, 0);
    }

    // 已处于停止状态直接报 Stopped，零触控。
    {
        ctx.is_stopping = []() { return true; };
        const TaskResult r = run_woodcut_pickup_task(ctx, WoodcutPickupConfig{});
        EXPECT_FALSE(r.ok);
        EXPECT_EQ(r.stop_reason, DropPickupStopReason::Stopped);
        EXPECT_EQ(touch_backend.events, 0);
    }
}

void test_woodcut_hooks_destructor_clears_post_chop_mem_rail_x() {
    FakeClock clock;
    CountingTouchBackend touch_backend;
    TouchGuard touch(touch_backend, capability_for_backend(BackendMode::Shizuku));
    BlankFrameSource frames;
    CoordMapper mapper(1280, 720, Insets{});

    TaskContext ctx{};
    ctx.clock = &clock;
    ctx.touch = &touch;
    ctx.frames = &frames;
    ctx.mapper = &mapper;

    AutoWoodcuttingConfig cfg{};
    cfg.line_detector = "cv";
    cfg.auto_eat = false;

    // A6-9: 单次作用域销毁 WoodcutHooks 须同步清理全局桥接表中的 post_chop_mem_rail_x 条目。
    std::uintptr_t single_addr = 0;
    {
        WoodcutHooks hooks(ctx, cfg, nullptr, nullptr);
        single_addr = reinterpret_cast<std::uintptr_t>(&hooks);
        petit::nav::detail::set_post_chop_mem_rail_x(&hooks, 652.5);
    }
    EXPECT_FALSE(petit::nav::detail::take_post_chop_mem_rail_x(
                     reinterpret_cast<const WoodcutHooks*>(single_addr))
                     .has_value());

    // 重复 80 轮构造/析构（超过桥接表 64 条上限）：既不残留泄漏，也不得触发清表误删外层活跃实例的锚点。
    std::uintptr_t outer_addr = 0;
    {
        WoodcutHooks outer_hooks(ctx, cfg, nullptr, nullptr);
        outer_addr = reinterpret_cast<std::uintptr_t>(&outer_hooks);
        petit::nav::detail::set_post_chop_mem_rail_x(&outer_hooks, 618.25);

        for (int i = 0; i < 80; ++i) {
            std::uintptr_t inner_addr = 0;
            {
                WoodcutHooks inner_hooks(ctx, cfg, nullptr, nullptr);
                inner_addr = reinterpret_cast<std::uintptr_t>(&inner_hooks);
                petit::nav::detail::set_post_chop_mem_rail_x(&inner_hooks, 600.0 + static_cast<double>(i));
            }
            EXPECT_FALSE(petit::nav::detail::take_post_chop_mem_rail_x(
                             reinterpret_cast<const WoodcutHooks*>(inner_addr))
                             .has_value());
        }

        const auto outer_val = petit::nav::detail::take_post_chop_mem_rail_x(&outer_hooks);
        EXPECT_TRUE(outer_val.has_value());
        if (outer_val.has_value()) {
            EXPECT_NEAR(*outer_val, 618.25, 1e-6);
        }
        petit::nav::detail::set_post_chop_mem_rail_x(&outer_hooks, 625.0);
    }
    EXPECT_FALSE(petit::nav::detail::take_post_chop_mem_rail_x(
                     reinterpret_cast<const WoodcutHooks*>(outer_addr))
                     .has_value());
}

class StubPickupOcrEngine final : public IOcrProvider {
public:
    std::string pickup_text = "拾取";
    std::string toast_text;
    bool disappear_after_first_call = false;
    int pickup_roi_calls = 0;

    std::vector<OcrHit> recognize(const ImageView& /*frame*/, const Rect& roi) override {
        // center_toast ROI 较宽且居中靠上，单胶囊 ROI 较窄且扁平（h <= 110, w <= 360）。
        if (!toast_text.empty() && roi.w >= 380) {
            std::vector<OcrHit> hits;
            hits.push_back(OcrHit{toast_text, Rect{roi.x + 10, roi.y + 10, 120, 28}, 0.95});
            return hits;
        }
        if (roi.w >= 380) {
            return {};
        }
        ++pickup_roi_calls;
        std::vector<OcrHit> hits;
        if (!pickup_text.empty() && (!disappear_after_first_call || pickup_roi_calls <= 2)) {
            hits.push_back(OcrHit{pickup_text, Rect{roi.x + 12, roi.y + 8, 60, 24}, 0.95});
        }
        return hits;
    }
};

Image make_frame_with_dark_interact_pill(const CoordMapper& mapper) {
    Image img(1280, 720, 3, 180);
    const Rect roi = mapper.roi("pickup_prompt").clamped(1280, 720);
    const int px = roi.x + std::max(8, (roi.w - 200) / 2);
    const int py = roi.y + std::max(8, (roi.h - 46) / 2);
    const int pw = std::min(200, roi.w - 16);
    const int ph = std::min(46, roi.h - 16);
    for (int y = py; y < py + ph; ++y) {
        std::uint8_t* row = img.row(y);
        for (int x = px; x < px + pw; ++x) {
            // 不透明炭棕交互胶囊（BGR≈[43, 47, 54]）
            row[x * 3 + 0] = 43;
            row[x * 3 + 1] = 47;
            row[x * 3 + 2] = 54;
        }
    }
    // 胶囊内奶白文字墨迹（>= 18px）
    for (int y = py + 14; y < py + 30; ++y) {
        std::uint8_t* row = img.row(y);
        for (int x = px + 40; x < px + 110; x += 3) {
            row[x * 3 + 0] = 245;
            row[x * 3 + 1] = 245;
            row[x * 3 + 2] = 245;
        }
    }
    return img;
}

class FixedImageFrameSource final : public IFrameSource {
public:
    explicit FixedImageFrameSource(Image frame) : frame_(std::move(frame)) {}
    Result<Image> capture() override { return Result<Image>::success(frame_.clone()); }

private:
    Image frame_;
};

void test_pickup_on_move_config_and_guard() {
    // 1. AutoWoodcuttingConfig 默认 pickup_on_move == false（100% 向后兼容）
    const AutoWoodcuttingConfig def{};
    EXPECT_FALSE(def.pickup_on_move);

    const AutoWoodcuttingConfig empty_json = AutoWoodcuttingConfig::from_json("{}");
    EXPECT_TRUE(empty_json.valid);
    EXPECT_FALSE(empty_json.pickup_on_move);

    const AutoWoodcuttingConfig enabled_json =
        AutoWoodcuttingConfig::from_json(R"({"pickup_on_move":true,"auto_pickup":false})");
    EXPECT_TRUE(enabled_json.valid);
    EXPECT_TRUE(enabled_json.pickup_on_move);
    EXPECT_FALSE(enabled_json.auto_pickup);

    const AutoWoodcuttingConfig disabled_json =
        AutoWoodcuttingConfig::from_json(R"({"pickup_on_move":false})");
    EXPECT_TRUE(disabled_json.valid);
    EXPECT_FALSE(disabled_json.pickup_on_move);

    // 2. PickupOnMoveGuard 禁用态永不放行
    {
        PickupOnMoveGuard g{};
        EXPECT_EQ(g.evaluate(5, 5, 100, 100, 0), PickupOnMoveSkipReason::Disabled);
    }

    // 3. 移步间隙冷却（同 forward_steps 不重复吸取，前进 1 步后恢复）与空吸 3 步退避
    {
        PickupOnMoveGuard g{};
        g.enabled = true;
        EXPECT_EQ(g.evaluate(1, 1, 100, 100, 0), PickupOnMoveSkipReason::Allowed);
        g.record_attempt(1, /*picked_actions=*/1, /*bag_full=*/false);
        EXPECT_EQ(g.pickups_completed, 1);
        EXPECT_EQ(g.evaluate(1, 2, 100, 100, 0), PickupOnMoveSkipReason::CooldownActive);
        EXPECT_EQ(g.evaluate(2, 2, 100, 100, 0), PickupOnMoveSkipReason::Allowed);

        // 空吸 0 动作 -> 退避 kDefaultConsecutiveEmptyCooldownSteps (3 步)
        g.record_attempt(2, /*picked_actions=*/0, /*bag_full=*/false);
        EXPECT_EQ(g.evaluate(3, 3, 100, 100, 0), PickupOnMoveSkipReason::CooldownActive);
        EXPECT_EQ(g.evaluate(4, 4, 100, 100, 0), PickupOnMoveSkipReason::CooldownActive);
        EXPECT_EQ(g.evaluate(5, 5, 100, 100, 0), PickupOnMoveSkipReason::Allowed);
    }

    // 4. 背包满锁存、总步数上限、无树步数上限与单趟最大随手拾取次数上限保护
    {
        PickupOnMoveGuard g{};
        g.enabled = true;
        EXPECT_EQ(g.evaluate(10, 50, /*eff_max_steps=*/50, 100, 0),
                  PickupOnMoveSkipReason::StepBudgetReached);
        EXPECT_EQ(g.evaluate(10, 100, 0, /*step_budget_no_tree=*/100, /*last_tree_step=*/0),
                  PickupOnMoveSkipReason::NoTreeBudgetReached);

        g.max_pickups_per_run = 2;
        g.record_attempt(1, 1, false);
        g.record_attempt(2, 1, false);
        EXPECT_EQ(g.evaluate(3, 3, 0, 100, 0), PickupOnMoveSkipReason::MaxPickupsReached);

        PickupOnMoveGuard bag_g{};
        bag_g.enabled = true;
        bag_g.record_attempt(1, 1, /*bag_full=*/true);
        EXPECT_EQ(bag_g.evaluate(10, 10, 0, 100, 0), PickupOnMoveSkipReason::BagFullLatched);
    }
}

void test_pickup_on_move_hooks_end_to_end_and_cleanup() {
    FakeClock clock;
    CoordMapper mapper(1280, 720, Insets{});
    const Image pill_frame = make_frame_with_dark_interact_pill(mapper);
    FixedImageFrameSource frames(pill_frame);

    WhiteLineSnapshot follow_snap{};
    follow_snap.route.status = RouteStatus::Follow;
    follow_snap.route.station_side = 0;
    follow_snap.ahead_px_720 = 200.0;

    // 1. 默认 pickup_on_move=false 时即使画面存在「拾取」胶囊也零触控、继续巡线（100% 向后兼容）
    {
        CountingTouchBackend touch_backend;
        TouchGuard touch(touch_backend, capability_for_backend(BackendMode::Shizuku));
        StubPickupOcrEngine ocr;
        TaskContext ctx{};
        ctx.clock = &clock;
        ctx.touch = &touch;
        ctx.frames = &frames;
        ctx.mapper = &mapper;
        ctx.ocr = &ocr;
        VirtualJoystick joy(touch, mapper, clock);

        AutoWoodcuttingConfig cfg{};
        cfg.line_detector = "cv";
        cfg.auto_eat = false;
        cfg.pickup_on_move = false;

        WoodcutHooks hooks(ctx, cfg, nullptr, nullptr);
        Image frame = pill_frame.clone();
        const WhiteLineHookResult hr = hooks.on_frame_observed(frame, /*forward_steps=*/1, follow_snap, joy);
        EXPECT_EQ(hr.decision, HookDecision::Continue);
        EXPECT_EQ(touch_backend.events, 0);
        EXPECT_FALSE(petit::nav::detail::has_pickup_on_move_guard_entry(&hooks));
    }

    // 2. pickup_on_move=true 且画面出现木材/水果「拾取」胶囊 -> 顺手长按拾取并返回 SkipStep；同步不再重复触控
    {
        CountingTouchBackend touch_backend;
        TouchGuard touch(touch_backend, capability_for_backend(BackendMode::Shizuku));
        StubPickupOcrEngine ocr;
        ocr.disappear_after_first_call = true;
        TaskContext ctx{};
        ctx.clock = &clock;
        ctx.touch = &touch;
        ctx.frames = &frames;
        ctx.mapper = &mapper;
        ctx.ocr = &ocr;
        VirtualJoystick joy(touch, mapper, clock);

        AutoWoodcuttingConfig cfg{};
        cfg.line_detector = "cv";
        cfg.auto_eat = false;
        cfg.pickup_on_move = true;

        std::uintptr_t hooks_addr = 0;
        {
            WoodcutHooks hooks(ctx, cfg, nullptr, nullptr);
            hooks_addr = reinterpret_cast<std::uintptr_t>(&hooks);
            EXPECT_TRUE(petit::nav::detail::has_pickup_on_move_guard_entry(&hooks));

            Image frame = pill_frame.clone();
            const WhiteLineHookResult hr1 =
                hooks.on_frame_observed(frame, /*forward_steps=*/1, follow_snap, joy);
            EXPECT_EQ(hr1.decision, HookDecision::SkipStep);
            EXPECT_TRUE(touch_backend.events > 0);

            const int events_after_first = touch_backend.events;
            Image frame2 = pill_frame.clone();
            const WhiteLineHookResult hr2 =
                hooks.on_frame_observed(frame2, /*forward_steps=*/1, follow_snap, joy);
            EXPECT_EQ(hr2.decision, HookDecision::Continue);
            EXPECT_EQ(touch_backend.events, events_after_first);
        }
        // 析构必须清理桥接表，严禁内存泄漏
        EXPECT_FALSE(petit::nav::detail::has_pickup_on_move_guard_entry(
            reinterpret_cast<const WoodcutHooks*>(hooks_addr)));
    }

    // 3. 雪球胶囊必须被自动排除，零误触
    {
        CountingTouchBackend touch_backend;
        TouchGuard touch(touch_backend, capability_for_backend(BackendMode::Shizuku));
        StubPickupOcrEngine ocr;
        ocr.pickup_text = "拾取雪球";
        TaskContext ctx{};
        ctx.clock = &clock;
        ctx.touch = &touch;
        ctx.frames = &frames;
        ctx.mapper = &mapper;
        ctx.ocr = &ocr;
        VirtualJoystick joy(touch, mapper, clock);

        AutoWoodcuttingConfig cfg{};
        cfg.line_detector = "cv";
        cfg.auto_eat = false;
        cfg.pickup_on_move = true;

        WoodcutHooks hooks(ctx, cfg, nullptr, nullptr);
        Image frame = pill_frame.clone();
        const WhiteLineHookResult hr = hooks.on_frame_observed(frame, /*forward_steps=*/1, follow_snap, joy);
        EXPECT_EQ(hr.decision, HookDecision::Continue);
        EXPECT_EQ(touch_backend.events, 0);
    }

    // 4. 背包满提示必须立即中止保护（零拾取触控）
    {
        CountingTouchBackend touch_backend;
        TouchGuard touch(touch_backend, capability_for_backend(BackendMode::Shizuku));
        StubPickupOcrEngine ocr;
        ocr.toast_text = "背包已满";
        TaskContext ctx{};
        ctx.clock = &clock;
        ctx.touch = &touch;
        ctx.frames = &frames;
        ctx.mapper = &mapper;
        ctx.ocr = &ocr;
        VirtualJoystick joy(touch, mapper, clock);

        AutoWoodcuttingConfig cfg{};
        cfg.line_detector = "cv";
        cfg.auto_eat = false;
        cfg.pickup_on_move = true;

        WoodcutHooks hooks(ctx, cfg, nullptr, nullptr);
        Image frame = pill_frame.clone();
        const WhiteLineHookResult hr = hooks.on_frame_observed(frame, /*forward_steps=*/1, follow_snap, joy);
        EXPECT_EQ(hr.decision, HookDecision::Abort);
        EXPECT_EQ(touch_backend.events, 0);
    }

    // 5. 单趟最大步数保护上限（max_steps=1）：随手拾取计步触顶后安全收工 Complete
    {
        CountingTouchBackend touch_backend;
        TouchGuard touch(touch_backend, capability_for_backend(BackendMode::Shizuku));
        StubPickupOcrEngine ocr;
        ocr.disappear_after_first_call = true;
        TaskContext ctx{};
        ctx.clock = &clock;
        ctx.touch = &touch;
        ctx.frames = &frames;
        ctx.mapper = &mapper;
        ctx.ocr = &ocr;
        VirtualJoystick joy(touch, mapper, clock);

        AutoWoodcuttingConfig cfg{};
        cfg.line_detector = "cv";
        cfg.auto_eat = false;
        cfg.pickup_on_move = true;
        cfg.max_steps = 1;

        WoodcutHooks hooks(ctx, cfg, nullptr, nullptr);
        Image frame = pill_frame.clone();
        const WhiteLineHookResult hr = hooks.on_frame_observed(frame, /*forward_steps=*/1, follow_snap, joy);
        EXPECT_EQ(hr.decision, HookDecision::Complete);
    }
}

void test_pr1803_post_advance_recovery_and_jog_reverted_anchor() {
    using namespace petit::nav;

    // 1. Forward / Jog / Turned 推进后必须清空遗留横向恢复方向、预算与旧 mem_rail_x
    {
        PostAdvanceRecoveryState st{};
        st.return_side = 1;
        st.return_budget = 2;
        st.mem_rail_x_720 = 620.0;
        reconcile_recovery_after_advance(st, LineAdvanceKind::Forward, false, 640.0, 15.0);
        EXPECT_EQ(st.return_side, 0);
        EXPECT_EQ(st.return_budget, 0);
        EXPECT_FALSE(st.mem_rail_x_720.has_value());
    }
    {
        PostAdvanceRecoveryState st{};
        st.return_side = -1;
        st.return_budget = 1;
        st.mem_rail_x_720 = 615.0;
        reconcile_recovery_after_advance(st, LineAdvanceKind::Turned, false, 640.0, 0.0);
        EXPECT_EQ(st.return_side, 0);
        EXPECT_EQ(st.return_budget, 0);
        EXPECT_FALSE(st.mem_rail_x_720.has_value());
    }

    // 2. JogReverted 无线分支（!nav_has_prev_rail_x）清空遗留方向/预算并锚定 mem_rail_x = anchor + lateral_shift
    {
        PostAdvanceRecoveryState st{};
        st.return_side = -1;
        st.return_budget = 2;
        st.mem_rail_x_720 = std::nullopt;
        reconcile_recovery_after_advance(st, LineAdvanceKind::JogReverted, /*nav_has_prev_rail_x=*/false, 610.0, 24.0);
        EXPECT_EQ(st.return_side, 0);
        EXPECT_EQ(st.return_budget, 0);
        EXPECT_TRUE(st.mem_rail_x_720.has_value());
        if (st.mem_rail_x_720.has_value()) {
            EXPECT_NEAR(*st.mem_rail_x_720, 634.0, 1e-6);
        }
    }

    // 3. JogReverted 若导航器已有 prev_rail_x，则清空遗留恢复态且不覆盖 mem_rail_x
    {
        PostAdvanceRecoveryState st{};
        st.return_side = 1;
        st.return_budget = 1;
        st.mem_rail_x_720 = 605.0;
        reconcile_recovery_after_advance(st, LineAdvanceKind::JogReverted, /*nav_has_prev_rail_x=*/true, 610.0, 24.0);
        EXPECT_EQ(st.return_side, 0);
        EXPECT_EQ(st.return_budget, 0);
        EXPECT_FALSE(st.mem_rail_x_720.has_value());
    }

    // 4. WoodcutHooks::on_step_progress 清空遗留 mem_rail_x 与恢复提示；on_recovery_step(0) 无线分支锚定 mem_rail_x
    {
        FakeClock clock;
        CountingTouchBackend touch_backend;
        TouchGuard touch(touch_backend, capability_for_backend(BackendMode::Shizuku));
        BlankFrameSource frames;
        CoordMapper mapper(1280, 720, Insets{});

        TaskContext ctx{};
        ctx.clock = &clock;
        ctx.touch = &touch;
        ctx.frames = &frames;
        ctx.mapper = &mapper;

        AutoWoodcuttingConfig cfg{};
        cfg.line_detector = "cv";
        cfg.auto_eat = false;

        WoodcutHooks hooks(ctx, cfg, nullptr, nullptr);
        petit::nav::detail::set_post_chop_mem_rail_x(&hooks, 622.0);
        WhiteLineSnapshot prog_snap{};
        prog_snap.route.status = RouteStatus::Follow;
        prog_snap.route.nearest = Point{640, 360};
        hooks.on_step_progress(1, prog_snap);
        EXPECT_FALSE(petit::nav::detail::take_post_chop_mem_rail_x(&hooks).has_value());

        // jog_reverted (side_sign == 0) 在白线丢失时锚定 mem_rail_x = 上一拍已知白线 X (640.0)
        hooks.on_recovery_step(0);
        const auto anchored = petit::nav::detail::take_post_chop_mem_rail_x(&hooks);
        EXPECT_TRUE(anchored.has_value());
        if (anchored.has_value()) {
            EXPECT_NEAR(*anchored, 640.0, 1e-6);
        }
    }
}

void test_pr1890_low_angle_bounded_end_probe() {
    // 1. 明确已到终点 (ClearEnd) 或非 dead_end 严禁探步
    {
        LowAngleObs obs{};
        obs.dead_end = true;
        obs.valid_rail = true;
        obs.wl_y_max = 660;
        obs.white_line_px = 220;
        obs.rail_angle_deg = 2.0;
        const auto d = evaluate_low_angle_end_probe(obs, LowAngleRouteEndKind::ClearEnd, 0, 0.0);
        EXPECT_FALSE(d.allow_probe);

        obs.dead_end = false;
        EXPECT_FALSE(evaluate_low_angle_end_probe(obs, LowAngleRouteEndKind::Uncertain, 0, 0.0).allow_probe);
    }

    // 2. 探步次数硬上限 kLowAngleMaxEndProbes == 1（彻底杜绝旧版 3×0.16s 盲探越界 1.68-2.23 格）
    {
        LowAngleObs obs{};
        obs.dead_end = true;
        obs.valid_rail = true;
        obs.wl_y_max = 655;
        obs.white_line_px = 600;
        obs.rail_angle_deg = 1.0;
        const auto d0 = evaluate_low_angle_end_probe(obs, LowAngleRouteEndKind::Uncertain, 0, 0.0);
        EXPECT_TRUE(d0.allow_probe);
        EXPECT_TRUE(d0.step_s >= kLowAngleEndProbeMinStepS - 1e-9);
        EXPECT_TRUE(d0.step_s <= kLowAngleEndProbeMaxStepS + 1e-9);
        EXPECT_TRUE(d0.expected_progress_px > 0.0 &&
                    d0.expected_progress_px <= kLowAngleEndProbeMaxTotalPx + 1e-6);

        const auto d1 = evaluate_low_angle_end_probe(obs, LowAngleRouteEndKind::Uncertain, 1, d0.expected_progress_px);
        EXPECT_FALSE(d1.allow_probe);
    }

    // 3. 像素余量 / 底边安全门控：白线过短 (wl_y_max < 630)、偏角超 15°、或已用像素接近 28px 上限时一律拦截
    {
        LowAngleObs shallow{};
        shallow.dead_end = true;
        shallow.valid_rail = true;
        shallow.wl_y_max = 600; // < 630
        shallow.white_line_px = 500;
        shallow.rail_angle_deg = 0.0;
        EXPECT_FALSE(evaluate_low_angle_end_probe(shallow, LowAngleRouteEndKind::Uncertain, 0, 0.0).allow_probe);

        LowAngleObs skewed{};
        skewed.dead_end = true;
        skewed.valid_rail = true;
        skewed.wl_y_max = 655;
        skewed.white_line_px = 500;
        skewed.rail_angle_deg = 18.0; // > 15°
        EXPECT_FALSE(evaluate_low_angle_end_probe(skewed, LowAngleRouteEndKind::Uncertain, 0, 0.0).allow_probe);

        LowAngleObs ok_obs{};
        ok_obs.dead_end = true;
        ok_obs.valid_rail = true;
        ok_obs.wl_y_max = 655;
        ok_obs.white_line_px = 500;
        ok_obs.rail_angle_deg = 3.0;
        // 剩余预算 28 - 20 = 8px < 12px 最小余量门控 -> 拦截
        EXPECT_FALSE(evaluate_low_angle_end_probe(ok_obs, LowAngleRouteEndKind::Uncertain, 0, 20.0).allow_probe);
    }
}

} // namespace

int main() {
    test_drop_pickup_tracker_two_lap_no_more_drops();
    test_full_bag_stuck_spot_and_progress_guards();
    test_opposite_side_drop_classification_and_plan();
    test_detour_should_back_to_corner_end();
    test_woodcut_pickup_config_from_json();
    test_pr1803_reconcile_cap_and_initial_no_move_recheck();
    test_pr1713_peek_leg_and_corner_here_snow_guard();
    test_ground_spot_signature_and_task_guards();
    test_woodcut_hooks_destructor_clears_post_chop_mem_rail_x();
    test_pickup_on_move_config_and_guard();
    test_pickup_on_move_hooks_end_to_end_and_cleanup();
    test_pr1803_post_advance_recovery_and_jog_reverted_anchor();
    test_pr1890_low_angle_bounded_end_probe();

    if (g_failures > 0) {
        std::cerr << "[FAIL] test_woodcut_pickup_and_recenter failures=" << g_failures << "\n";
        return 1;
    }
    std::cout << "[PASS] test_woodcut_pickup_and_recenter\n";
    return 0;
}
