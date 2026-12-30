#include <cmath>
#include <iostream>
#include <numbers>
#include <vector>

#include "petit/fishing_tuning_profile.hpp"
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

void test_universal_pre_cast_turn_and_clamp_recovery() {
    constexpr double kDeg = std::numbers::pi / 180.0;

    // 1. 抛竿前身体对准：
    // 1a) <=12° 极小偏角严禁无意义前推跨步（杜绝 Run 53 2°/-1° 瞎迈步导致失锁）
    PondPreCastTurnInput stale_in{};
    stale_in.fish_turn_ang = 5.0 * kDeg;
    stale_in.heading = -90.0 * kDeg;
    stale_in.last_move_angle = 0.0;
    stale_in.locked_water_side = +1;
    stale_in.last_cast_released_here = false;
    check(!plan_pond_pre_cast_turn(stale_in).should_turn,
          "<=12-deg micro diff must skip pre-cast walk even when not same-spot");

    // 1b) 20° 中等偏角 -> 执行 Run 36/50 稳健原地轻转 (120ms@0.54)
    stale_in.fish_turn_ang = 20.0 * kDeg;
    const auto stale_plan = plan_pond_pre_cast_turn(stale_in);
    check(stale_plan.should_turn && stale_plan.turn_mag >= 0.53 && stale_plan.turn_mag <= 0.58 &&
              stale_plan.turn_dur_s <= 0.135,
          "20-deg pre-cast turn must use gentle in-place pivot without over-walking");

    // 原地刚抛完竿且偏角 <=15° 时可跳过冗余转向
    stale_in.fish_turn_ang = 14.0 * kDeg;
    stale_in.last_cast_released_here = true;
    check(!plan_pond_pre_cast_turn(stale_in).should_turn,
          "verified stationary yaw within 15 deg should skip redundant turn");

    // 大偏角 85° 对齐 Run 36/50 原地转基准 (160ms@0.60, settle=40ms)；贴岸近鱼 (<130px) 轻幅值防前冲压入内盲环
    PondPreCastTurnInput big_in = stale_in;
    big_in.fish_turn_ang = 0.0;
    big_in.last_move_angle = 85.0 * kDeg;
    big_in.fish_ground_dist_720 = 220.0;
    const auto big_plan = plan_pond_pre_cast_turn(big_in);
    check(big_plan.should_turn && big_plan.turn_dur_s >= 0.15 && big_plan.turn_dur_s <= 0.17 &&
              big_plan.settle_s >= 0.035 && big_plan.turn_mag >= 0.58 && big_plan.turn_mag <= 0.64,
          "large 85-deg turn must use Run 36/50 proven in-place pivot duration and torque");

    big_in.fish_ground_dist_720 = 105.0;
    const auto close_plan = plan_pond_pre_cast_turn(big_in);
    check(close_plan.should_turn && close_plan.turn_mag <= 0.52 + 1e-6 && close_plan.turn_dur_s <= 0.136,
          "near-feet fish (<130px) must cap turn_mag<=0.52 and dur<=0.135s to avoid walking closer into inner blind zone");

    // 1c) Run 112 热参 skip_turn_max_deg=38° 跳过小偏角 32°，且放宽大偏角脉宽下限至 0.10s
    PondPreCastTurnInput fast_turn = stale_in;
    fast_turn.last_cast_released_here = false;
    fast_turn.fish_turn_ang = 32.0 * kDeg;
    fast_turn.skip_turn_max_deg = 38.0;
    fast_turn.large_turn_dur_s = 0.10;
    fast_turn.settle_s = 0.02;
    check(!plan_pond_pre_cast_turn(fast_turn).should_turn,
          "skip_turn_max_deg=38 must skip redundant 32-deg pre-cast turn");
    fast_turn.fish_turn_ang = 75.0 * kDeg;
    const auto fast_big_plan = plan_pond_pre_cast_turn(fast_turn);
    check(fast_big_plan.should_turn && std::abs(fast_big_plan.turn_dur_s - 0.10) < 1e-6 &&
              std::abs(fast_big_plan.settle_s - 0.02) < 1e-6,
          "large_turn_dur_s=0.10 & settle_s=0.02 must not be clamped back to 0.12");

    // 2. 限幅闭环自愈诊断：
    // 2a) 朝向偏角错位（25.4° >= 22°，距脚 170px 在可钓区）-> 单次朝鱼转正重瞄
    PondClampRecoveryInput misalign_in{};
    misalign_in.pre_aim_feet = Point{640, 400};
    misalign_in.pre_aim_fish = Point{809, 379};
    misalign_in.initial_bobber = Point{886, 435};
    misalign_in.initial_fish = Point{731, 307};
    misalign_in.final_fish = Point{731, 307};
    misalign_in.scale = 1.0;
    misalign_in.heading = 90.0 * kDeg;
    misalign_in.locked_water_side = -1;
    const auto r_misalign = assess_pond_clamp_recovery(misalign_in);
    check(r_misalign.action == PondClampRecoveryAction::RealignBodyAndRetryOnce &&
              !r_misalign.cap_realign_gentle_mag &&
              r_misalign.measured_angle_err_deg >= 22.0,
          "angular misalignment clamp (25.4 deg, r=170px) must select RealignBodyAndRetryOnce");

    // 2b) 130~168px 浅内盲环且偏角 >=22° -> 允许纠偏但强制轻幅值 cap_realign_gentle_mag=true 防前冲贴墙
    PondClampRecoveryInput shallow_misalign = misalign_in;
    shallow_misalign.pre_aim_fish = Point{783, 375};
    shallow_misalign.initial_bobber = Point{884, 425};
    shallow_misalign.initial_fish = Point{693, 296};
    shallow_misalign.final_fish = Point{693, 296};
    const auto r_shallow = assess_pond_clamp_recovery(shallow_misalign);
    check(r_shallow.action == PondClampRecoveryAction::RealignBodyAndRetryOnce &&
              r_shallow.cap_realign_gentle_mag,
          "130..168px misaligned clamp must cap gentle turn mag to avoid pushing into inner blind ring");

    // 2c) 深度内盲环 (<130px，如 91px) 无论偏角均优先 TangentialSoftStep，绝不朝近鱼大扭矩前推
    PondClampRecoveryInput blind_in = misalign_in;
    blind_in.pre_aim_fish = Point{731, 392};
    blind_in.initial_bobber = Point{865, 354};
    blind_in.initial_fish = Point{644, 401};
    blind_in.final_fish = Point{644, 401};
    const auto r_blind = assess_pond_clamp_recovery(blind_in);
    check(r_blind.action == PondClampRecoveryAction::TangentialSoftStep &&
              r_blind.measured_fish_dist_720 < 130.0,
          "deep inner-blind-zone clamp (r=91px < 130px) must select TangentialSoftStep");

    // 2d) 已用尽单次重试额度或真超距 (>285px) -> 必须立即 GiveUpAndSkip，杜绝死循环
    misalign_in.already_retried = true;
    check(assess_pond_clamp_recovery(misalign_in).action == PondClampRecoveryAction::GiveUpAndSkip,
          "already_retried=true must force GiveUpAndSkip");

    PondClampRecoveryInput far_in = misalign_in;
    far_in.already_retried = false;
    far_in.pre_aim_fish = Point{980, 260};
    far_in.initial_fish = Point{980, 260};
    far_in.final_fish = Point{980, 260};
    check(assess_pond_clamp_recovery(far_in).action == PondClampRecoveryAction::GiveUpAndSkip,
          "out-of-range fish (>285px) must select GiveUpAndSkip");

    // 2e) Shift Left 回归（Run 58）：
    PondPreCastTurnInput fg_near_in = big_in;
    fg_near_in.fish_dy_720 = 88.0;
    fg_near_in.fish_ground_dist_720 = estimate_pond_ground_dist_720(-133.0, 88.0);
    const auto fg_near_plan = plan_pond_pre_cast_turn(fg_near_in);
    check(fg_near_in.fish_ground_dist_720 < 170.0 &&
              fg_near_plan.should_turn && fg_near_plan.turn_mag <= 0.52 + 1e-6 &&
              fg_near_plan.turn_dur_s <= 0.136,
          "foreground near-feet fish (dy>35px) must use perspective-safe ground dist and gentle pivot");

    PondClampRecoveryInput large_pan_c8{};
    large_pan_c8.pre_aim_feet = Point{640, 410};
    large_pan_c8.pre_aim_fish = Point{410, 439};
    large_pan_c8.initial_bobber = Point{506, 569};
    large_pan_c8.initial_fish = Point{497, 283};
    large_pan_c8.final_fish = Point{513, 290};
    large_pan_c8.scale = 1.0;
    large_pan_c8.heading = -90.0 * kDeg;
    large_pan_c8.locked_water_side = -1;
    const auto r_c8 = assess_pond_clamp_recovery(large_pan_c8);
    check(r_c8.action == PondClampRecoveryAction::RealignBodyAndRetryOnce &&
              r_c8.measured_angle_err_deg >= 40.0 && r_c8.measured_fish_dist_720 >= 220.0,
          "179px aim-camera pan clamp (Run 58 C8) must recover true 48-deg sector misalignment");

    PondClampRecoveryInput over_pan = large_pan_c8;
    over_pan.initial_fish = Point{700, 200};
    over_pan.final_fish = Point{700, 200};
    check(assess_pond_clamp_recovery(over_pan).action == PondClampRecoveryAction::GiveUpAndSkip,
          "pan exceeding 240px must return GiveUpAndSkip instead of using uncompensated patrol feet");

    PondClampRecoveryInput fg_blind_c4b{};
    fg_blind_c4b.pre_aim_feet = Point{640, 410};
    fg_blind_c4b.pre_aim_fish = Point{505, 466};
    fg_blind_c4b.initial_bobber = Point{418, 500};
    fg_blind_c4b.initial_fish = Point{629, 330};
    fg_blind_c4b.final_fish = Point{602, 330};
    fg_blind_c4b.scale = 1.0;
    fg_blind_c4b.heading = -90.0 * kDeg;
    fg_blind_c4b.locked_water_side = -1;
    const auto r_fg_blind = assess_pond_clamp_recovery(fg_blind_c4b);
    check(r_fg_blind.action == PondClampRecoveryAction::TangentialSoftStep &&
              r_fg_blind.measured_fish_dist_720 >= 135.0 && r_fg_blind.measured_fish_dist_720 <= 165.0,
          "foreground inner-blind-zone clamp (dy=+56px, r=146px) must choose TangentialSoftStep");

    // 2f) Shift Left 回归（Run 66）：
    PondClampRecoveryInput fg_blind_166{};
    fg_blind_166.pre_aim_feet = Point{571, 420};
    fg_blind_166.pre_aim_fish = Point{413, 471};
    fg_blind_166.initial_bobber = Point{482, 577};
    fg_blind_166.initial_fish = Point{518, 308};
    fg_blind_166.final_fish = Point{528, 337};
    fg_blind_166.scale = 1.0;
    fg_blind_166.heading = -90.0 * kDeg;
    fg_blind_166.locked_water_side = -1;
    const auto r_fg_166 = assess_pond_clamp_recovery(fg_blind_166);
    check(r_fg_166.action == PondClampRecoveryAction::TangentialSoftStep &&
              r_fg_166.measured_fish_dist_720 >= 165.0 && r_fg_166.measured_fish_dist_720 < 180.0,
          "foreground inner-blind clamp at r=166px (Run 66 L14078) must choose TangentialSoftStep");

    PondClampRecoveryInput far_upper_15050{};
    far_upper_15050.pre_aim_feet = Point{640, 420};
    far_upper_15050.pre_aim_fish = Point{424, 260};
    far_upper_15050.initial_bobber = Point{448, 341};
    far_upper_15050.initial_fish = Point{469, 201};
    far_upper_15050.final_fish = Point{494, 223};
    far_upper_15050.scale = 1.0;
    far_upper_15050.heading = -90.0 * kDeg;
    far_upper_15050.locked_water_side = -1;
    check(assess_pond_clamp_recovery(far_upper_15050).action == PondClampRecoveryAction::GiveUpAndSkip,
          "upper-bank 3D foreshortened far fish (2D=269px, ground=327.5px) must GiveUpAndSkip");
}

void test_corner_guard_concave_confirm_and_dead_end_recovery() {
    PondCornerTurnGuard g;
    // 保水左侧 (locked_water_side=-1)：外凸主方向为 +1，水体侧反弯/凹角为 -1。
    check(g.confirm_concave_turn(10.0, +1, -1),
          "canonical convex corner (-locked_water_side) must confirm immediately on frame 1");
    check(!g.confirm_concave_turn(10.2, -1, -1),
          "first-frame concave/water-ward tangent glitch must be deferred");
    g.reset_concave_confirm();
    check(!g.confirm_concave_turn(10.7, -1, -1),
          "single-frame concave glitch after reset must be deferred again");
    check(g.confirm_concave_turn(11.1, -1, -1),
          "two consecutive concave frames within 1.8s must confirm real L-shaped/peninsula corner");

    // 死胡同/严重过转回正脱困：
    g.record_turn(11.2, -1);
    check(g.evaluate(13.0, +1) == PondCornerTurnBlockReason::BounceReversed,
          "plain evaluate must still report BounceReversed within 7.5s");
    check(g.evaluate_with_recovery(13.0, +1, -1, /*dead_end_or_severe_overshoot=*/true) ==
              PondCornerTurnBlockReason::Allowed,
          "dead-end recovery back to canonical convex side must bypass BounceReversed");
    check(g.evaluate_with_recovery(13.0, +1, -1, /*dead_end_or_severe_overshoot=*/false) ==
              PondCornerTurnBlockReason::BounceReversed,
          "non-dead-end reversal must remain blocked by BounceReversed");

    // 12s 连转硬上限仍严格生效，绝不退化成原地打转。
    g.record_turn(13.1, +1);
    g.record_turn(15.0, +1);
    check(g.evaluate_with_recovery(16.0, +1, -1, /*dead_end_or_severe_overshoot=*/true) ==
              PondCornerTurnBlockReason::BurstWindowLimit,
          "BurstWindowLimit (>=3 turns in 12s) must remain strictly enforced even on dead-end recovery");
}

void test_same_spot_multi_fish_alt_candidate_guard() {
    const Point feet{640, 420};
    const std::vector<Point> cancelled = {Point{480, 300}};

    // 常规虚线/取消后：<=65px 视为同一条失败鱼拒绝，>65px 同屏另一条鱼放行。
    check(!is_distinct_same_spot_alt_fish_720(Point{500, 320}, feet, cancelled, 1.0, /*after_knob_red=*/false),
          "same fish within 65px after dashed/cancel must be skipped");
    check(is_distinct_same_spot_alt_fish_720(Point{420, 450}, feet, cancelled, 1.0, /*after_knob_red=*/false),
          "distinct second fish in multi-fish pond must be allowed after dashed/cancel");

    // 红球早停后：紧贴同方位石埂扇区 (75px 且夹角 <22°) 拒绝，避开阻挡扇区 (>=85px 或夹角 >=22°) 放行。
    check(!is_distinct_same_spot_alt_fish_720(Point{420, 260}, feet, cancelled, 1.0, /*after_knob_red=*/true),
          "same blocked sector fish within 85px and <22 deg after knob_red must be skipped");
    check(is_distinct_same_spot_alt_fish_720(Point{420, 480}, feet, cancelled, 1.0, /*after_knob_red=*/true),
          "open-water fish in distinct sector must be allowed for same-spot retry after single knob_red");

    // Run 78 坐标系隔离：巡逻跳过区锚点必须优先保留进瞄前的 initial_locked_pt，不得被切视角后的 tracked 覆盖。
    const Point p_patrol = resolve_patrol_skip_zone_point(Point{626, 299}, Point{410, 393});
    check(p_patrol.x == 626 && p_patrol.y == 299,
          "patrol skip zone point must stay in pre-pan patrol coordinates (initial_locked_pt)");
    const Point p_fallback = resolve_patrol_skip_zone_point(Point{0, 0}, Point{410, 393});
    check(p_fallback.x == 410 && p_fallback.y == 393,
          "patrol skip zone point falls back to tracked only when initial_locked_pt is unset");
}

void test_aim_live_attempt_reset_and_alt_retry_guards() {
    // 1. Shift Left 原子重置不变量
    PondAimLiveAttemptState st{};
    st.release_verified = true;
    st.saw_live_fish = true;
    st.has_live_aim_scene = true;
    st.tried_live_resegment = true;
    st.live_miss_logged = true;
    st.last_live_fish_t = 123.45;
    st.reset_for_new_attempt();
    check(!st.release_verified && !st.saw_live_fish && !st.has_live_aim_scene &&
              !st.tried_live_resegment && !st.live_miss_logged && st.last_live_fish_t < -1e8,
          "PondAimLiveAttemptState::reset_for_new_attempt must atomically reset all live-attempt flags");

    // 2. 同屏换鱼预算与失败止损
    check(resolve_pond_alt_retry_budget(false, false, false, false) == 1,
          "empty-water saw_live=0 cancel must cap alt retries to 1");
    check(resolve_pond_alt_retry_budget(true, false, false, false) == 1,
          "knob_red cancel must cap alt retries to 1");
    check(resolve_pond_alt_retry_budget(false, true, true, false) == 2,
          "clamped cancel after seeing live fish must retain 2 alt retries");
    check(resolve_pond_alt_retry_budget(false, true, false, true) == 2,
          "dashed cancel after seeing live fish must retain 2 alt retries");
    check(should_stop_pond_alt_retries_after_fail(false, false, false, false),
          "alt retry ending with saw_live=0 must immediately stop chaining further retries");
    check(!should_stop_pond_alt_retries_after_fail(false, true, true, false),
          "alt retry clamped on a real fish may still try remaining distinct alt fish");

    // 3. 近岸内盲环首次限幅 (wl_soft_near_clamp) 原地换鱼过滤
    const Point feet{640, 360};
    check(!is_alt_fish_outside_soft_near_clamp_blind_ring(Point{508, 444}, feet, 1.0),
          "neighbor fish also inside soft-near-clamp inner blind ring must defer to tangential step");
    check(is_alt_fish_outside_soft_near_clamp_blind_ring(Point{400, 280}, feet, 1.0),
          "mid-distance fish outside inner blind ring must remain eligible for same-spot alt retry");

    // 4. 低纹理路段微凸路缘卡停自愈（Run 64 回归）
    check(evaluate_pond_low_texture_stall(2, 8, 0, 0, 6) == PondLowTextureStallAction::Continue,
          "low_texture_steps=2 should keep observing before triggering bypass");
    check(evaluate_pond_low_texture_stall(3, 8, 0, 0, 6) == PondLowTextureStallAction::TriggerDryBypass,
          "low_texture_steps=3 must trigger dry-side bypass instead of silently counting to fatal abort");
    check(evaluate_pond_low_texture_stall(3, 8, 1, 1, 6) == PondLowTextureStallAction::Continue,
          "active bypass in progress must not re-trigger bypass planning");
    check(evaluate_pond_low_texture_stall(6, 8, 0, 2, 6) == PondLowTextureStallAction::TriggerDryBypass,
          "low_texture_steps=6 with remaining budget must allow second bypass attempt");
    check(evaluate_pond_low_texture_stall(6, 8, 0, 6, 6) == PondLowTextureStallAction::Continue,
          "exhausted bypass budget must not trigger bypass again");
    check(evaluate_pond_low_texture_stall(9, 8, 0, 2, 6) == PondLowTextureStallAction::FailUnverified,
          "low_texture_steps exceeding max_steps must still safely terminate");

    // 4b. Run 116 回归：夜间/雪地纯直道低纹理行走纯陆地 MAD 检验（剔除水面波纹与角色呼吸框）
    {
        Image f_prev(320, 180, 3);
        f_prev.fill_bgr(40, 45, 50);
        Image wmask(80, 45, 1, 0);
        for (int y = 0; y < 45; ++y) {
            for (int x = 0; x < 40; ++x) wmask.ptr(x, y)[0] = 255; // 左半水体
        }
        // 子例 A：真卡路缘 + 水面剧烈波纹 + 角色框剧烈抖动 -> 纯陆地 MAD 必须为 0（不误判推进）
        Image f_stuck = f_prev.clone();
        for (int y = 0; y < 180; ++y) {
            for (int x = 0; x < 160; ++x) f_stuck.set_bgr(x, y, 160, 150, 140);
        }
        for (int y = 68; y <= 112; ++y) {
            for (int x = 138; x <= 182; ++x) f_stuck.set_bgr(x, y, 220, 220, 220);
        }
        const double mad_stuck = compute_pond_dry_ground_motion_mad(f_prev.view(), f_stuck.view(), wmask.view());
        check(mad_stuck >= 0.0 && mad_stuck < 0.5 && !pond_low_texture_dry_ground_progressed(mad_stuck),
              "stuck frame with wild water ripples and avatar motion must NOT count as dry-ground progress");

        // 子例 B：夜间纯直道前行（右侧低纹理砖缝向下滚动，微弱亮度变化）-> 确认推进
        Image f_road0 = f_prev.clone();
        Image f_road1 = f_prev.clone();
        for (int y = 0; y < 180; ++y) {
            const std::uint8_t b0 = ((y / 12) % 2 == 0) ? 40 : 54;
            const std::uint8_t b1 = (((y + 6) / 12) % 2 == 0) ? 40 : 54;
            for (int x = 160; x < 320; ++x) {
                f_road0.set_bgr(x, y, b0, b0, b0);
                f_road1.set_bgr(x, y, b1, b1, b1);
            }
        }
        const double mad_move = compute_pond_dry_ground_motion_mad(f_road0.view(), f_road1.view(), wmask.view());
        check(pond_low_texture_dry_ground_progressed(mad_move),
              "straight-line low-texture night road scrolling must count as dry-ground progress");

        // 子例 C：空帧/尺寸不匹配必须安全返回 -1.0 且不判推进
        Image f_small(160, 90, 3);
        const double mad_bad = compute_pond_dry_ground_motion_mad(f_prev.view(), f_small.view(), wmask.view());
        check(mad_bad < 0.0 && !pond_low_texture_dry_ground_progressed(mad_bad),
              "mismatched frame dimensions must return invalid MAD and not report progress");
    }

    // 5. Run 67 回归：预对准原鱼失联同帧切鱼内盲环护栏 + 白线退离后干侧斜绕两步闭环
    const Point feet420{640, 420};
    check(!is_pond_reacquire_switch_outside_inner_blind(Point{562, 441}, feet420, 1.0),
          "Run 67 L1252: 81px inner-blind fish (562,441) must be rejected by reacquire fallback switch");
    check(!is_pond_reacquire_switch_outside_inner_blind(Point{520, 490}, feet420, 1.0),
          "foreground near-feet fish (dy=+70, ground=132px < 170px) must be rejected by reacquire switch");
    check(is_pond_reacquire_switch_outside_inner_blind(Point{470, 380}, feet420, 1.0),
          "mid-distance sweet-spot fish (ground=181px) must remain eligible for reacquire switch");

    check(select_pond_bypass_step_mode(false, false, 3) == PondBypassStepMode::NormalOrthogonal,
          "normal bypass step without backout must use NormalOrthogonal");
    check(select_pond_bypass_step_mode(true, true, 2) == PondBypassStepMode::BackoutDirect,
          "white-line 2-step backout step 1 (remaining=2) must back out directly first");
    check(select_pond_bypass_step_mode(true, true, 1) == PondBypassStepMode::WrapAroundOriginalAfterBackout,
          "white-line 2-step backout step 2 (remaining=1) must wrap around original forward direction on dry side");
    check(select_pond_bypass_step_mode(true, false, 1) == PondBypassStepMode::BackoutDirect,
          "non-white-line or narrow-rim backout without wrap must stay BackoutDirect");

    // 6. Run 69 回归：空闲 HUD 有界否决、无平移限幅换鱼局部去重
    check(should_veto_patrol_idle_hud_by_knock(true, 3),
          "short 3-frame idle glitch during knock window stays vetoed");
    check(!should_veto_patrol_idle_hud_by_knock(true, 12),
          "12 consecutive idle HUD frames must exit bite wait instead of burning 2.8s OCR loop");
    check(!should_veto_patrol_idle_hud_by_knock(false, 3),
          "without knock protection idle HUD exits immediately");

    check(should_add_clamped_final_fish_to_same_spot_cancelled(
              true, Point{436, 486}, Point{436, 486}, Point{481, 594}, 1.0),
          "Run 69 L1223->L1348: unpanned clamp drifting onto lower fish must deduplicate final_fish in same-spot alt retry");
    check(!should_add_clamped_final_fish_to_same_spot_cancelled(
              true, Point{410, 439}, Point{497, 283}, Point{513, 290}, 1.0),
          "large camera-pan aim (179px shift) must NOT mix aim coordinates into patrol same-spot cancelled list");

    // 7. Run 70 / Run 72 联合回归：单拐角允许第 2 拍补完急弯，满 2 拍或 >=135° 拦截第 3 拍
    check(!should_block_pond_corner_turn_burst(0, 0.0, 95.0),
          "single-shot 95-deg first corner turn must be allowed");
    check(!should_block_pond_corner_turn_burst(1, 95.0, 68.0),
          "Run 72 L13397->L13498: 2nd turn after 95-deg first swipe must be allowed to finish hairpin bend");
    check(should_block_pond_corner_turn_burst(2, 120.0, 48.0),
          "3rd turn after 2 completed corner turns must be blocked");
    check(should_block_pond_corner_turn_burst(2, 144.0, 40.0),
          "accumulated 2-step 144-deg burst (Run 70 L8190+L8316) must block further corner turns");
    check(should_block_pond_corner_turn_burst(1, 135.0, 50.0),
          "burst already at >=135 deg must block further corner turns");

    // 8. Run 73 回归：live 实时检鱼纵向包络过滤（[210, 580]@720p）
    check(is_pond_live_aim_fish_cy_plausible(216, 1.0, 250.0),
          "lowest real catch cy=216 must stay plausible");
    check(is_pond_live_aim_fish_cy_plausible(531, 1.0, 250.0),
          "highest real catch cy=531 must stay plausible");
    check(!is_pond_live_aim_fish_cy_plausible(198, 1.0, 250.0),
          "Run 73 L8405: unreachable far-top cy=198 must be filtered out of live aim");
    check(!is_pond_live_aim_fish_cy_plausible(601, 1.0, 250.0),
          "Run 73 L1393: unreachable far-bottom cy=601 must be filtered out of live aim");
    check(is_pond_live_aim_fish_cy_plausible(198, 1.0, 0.0),
          "non-white-line (min_cy=0) must remain unfiltered");

    // 9. Run 79 回归：钓后原地同机位连钓场景复用门控
    check(should_reuse_post_catch_cached_scene(true, true, true, false, true, true, false),
          "post-catch unchanged-camera chain tick with valid same-size cache must allow reuse");
    check(!should_reuse_post_catch_cached_scene(false, true, true, false, true, true, false),
          "non-white-line mode must not reuse cached scene");
    check(!should_reuse_post_catch_cached_scene(true, false, true, false, true, true, false),
          "non-chain tick must run fresh segmentation");
    check(!should_reuse_post_catch_cached_scene(true, true, false, false, true, true, false),
          "non-post-fishing tick must run fresh segmentation");
    check(!should_reuse_post_catch_cached_scene(true, true, true, true, true, true, false),
          "moving tick must run fresh segmentation");
    check(!should_reuse_post_catch_cached_scene(true, true, true, false, false, true, false),
          "invalid cached scene must run fresh segmentation");
    check(!should_reuse_post_catch_cached_scene(true, true, true, false, true, false, false),
          "mismatched frame size must run fresh segmentation");
    check(!should_reuse_post_catch_cached_scene(true, true, true, false, true, true, true),
          "pending camera realign must run fresh segmentation");
    check(should_chain_after_aim_cancel(false),
          "stationary aim cancel may keep post-cancel chain reuse");
    check(!should_chain_after_aim_cancel(true),
          "recovery walk after aim cancel must disable stale cached scene reuse");

    // 10. Run 81 回归：多核设备 ONNX 分割前预刹与钓后复扫门控（单核低配机 allow_parallel=false 自动回退轻量 CV）
    check(should_use_onnx_pre_seg_fish_check(true, true, true, true),
          "multi-core white-line with ready ONNX fish_det must enable ONNX pre-seg check");
    check(!should_use_onnx_pre_seg_fish_check(false, true, true, true),
          "non-white-line must not enable ONNX pre-seg check");
    check(!should_use_onnx_pre_seg_fish_check(true, false, true, true),
          "use_onnx=false must not enable ONNX pre-seg check");
    check(!should_use_onnx_pre_seg_fish_check(true, true, false, true),
          "unready fish_det must not enable ONNX pre-seg check");
    check(!should_use_onnx_pre_seg_fish_check(true, true, true, false),
          "single-core low-end device (allow_parallel=false) must stay on lightweight CV");

    // 11. Run 100 回归：局部裁窗检鱼同步主追踪守卫（85px 邻鱼拦截、金鱼锁、纵向包络与首帧 220px 重标定）
    const Point tracked_pt{500, 320};
    const Point feet_pt{640, 460};
    const std::vector<PondLocalSyncCandidate> far_neighbor_only = {
        {Point{600, 320}, false, true},   // 距原锚 100px > 85px 邻鱼
        {Point{505, 610}, false, true},   // cy=610 > 580 纵向越界
        {Point{510, 325}, false, false},  // 不可达
    };
    check(!select_pond_local_sync_fish_idx(
               far_neighbor_only, tracked_pt, false, feet_pt, 1.0,
               /*saw_live_fish=*/true, 250.0, "all")
               .has_value(),
          "saw_live=true must reject >85px neighbor, cy>580, and unreachable candidates");

    const std::vector<PondLocalSyncCandidate> gold_vs_normal = {
        {Point{508, 322}, false, true},
        {Point{540, 320}, true, true},
    };
    const auto picked_gold = select_pond_local_sync_fish_idx(
        gold_vs_normal, tracked_pt, /*tracked_is_gold=*/true, feet_pt, 1.0,
        /*saw_live_fish=*/true, 250.0, "gold_first");
    check(picked_gold.has_value() && *picked_gold == 1u,
          "gold_first tracking a gold fish must prefer gold candidate over closer normal fish");

    const std::vector<PondLocalSyncCandidate> normal_only = {{Point{508, 322}, false, true}};
    check(!select_pond_local_sync_fish_idx(
               normal_only, tracked_pt, /*tracked_is_gold=*/true, feet_pt, 1.0,
               /*saw_live_fish=*/true, 250.0, "gold_first")
               .has_value(),
          "gold_first tracking a gold fish must not silently downgrade to normal fish");
    check(!select_pond_local_sync_fish_idx(
               normal_only, tracked_pt, false, feet_pt, 1.0,
               /*saw_live_fish=*/true, 250.0, "golden")
               .has_value(),
          "golden quality alias must reject normal fish");

    const std::vector<PondLocalSyncCandidate> first_zoom_shift = {{Point{660, 320}, false, true}};
    const auto picked_zoom = select_pond_local_sync_fish_idx(
        first_zoom_shift, tracked_pt, false, feet_pt, 1.0,
        /*saw_live_fish=*/false, 250.0, "all");
    check(picked_zoom.has_value() && *picked_zoom == 0u,
          "saw_live=false must still permit <=220px first-frame zoom-shift sync");
}

void test_white_line_v040_runtime_defaults_and_override_precedence() {
    // 1. 纯默认配置在 v7 白线鱼塘运行态升级为实机验证全天普适高吞吐参数（对齐 R16/R21 Champion）。
    PondHotTuningProfile hot_v7{};
    apply_white_line_v040_runtime_defaults(hot_v7, /*use_v7_fast_route=*/true);
    check(std::abs(hot_v7.cast_hold_before_drag_s - 0.11) < 1e-6, "v040 runtime cast_hold must upgrade to 0.11");
    check(std::abs(hot_v7.first_jump_glide_guard_s - 0.28) < 1e-6, "v040 runtime glide_guard must upgrade to 0.28");
    check(std::abs(hot_v7.first_jump_frac_override - 0.94) < 1e-6, "v040 runtime first_jump must upgrade to 0.94");
    check(std::abs(hot_v7.v040_inflight_fresh_s - 0.08) < 1e-6, "v040 runtime inflight must upgrade to 0.08");
    check(std::abs(hot_v7.aim_min_loop_period_ms - 42.0) < 1e-6, "v040 runtime aim_min_loop_period_ms must upgrade to 42");
    check(std::abs(hot_v7.max_stick_radius_720 - 430.0) < 1e-6, "v040 runtime max_stick_radius must upgrade to 430");
    check(std::abs(hot_v7.solid_zero_nudge_max_dist_720 - 50.0) < 1e-6, "v040 runtime zero_nudge dist must stay at 50");
    check(std::abs(hot_v7.solid_zero_nudge_max_dy_720 - 32.0) < 1e-6, "v040 runtime zero_nudge dy must upgrade to 32");
    check(std::abs(hot_v7.solid_one_nudge_max_dist_720 - 56.0) < 1e-6, "v040 runtime one_nudge dist must upgrade to 56");
    check(std::abs(hot_v7.solid_wide_max_dist_720 - 56.0) < 1e-6, "v040 runtime solid_wide must upgrade to 56");
    check(std::abs(hot_v7.solid_edge_saturated_max_dist_720 - 58.0) < 1e-6, "v040 runtime edge_sat must upgrade to 58");
    check(std::abs(hot_v7.side_level_max_dx_wl_720 - 330.0) < 1e-6, "v040 runtime side_level_max_dx_wl must align to 330");
    check(std::abs(hot_v7.upper_bank_min_cy_720 - 215.0) < 1e-6, "v040 runtime upper_bank_min_cy must align to 215");
    check(std::abs(hot_v7.lower_bank_max_cy_720 - 490.0) < 1e-6, "v040 runtime lower_bank_max_cy must align to 490");
    check(std::abs(hot_v7.opposite_side_max_dx_720 - 10.0) < 1e-6, "v040 runtime opposite_side_max_dx must align to 10");
    check(std::abs(hot_v7.shore_approach_trigger_px_720 - 0.0) < 1e-6, "v040 runtime shore trigger must solidify to 0");
    check(std::abs(hot_v7.shore_approach_target_px_720 - 28.0) < 1e-6, "v040 runtime shore target must preserve verified 28");
    check(std::abs(hot_v7.pre_cast_turn_large_dur_s - 0.160) < 1e-6 &&
              std::abs(hot_v7.pre_cast_turn_settle_s - 0.020) < 1e-6,
          "v040 runtime pre-turn duration/settle must match verified 0.160/0.020");
    check(std::abs(hot_v7.pre_cast_turn_skip_deg - 40.0) < 1e-6, "v040 runtime pre_cast_turn_skip_deg must solidify to 40");
    check(std::abs(hot_v7.reel_confirm_min_s - 0.07) < 1e-6 && std::abs(hot_v7.reel_confirm_fallback_s - 0.09) < 1e-6 &&
              std::abs(hot_v7.reel_pulse_hold_ms - 38.0) < 1e-6 && std::abs(hot_v7.reel_pulse_gap_ms - 22.0) < 1e-6,
          "v040 runtime reel timings must match verified 0.07/0.09/38ms/22ms");
    check(hot_v7.nn_white_line_fast_path, "v7 route must enable nn_white_line_fast_path");

    // 1b. PondTuningConfig 运行态固化契约与显式定制保护。
    PondTuningConfig pond_v7{};
    apply_white_line_v040_pond_tuning_defaults(pond_v7);
    check(pond_v7.fast_bite, "v040 pond runtime must enable fast_bite");
    check(std::abs(pond_v7.cruise_step_s - 0.30) < 1e-6, "v040 pond cruise_step_s must solidify to 0.30");
    check(std::abs(pond_v7.wl_min_fish_cy_720 - 220.0) < 1e-6, "v040 pond wl_min_fish_cy must keep 220");
    check(std::abs(pond_v7.wl_max_fish_cy_720 - 490.0) < 1e-6, "v040 pond wl_max_fish_cy must solidify to 490");
    check(std::abs(pond_v7.wl_max_fish_dist_720 - 355.0) < 1e-6, "v040 pond wl_max_fish_dist must solidify to 355");
    check(std::abs(pond_v7.confirm_settle_moving_s - 0.04) < 1e-6 &&
              std::abs(pond_v7.confirm_settle_still_s - 0.02) < 1e-6,
          "v040 pond confirm_settle must solidify to 0.04/0.02");
    PondTuningConfig pond_custom{};
    pond_custom.cruise_step_s = 0.24;
    pond_custom.wl_max_fish_cy_720 = 510.0;
    apply_white_line_v040_pond_tuning_defaults(pond_custom);
    check(std::abs(pond_custom.cruise_step_s - 0.24) < 1e-6 &&
              std::abs(pond_custom.wl_max_fish_cy_720 - 510.0) < 1e-6,
          "explicit PondTuningConfig overrides must be preserved");

    // 2. 非 v7 模型（如 v4/v6/CV）不得启用 nn_white_line_fast_path，且显式自定义字段严禁被覆写。
    PondHotTuningProfile custom{};
    custom.cast_hold_before_drag_s = 0.25;
    custom.aim_min_loop_period_ms = 55.0;
    custom.solid_zero_nudge_max_dist_720 = 42.0;
    custom.lower_bank_max_cy_720 = 600.0;
    custom.shore_approach_trigger_px_720 = 80.0;
    apply_white_line_v040_runtime_defaults(custom, /*use_v7_fast_route=*/false);
    check(std::abs(custom.cast_hold_before_drag_s - 0.25) < 1e-6, "explicit cast_hold override must be preserved");
    check(std::abs(custom.aim_min_loop_period_ms - 55.0) < 1e-6, "explicit aim_min_loop_period_ms override must be preserved");
    check(std::abs(custom.solid_zero_nudge_max_dist_720 - 42.0) < 1e-6, "explicit zero_nudge override must be preserved");
    check(std::abs(custom.lower_bank_max_cy_720 - 600.0) < 1e-6, "explicit lower_bank_max_cy override must be preserved");
    check(std::abs(custom.shore_approach_trigger_px_720 - 80.0) < 1e-6, "explicit shore_approach override must be preserved");
    check(!custom.nn_white_line_fast_path, "non-v7 route must keep nn_white_line_fast_path=false");

    // 3. 沿线巡航短暂触控拦截重试守卫（覆盖 StaleFrameGuard SINGLE_SOLID_TOLERATED 500ms 宽限窗，第 4 次仍失败必须停机）
    check(should_retry_pond_cruise_touch_failure(1), "1st transient touch failure must retry");
    check(should_retry_pond_cruise_touch_failure(2), "2nd transient touch failure must retry");
    check(should_retry_pond_cruise_touch_failure(3), "3rd transient touch failure must retry (660ms > 500ms tick)");
    check(!should_retry_pond_cruise_touch_failure(4), "4th consecutive touch failure must abort cleanly");
    check(!should_retry_pond_cruise_touch_failure(0), "0 failures must not enter retry path");
    check(kPondMaxTransientTouchRetries * kPondTransientTouchRetryBackoffS > 0.50,
          "retry backoff window must exceed StaleFrameGuard 500ms tick");

    // 4. 绕障脱困微步时长不被 sharp_steering 压扁至 0.08s（Run 129 t=565s 贴坎 vo_px=0 回归锁死）
    const double bypass_slice = resolve_pond_cruise_step_slice_s(
        /*guiding_back=*/false, /*bypass_step_active=*/true, /*sharp_steering=*/true, /*gentle_mode=*/true,
        /*guide_back_slice_s=*/0.26, /*sharp_bend_dur_s=*/0.08, /*gentle_slice_s=*/0.16,
        /*cruise_step_s=*/0.16, /*sprint_dur_s=*/0.24);
    check(bypass_slice >= 0.28 - 1e-6, "bypass step must not be crushed to 0.08s sharp_bend_dur_s");
    const double normal_sharp = resolve_pond_cruise_step_slice_s(
        /*guiding_back=*/false, /*bypass_step_active=*/false, /*sharp_steering=*/true, /*gentle_mode=*/false,
        /*guide_back_slice_s=*/0.26, /*sharp_bend_dur_s=*/0.08, /*gentle_slice_s=*/0.16,
        /*cruise_step_s=*/0.16, /*sprint_dur_s=*/0.24);
    check(std::abs(normal_sharp - 0.08) < 1e-6, "normal sharp steering must still use sharp_bend_dur_s");
    const double gb_slice = resolve_pond_cruise_step_slice_s(
        /*guiding_back=*/true, /*bypass_step_active=*/false, /*sharp_steering=*/true, /*gentle_mode=*/true,
        /*guide_back_slice_s=*/0.26, /*sharp_bend_dur_s=*/0.08, /*gentle_slice_s=*/0.16,
        /*cruise_step_s=*/0.16, /*sprint_dur_s=*/0.24);
    check(std::abs(gb_slice - 0.26) < 1e-6, "guiding_back must preserve guide_back_slice_s");

    // 5. 窄堤背水撤离候选角排序：away_water 与 180°/±135° 后撤必须排在 ±35° 前向轻偏之前
    const auto back_cands = build_pond_backout_candidates(/*last_move_angle=*/-1.57, /*away_water=*/0.80, /*pref_nudge=*/1.0);
    check(std::abs(back_cands[0] - 0.80) < 1e-6, "backout candidate #0 must prioritize away_water");
    const double rev_diff = std::abs(std::remainder(back_cands[1] - (-1.57), 2.0 * std::numbers::pi));
    check(rev_diff > 3.0, "backout candidate #1 must be pure 180-deg reverse");
    const double rear_diag_diff = std::abs(std::remainder(back_cands[2] - (-1.57), 2.0 * std::numbers::pi));
    check(rear_diag_diff > 2.2, "backout candidate #2 must be rear diagonal (~135 deg), not +35 deg forward");
    const double last_fwd_diff = std::abs(std::remainder(back_cands[6] - (-1.57), 2.0 * std::numbers::pi));
    check(last_fwd_diff < 0.70, "+/-35 deg forward nudge must stay at tail fallback slots");

    // 6. Run 134/135 实线遮挡邻鱼误匹配防拒放 + 远距鱼保持 160ms 原地轻转（严禁 195ms 顶岸偏转引发右缘 clamped）
    PondPreCastTurnInput far_in{};
    far_in.fish_turn_ang = 0.0;
    far_in.last_move_angle = 82.0 * (std::numbers::pi / 180.0);
    far_in.heading = -90.0 * (std::numbers::pi / 180.0);
    far_in.locked_water_side = +1;
    far_in.fish_ground_dist_720 = 310.0;
    far_in.large_turn_dur_s = 0.16;
    far_in.settle_s = 0.025;
    const auto far_big = plan_pond_pre_cast_turn(far_in);
    check(far_big.should_turn && std::abs(far_big.turn_dur_s - 0.16) < 1e-6 &&
              std::abs(far_big.settle_s - 0.025) < 1e-6,
          "far fish (>=250px) must keep proven 160ms in-place pivot without 195ms shoreline-deflection walk");

    check(std::abs(resolve_pond_occluded_auth_dist(false, true, 216.0, true, 16.0) - 16.0) < 1e-6,
          "live occluded auth must prefer tracked zoomed dist (16px) over mismatched neighbor fish (216px)");
    check(std::abs(resolve_pond_occluded_auth_dist(false, true, 216.0, false, 16.0) - 216.0) < 1e-6,
          "non-live occluded auth must preserve Run 78 coordinate isolation and not trust pre-zoom tracked dist");
    check(std::abs(resolve_pond_occluded_auth_dist(true, true, 42.0, true, 90.0) - 42.0) < 1e-6,
          "direct auth_tol hit must keep matched live fish distance");

    // 7. Run 139 r=170：首竿重度取消（>=3.2s）跳过原地转正复钓止损，普通快取消（<3.2s）保留单次复钓。
    check(should_skip_clamp_retry_after_heavy_cancel(4.82), "heavy 4.82s cancel must skip clamp retry");
    check(should_skip_clamp_retry_after_heavy_cancel(3.20), "boundary 3.20s cancel must skip clamp retry");
    check(!should_skip_clamp_retry_after_heavy_cancel(2.45), "normal 2.45s clamp cancel must still allow retry");

    // 8. Run 140 r=56/117/137/224/246：首竿前已贴岸仍红球说明前方物理阻挡，严禁二次贴岸撞墙。
    check(should_allow_post_red_shore_retry(/*is_corner_red=*/false, /*shore_step_pushed=*/false),
          "straight bank without prior shore step may retry shore approach");
    check(!should_allow_post_red_shore_retry(/*is_corner_red=*/false, /*shore_step_pushed=*/true),
          "prior shore_step_pushed must block second wall-ram shore retry");
    check(!should_allow_post_red_shore_retry(/*is_corner_red=*/true, /*shore_step_pushed=*/false),
          "corner red must block shore retry");
    // 8b. 贴岸移步后仅在复检命中可达鱼影时才发起补瞄，失联时禁止拿旧坐标盲抛。
    check(should_run_post_red_shore_retry_aim(/*rematched=*/true),
          "rematched post-shore fish must allow immediate retry aim");
    check(!should_run_post_red_shore_retry_aim(/*rematched=*/false),
          "unmatched post-shore fish must skip stale-coordinate blind aim");

    // 9. Run 145 L32982->L33003：同站位刚出竿成功连钓跳过多余垂直贴岸步进。
    check(should_run_pre_cast_shore_approach(false, true, true, 95.0, /*last_cast_released_here=*/false),
          "fresh spot must allow pre-cast shore approach");
    check(!should_run_pre_cast_shore_approach(false, true, true, 95.0, /*last_cast_released_here=*/true),
          "same-spot chain catch must skip redundant pre-cast shore approach");
    check(!should_run_pre_cast_shore_approach(true, true, true, 95.0, false),
          "already aligned must skip shore approach");
}

}  // namespace

int main() {
    test_universal_pre_cast_turn_and_clamp_recovery();
    test_corner_guard_concave_confirm_and_dead_end_recovery();
    test_same_spot_multi_fish_alt_candidate_guard();
    test_aim_live_attempt_reset_and_alt_retry_guards();
    test_white_line_v040_runtime_defaults_and_override_precedence();
    if (g_failed == 0) {
        std::cout << "[PASS] test_pond_r24_opt_part2: 5/5 passed\n";
        return 0;
    }
    std::cerr << "[FAIL] test_pond_r24_opt_part2: " << g_failed << " failed\n";
    return 1;
}
