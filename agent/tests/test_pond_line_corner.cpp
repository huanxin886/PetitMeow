#include <cmath>
#include <iostream>
#include <optional>
#include <vector>

#include "petit/line_route.hpp"

namespace {

int g_failures = 0;

void check(bool cond, const char* expr, int line) {
    if (!cond) {
        std::cerr << "[FAIL] line " << line << ": " << expr << "\n";
        ++g_failures;
    }
}

#define CHECK(expr) check((expr), #expr, __LINE__)

petit::LineObservation make_corner_obs(double ahead_px, double slope = 0.0, double far_drop = 0.0) {
    petit::LineObservation obs{};
    obs.status = petit::RouteStatus::Follow;
    obs.feet = petit::Point{640, 420};
    obs.nearest = petit::Point{640, 410};
    obs.bend = true;
    obs.heading = -1.57079632679;  // 向上直行
    obs.angle = -2.3;

    // 模拟左转 90° 拐点：near/far 均落在横向拐出臂上，far 受浅色沙地/花丛下偏移 far_drop
    const double corner_y = static_cast<double>(obs.feet.y) - ahead_px;
    const double tx = static_cast<double>(obs.feet.x) - 90.0;
    const double ty = corner_y + (tx - obs.feet.x) * slope;
    const double qx = static_cast<double>(obs.feet.x) - 180.0;
    const double qy = corner_y + (qx - obs.feet.x) * slope + far_drop;
    obs.target_xy = petit::Point{static_cast<int>(std::lround(tx)), static_cast<int>(std::lround(ty))};
    obs.preview_xy = petit::Point{static_cast<int>(std::lround(qx)), static_cast<int>(std::lround(qy))};
    return obs;
}

void test_leg_slope_and_ahead_px() {
    // 水平直角弯：斜率为 0，前方距离接近 100px
    const auto obs = make_corner_obs(100.0, 0.0, 0.0);
    const auto slope = petit::white_line_corner_leg_slope(obs);
    CHECK(slope.has_value());
    CHECK(std::abs(*slope) < 0.02);

    const auto ahead = petit::white_line_corner_ahead_px(obs);
    CHECK(ahead.has_value());
    CHECK(std::abs(*ahead - 100.0) <= 2.0);

    // 远端被沙地拉歪（far_drop=25px）时，单帧斜率偏大；若传入稳定 leg_slope=0.0，读数保持准确
    const auto distorted = make_corner_obs(100.0, 0.0, 25.0);
    const auto raw_ahead = petit::white_line_corner_ahead_px(distorted);
    const auto fixed_ahead = petit::white_line_corner_ahead_px(distorted, std::nullopt, 0.0);
    CHECK(raw_ahead.has_value() && fixed_ahead.has_value());
    CHECK(std::abs(*raw_ahead - 100.0) > 15.0);
    CHECK(std::abs(*fixed_ahead - 100.0) <= 2.0);

    // 失锁/终点/无前瞻点/斜率过陡均返回 nullopt
    auto lost = obs;
    lost.status = petit::RouteStatus::Lost;
    CHECK(!petit::white_line_corner_leg_slope(lost).has_value());

    auto steep = make_corner_obs(100.0, 1.2, 0.0);
    CHECK(!petit::white_line_corner_leg_slope(steep).has_value());
}

void test_median_slope_smoothing_and_stall_tolerance() {
    // 验证单帧花丛拉歪时，计入 0.0 先验后中值斜率可减半误差，并在下一正常帧收敛至真值
    {
        petit::CornerApproachGuard smooth{};
        const auto noisy = make_corner_obs(120.0, 0.0, 25.0);
        const auto raw = petit::white_line_corner_ahead_px(noisy);
        const auto smoothed = smooth.evaluate_step(noisy, true, false, false, 1.0, 0.15);
        CHECK(raw.has_value() && smoothed.has_value());
        CHECK(std::abs(*smoothed - 120.0) < std::abs(*raw - 120.0));
        const auto clean = make_corner_obs(120.0, 0.0, 0.0);
        const auto converged = smooth.evaluate_step(clean, true, false, false, 1.0, 0.15);
        CHECK(converged.has_value());
        CHECK(std::abs(*converged - 120.0) <= 2.0);
    }

    petit::CornerApproachGuard state{};

    // 第 1 帧：真实 120px
    const auto f1 = make_corner_obs(120.0, 0.0, 0.0);
    const auto a1 = state.evaluate_step(f1, true, false, false, 1.0, 0.15);
    CHECK(a1.has_value());
    CHECK(std::abs(*a1 - 120.0) <= 2.0);
    CHECK(state.corner_steps == 1);
    CHECK(state.corner_stalls == 0);
    CHECK(!state.corner_skip);

    // 第 2 帧：点按后角色未走动（仍为 120px），仅 1 次无进展不得误判受阻跳过（PR #758 CORNER_STALL_TAPS=2）
    const auto f2 = make_corner_obs(120.0, 0.0, 0.0);
    const auto a2 = state.evaluate_step(f2, true, false, false, 1.0, 0.15);
    CHECK(a2.has_value());
    CHECK(state.corner_stalls == 1);
    CHECK(!state.corner_skip);

    // 第 3 帧：前进 30px（到 90px），停滞计数归零
    const auto f3 = make_corner_obs(90.0, 0.0, 0.0);
    const auto a3 = state.evaluate_step(f3, true, false, false, 1.0, 0.15);
    CHECK(a3.has_value());
    CHECK(state.corner_stalls == 0);
    CHECK(!state.corner_skip);

    // 第 4、5 帧：连续 2 次无进展，第 2 次才置 corner_skip 并交回常规转向
    const auto f4 = make_corner_obs(88.0, 0.0, 0.0);
    const auto a4 = state.evaluate_step(f4, true, false, false, 1.0, 0.15);
    CHECK(a4.has_value());
    CHECK(state.corner_stalls == 1);
    CHECK(!state.corner_skip);

    const auto f5 = make_corner_obs(87.0, 0.0, 0.0);
    const auto a5 = state.evaluate_step(f5, true, false, false, 1.0, 0.15);
    CHECK(!a5.has_value());
    CHECK(state.corner_stalls == 2);
    CHECK(state.corner_skip);

    // 持续推进但达到最大步数上限 (kMaxSteps=6) 也强制停止接近并置 corner_skip
    state.reset();
    for (int i = 0; i < petit::CornerApproachGuard::kMaxSteps - 1; ++i) {
        CHECK(state.record_tap_progress(180.0 - i * 15.0, 165.0 - i * 15.0));
    }
    CHECK(!state.record_tap_progress(105.0, 90.0));
    CHECK(state.skipped());
    CHECK(state.steps() == petit::CornerApproachGuard::kMaxSteps);
}

void test_pause_and_reset_semantics() {
    petit::CornerApproachGuard state{};
    const auto f1 = make_corner_obs(100.0, 0.25, 0.0);
    CHECK(state.evaluate_step(f1, true, false, false, 1.0, 0.15).has_value());
    CHECK(!state.corner_slopes.empty());

    // 钓鱼/弹窗暂停后：忽略停顿前 last_tap，不计停滞，且清空旧斜率历史
    const auto f2 = make_corner_obs(100.0, 0.0, 0.0);
    CHECK(state.evaluate_step(f2, true, false, true, 1.0, 0.15).has_value());
    CHECK(state.corner_stalls == 0);
    CHECK(state.corner_slopes.size() == 1);

    // 到达拐点（ahead <= 18px）：置 at_corner=true，返回 nullopt 进入原地转向
    const auto f3 = make_corner_obs(12.0, 0.0, 0.0);
    CHECK(!state.evaluate_step(f3, true, false, false, 1.0, 0.15).has_value());
    CHECK(state.at_corner);

    state.reset_on_lost_or_dead_end();
    CHECK(state.corner_slopes.empty());
    CHECK(!state.last_tap_ahead_px.has_value());
}

void test_pr1791_danger_zone_26_to_50px_and_learned_min_tap() {
    // 1. 常规物理下 26..50px 危险区：滑行补偿短步不越过 -15px 外草区且零后退步。
    for (const double start_ahead : {26.0, 30.0, 35.0, 40.0, 45.0, 50.0}) {
        petit::CornerApproachGuard g{};
        double ahead = start_ahead;
        double t = 10.0;
        bool pivoted = false;
        int back_count = 0;
        for (int iter = 0; iter < 5; ++iter) {
            g.update_pause_edge(t);
            const auto dec = g.plan_bidirectional_step(
                make_corner_obs(ahead), /*align_camera=*/true, /*pivoting=*/false,
                /*walking=*/false, t, /*scale=*/1.0);
            if (dec.action == petit::CornerStepDecision::Action::ForwardTap) {
                ahead -= (300.0 * dec.held_s + 12.0);
                t += dec.held_s + 0.15;
            } else if (dec.action == petit::CornerStepDecision::Action::BackwardTap) {
                ++back_count;
                t += dec.held_s + 0.15;
            } else if (dec.action == petit::CornerStepDecision::Action::PivotAtCorner) {
                pivoted = true;
                break;
            } else {
                break;
            }
        }
        CHECK(pivoted);
        CHECK(back_count == 0);
        CHECK(ahead >= -petit::CornerApproachGuard::kCornerOvershootBackPx720);
        CHECK(ahead <= petit::CornerApproachGuard::kCornerArrivedPx720);
    }

    // 2. 重步物理（任意前步至少移动 52px）：第 1 弯从 28px 冲到 -24px，触发后退补偿并学会 min_tap_px_720≈52；
    //    第 2 弯同会话面对 28..32px 直接拒绝冲刺并原地转向。
    petit::CornerApproachGuard shared{};
    double ahead1 = 28.0;
    double t = 20.0;
    shared.update_pause_edge(t);
    const auto d1 = shared.plan_bidirectional_step(make_corner_obs(ahead1), true, false, false, t, 1.0);
    CHECK(d1.action == petit::CornerStepDecision::Action::ForwardTap);
    ahead1 -= std::max(52.0, 300.0 * d1.held_s + 12.0);  // -> -24.0
    t += d1.held_s + 0.20;

    shared.update_pause_edge(t);
    const auto d2 = shared.plan_bidirectional_step(make_corner_obs(ahead1), true, false, false, t, 1.0);
    CHECK(d2.action == petit::CornerStepDecision::Action::BackwardTap);
    CHECK(shared.bank_rejoin);
    CHECK(shared.min_tap_px_720.has_value());
    CHECK(std::abs(*shared.min_tap_px_720 - 52.0) <= 1.0);
    ahead1 += std::max(0.0, d2.held_s - petit::CornerApproachGuard::kCornerBackTurnS) * 300.0;
    t += d2.held_s + 0.20;

    shared.update_pause_edge(t);
    const auto d3 = shared.plan_bidirectional_step(make_corner_obs(ahead1), true, false, false, t, 1.0);
    CHECK(d3.action == petit::CornerStepDecision::Action::PivotAtCorner);
    CHECK(shared.at_corner);

    // 第 2 弯（reset 保留 min_tap_px_720）：28..32px 预测落点 < -15px，直接原地转向零越线。
    shared.reset();
    for (const double next_ahead : {28.0, 32.0}) {
        t += 0.30;
        shared.update_pause_edge(t);
        const auto dn = shared.plan_bidirectional_step(make_corner_obs(next_ahead), true, false, false, t, 1.0);
        CHECK(dn.action == petit::CornerStepDecision::Action::PivotAtCorner);
        shared.reset();
    }
}

void test_pr1791_walking_settles_and_overshoot_anti_oscillation() {
    // 1. 仍在行走中进入 ahead<=25px：先 StopAndSettle，停稳滑行至 -37px 后再后退回位。
    {
        petit::CornerApproachGuard g{};
        double t = 30.0;
        g.update_pause_edge(t);
        const auto d1 = g.plan_bidirectional_step(make_corner_obs(20.0), true, false, /*walking=*/true, t, 1.0);
        CHECK(d1.action == petit::CornerStepDecision::Action::StopAndSettle);
        t += 0.20;
        g.update_pause_edge(t);
        const auto d2 = g.plan_bidirectional_step(make_corner_obs(-37.0), true, false, /*walking=*/false, t, 1.0);
        CHECK(d2.action == petit::CornerStepDecision::Action::BackwardTap);
        CHECK(g.back_steps == 1);
    }

    // 2. 防振荡：从 -28px 后退一步若拉回至 +30px (>25px)，下一拍直接 PivotAtCorner 绝不再次前点。
    {
        petit::CornerApproachGuard g{};
        double t = 40.0;
        g.update_pause_edge(t);
        const auto d1 = g.plan_bidirectional_step(make_corner_obs(-28.0), true, false, false, t, 1.0);
        CHECK(d1.action == petit::CornerStepDecision::Action::BackwardTap);
        t += 0.35;
        g.update_pause_edge(t);
        const auto d2 = g.plan_bidirectional_step(make_corner_obs(30.0), true, false, false, t, 1.0);
        CHECK(d2.action == petit::CornerStepDecision::Action::PivotAtCorner);
    }

    // 3. 后方受阻硬上限：最多执行 kCornerMaxBackSteps=2 次后退，第 3 拍强制 PivotAtCorner 并置 bank_rejoin。
    {
        petit::CornerApproachGuard g{};
        double t = 50.0;
        for (int i = 0; i < petit::CornerApproachGuard::kCornerMaxBackSteps; ++i) {
            g.update_pause_edge(t);
            const auto db = g.plan_bidirectional_step(make_corner_obs(-35.0), true, false, false, t, 1.0);
            CHECK(db.action == petit::CornerStepDecision::Action::BackwardTap);
            t += db.held_s + 0.20;
        }
        g.update_pause_edge(t);
        const auto dp = g.plan_bidirectional_step(make_corner_obs(-35.0), true, false, false, t, 1.0);
        CHECK(dp.action == petit::CornerStepDecision::Action::PivotAtCorner);
        CHECK(g.bank_rejoin);
    }

    // 4. 合成 ±92° 侧臂深过冲 + 暂停上升沿复位（慢拍持续 after_pause=true 不清 back_steps）。
    {
        petit::CornerApproachGuard g{};
        double t = 60.0;
        g.update_pause_edge(t);
        const auto df = g.plan_bidirectional_step(make_corner_obs(28.0), true, false, false, t, 1.0);
        CHECK(df.action == petit::CornerStepDecision::Action::ForwardTap);
        t += df.held_s + 0.20;

        petit::LineObservation side_arm{};
        side_arm.status = petit::RouteStatus::Follow;
        side_arm.feet = {640, 420};
        side_arm.angle = -1.57079632679 - 1.60;  // 偏角约 -92°
        side_arm.target_xy = petit::Point{460, 462};
        side_arm.preview_xy = petit::Point{460, 462};
        g.update_pause_edge(t);
        const auto ds = g.plan_bidirectional_step(side_arm, true, false, false, t, 1.0);
        CHECK(ds.action == petit::CornerStepDecision::Action::BackwardTap);
        CHECK(g.back_steps == 1);

        // 暂停 15s 后上升沿清旧 corner_skip/steps/stalls/back_steps。
        g.corner_skip = true;
        g.corner_steps = 6;
        g.corner_stalls = 2;
        t += 15.0;
        g.update_pause_edge(t);
        CHECK(g.after_pause && g.pause_reset_corner);
        const auto dr = g.plan_bidirectional_step(make_corner_obs(-26.0), true, false, false, t, 1.0);
        CHECK(dr.action == petit::CornerStepDecision::Action::BackwardTap);
        CHECK(!g.corner_skip);
        CHECK(g.back_steps == 1);

        // 紧接着再经历一次慢拍（after_pause 持续为 true，非上升沿）：严禁清空 back_steps！
        t += 2.0;
        g.update_pause_edge(t);
        CHECK(g.after_pause && !g.pause_reset_corner);
        const auto dr2 = g.plan_bidirectional_step(make_corner_obs(-26.0), true, false, false, t, 1.0);
        CHECK(dr2.action == petit::CornerStepDecision::Action::BackwardTap);
        CHECK(g.back_steps == 2);
    }
}

}  // namespace

int main() {
    test_leg_slope_and_ahead_px();
    test_median_slope_smoothing_and_stall_tolerance();
    test_pause_and_reset_semantics();
    test_pr1791_danger_zone_26_to_50px_and_learned_min_tap();
    test_pr1791_walking_settles_and_overshoot_anti_oscillation();
    if (g_failures > 0) {
        std::cerr << "test_pond_line_corner failed: " << g_failures << "\n";
        return 1;
    }
    std::cout << "test_pond_line_corner passed\n";
    return 0;
}
