#include "routine_common.hpp"

#include <algorithm>
#include <cmath>
#include <ctime>
#include <initializer_list>
#include <optional>
#include <string>

namespace petit::detail {

namespace {

bool resolve_star_order_precedes(const HudFootprintsClaimState& state) {
    const StarOrderPatrolGate* gate =
        (state.star_order_gate != nullptr) ? state.star_order_gate : active_star_order_patrol();
    if (gate == nullptr) {
        return false;
    }
    const double epoch_now =
        state.epoch_now_fn ? state.epoch_now_fn() : static_cast<double>(std::time(nullptr));
    return gate->precedes_footprints(epoch_now);
}

constexpr std::initializer_list<std::string_view> kHudFpEntryKws = {
    "络米足迹", "足迹", "足跡", "Footprints", "Loomi",
};

bool is_non_footprints_hud_text(std::string_view text) {
    if (text.find("导览") != std::string_view::npos || text.find("活动") != std::string_view::npos) {
        return true;
    }
    const auto& lex = perception::default_ui_lexicon();
    for (const auto& kw : lex.keywords(perception::LexiconCategory::TopRightHud)) {
        if (kw == "络米足迹" || kw == "足迹") continue;
        if (!kw.empty() && text.find(kw) != std::string_view::npos) return true;
    }
    for (const auto& kw : lex.keywords(perception::LexiconCategory::TopRightHudSeasonal)) {
        if (!kw.empty() && text.find(kw) != std::string_view::npos) return true;
    }
    return false;
}

struct HudBadgeScanResult {
    std::optional<Point> entry_pt;
    bool any_badge = false;
};

HudBadgeScanResult locate_hud_footprints_badge_entry(TaskContext& ctx, const ImageView& frame) {
    HudBadgeScanResult scan{};
    const int fw = frame.width();
    const int fh = frame.height();
    const double s = std::max(0.25, ctx.mapper->scale());
    const Rect badge_roi = ctx.mapper->map_roi({Anchor::TopRight, -420.0, 0.0, 420.0, 62.0});
    auto badges = ctx.vision->claim.find_gift_badges(frame, badge_roi, s, 0.62);
    if (badges.empty()) {
        const Rect fp_corner = ctx.mapper->map_roi({Anchor::TopRight, -138.0, 6.0, 40.0, 36.0}).clamped(fw, fh);
        if (!fp_corner.empty() && frame.channels() >= 3) {
            const int ch = frame.channels();
            int orange_px = 0;
            int white_px = 0;
            for (int y = fp_corner.y; y < fp_corner.bottom(); ++y) {
                const std::uint8_t* row = frame.ptr(0, y);
                for (int x = fp_corner.x; x < fp_corner.right(); ++x) {
                    const std::uint8_t* px = row + static_cast<std::size_t>(x) * static_cast<std::size_t>(ch);
                    const int b = px[0], g = px[1], r = px[2];
                    const int mx = std::max({r, g, b});
                    const int mn = std::min({r, g, b});
                    if (r > 195 && g >= 80 && g <= 185 && b < 95 && (r - b) > 110) ++orange_px;
                    else if (mx > 210 && (mx - mn) < 50) ++white_px;
                }
            }
            if (orange_px >= std::max(60, static_cast<int>(std::lround(140.0 * s * s))) &&
                white_px >= std::max(20, static_cast<int>(std::lround(45.0 * s * s)))) {
                badges.push_back(BadgeHit{fp_corner.center(), fp_corner, 0.70});
            }
        }
    }
    if (badges.empty()) return scan;
    scan.any_badge = true;

    for (const auto& b : badges) {
        const int lx = std::clamp(b.center.x - static_cast<int>(std::lround(66.0 * s)), 0, std::max(0, fw - 1));
        const int ly = std::clamp(b.center.y + static_cast<int>(std::lround(22.0 * s)), 0, std::max(0, fh - 1));
        const int lw = std::min(static_cast<int>(std::lround(90.0 * s)), fw - lx);
        const int lh = std::min(static_cast<int>(std::lround(54.0 * s)), fh - ly);
        if (lw < 20 || lh < 14) continue;
        const auto hit = find_ocr_roi(ctx, frame, {lx, ly, lw, lh}, kHudFpEntryKws);
        if (!hit.has_value() || is_non_footprints_hud_text(hit->text)) continue;
        scan.entry_pt = Point{
            std::clamp(b.center.x - static_cast<int>(std::lround(26.0 * s)), 20, std::max(20, fw - 20)),
            std::clamp(b.center.y + static_cast<int>(std::lround(20.0 * s)), 20, std::max(20, fh - 20)),
        };
        return scan;
    }
    return scan;
}

std::optional<Point> locate_hud_footprints_text_entry(TaskContext& ctx, const ImageView& frame) {
    const Rect hud_roi = ctx.mapper->map_roi({Anchor::TopRight, -380.0, 0.0, 380.0, 100.0});
    const auto hit = find_ocr_roi(ctx, frame, hud_roi, kHudFpEntryKws);
    if (!hit.has_value() || is_non_footprints_hud_text(hit->text)) return std::nullopt;
    return hit->box.center();
}

HudFootprintsClaimResult execute_hud_footprints_claim(TaskContext& ctx,
                                                      const ImageView& frame,
                                                      HudFootprintsClaimState& state,
                                                      bool force_open_without_badge,
                                                      bool daily_only,
                                                      bool is_scheduled_run,
                                                      double settle_wait_s) {
    HudFootprintsClaimResult out{};
    if (frame.height() < 90 || frame.width() < 420) {
        out.reason = "frame_too_small";
        return out;
    }

    const HudBadgeScanResult badge_scan = locate_hud_footprints_badge_entry(ctx, frame);
    std::optional<Point> entry_pt = badge_scan.entry_pt;
    const bool had_badge_candidate = entry_pt.has_value();
    if (!entry_pt.has_value() && !force_open_without_badge) {
        out.reason = badge_scan.any_badge ? "not_footprints_badge" : "no_badge";
        return out;
    }
    if (!entry_pt.has_value()) {
        entry_pt = locate_hud_footprints_text_entry(ctx, frame);
        if (!entry_pt.has_value()) {
            // 零触控未定位入口：绝不置 triggered=true 避免误杀钓鱼，交由调度器退避重试。
            out.returned_to_hud = true;
            out.reason = "entry_not_found";
            return out;
        }
    }

    ctx.touch->release_all();
    ++state.attempts;
    out.triggered = true;

    if (settle_wait_s > 0.05 && !ctx.should_stop()) {
        emit_info(ctx, is_scheduled_run
                           ? "已到达每日定点领取窗口，准备打开「络米足迹」核查奖励……"
                           : (had_badge_candidate ? "检测到右上角「络米足迹」礼包角标，准备打开领取奖励……"
                                                  : "到达「络米足迹」检查周期，准备打开领取奖励……"));
        ctx.clock->sleep_s(std::clamp(settle_wait_s, 0.2, 1.5));
        if (ctx.should_stop()) {
            out.returned_to_hud = false;
            out.reason = "stopped";
            return out;
        }
    }

    const auto fp_prof = routine::load_routine_profile(ctx);
    const auto fp_sec = fp_prof.root().section("claim_footprints");
    const Rect header_roi = fp_sec.read_mapped_rect720(*ctx.mapper, "header_roi", 30, 15, 260, 75);
    const Rect daily_hint_roi = fp_sec.read_mapped_rect720(*ctx.mapper, "daily_banner_roi", 20, 92, 960, 198);
    const auto header_kws = fp_sec.read_string_list("header_keywords", {"足迹手册", "络米足迹", "常驻"}, true);
    const auto daily_kws = fp_sec.read_string_list("daily_banner_keywords", {"每日足迹行为", "今日已走过星球"}, true);
    auto is_still_in_fp = [&](const ImageView& fv) {
        return routine::find_ocr_roi_vec(ctx, fv, header_roi, header_kws).has_value() ||
               routine::find_ocr_roi_vec(ctx, fv, daily_hint_roi, daily_kws).has_value();
    };

    (void)ctx.touch->click(entry_pt->x, entry_pt->y);
    bool opened = false;
    for (int poll = 0; poll < 6 && !ctx.should_stop(); ++poll) {
        ctx.clock->sleep_s(0.8);
        if (auto fc = ctx.frames->capture(); fc.ok() && !fc.value.empty() && is_still_in_fp(fc.value.view())) {
            opened = true;
            break;
        }
    }

    if (!opened) {
        out.opened = false;
        out.returned_to_hud = !ctx.should_stop() && routine::close_footprints_to_world_hud(ctx, is_still_in_fp, 0.8);
        out.reason = ctx.should_stop() ? "stopped" : "open_failed";
        return out;
    }

    out.opened = true;
    ClaimFootprintsConfig fp_cfg{};
    fp_cfg.max_rounds = 18;
    fp_cfg.daily_only = daily_only;
    fp_cfg.poll_interval_s = 0.8;
    fp_cfg.max_page_polls = 10;
    const ClaimTaskResult fp_res = run_claim_footprints(ctx, fp_cfg);
    out.claimed = fp_res.claimed_count;
    out.claimed_perm = fp_res.perm_claimed_count;
    out.claimed_daily = fp_res.daily_claimed_count;
    out.claim_unverified = fp_res.claim_unverified;
    out.returned_to_hud = !ctx.should_stop() &&
                          (fp_res.exited_to_hud || routine::close_footprints_to_world_hud(ctx, is_still_in_fp, 0.8));

    state.total_claimed += out.claimed;
    state.total_claimed_perm += out.claimed_perm;
    state.total_claimed_daily += out.claimed_daily;

    if (ctx.should_stop()) out.reason = "stopped";
    else if (!out.returned_to_hud) out.reason = "close_failed";
    else if (out.claim_unverified && out.claimed == 0) out.reason = "claim_unverified";
    else out.reason = (out.claimed > 0) ? "claimed" : "nothing_claimed";
    return out;
}

} // namespace

bool is_hud_footprints_claim_due(const HudFootprintsClaimState& state,
                                 double mono_now_s,
                                 const WallLocalTime& local,
                                 FootprintsBoundaryKind boundary) noexcept {
    if (state.resume_realtime_after_order) {
        return true;
    }
    return state.scheduler.is_due(mono_now_s, local, boundary);
}

HudFootprintsClaimResult maybe_claim_hud_footprints(TaskContext& ctx,
                                                    const ImageView& frame,
                                                    HudFootprintsClaimState& state,
                                                    double after_claim_cooldown_s,
                                                    double zero_claim_cooldown_s,
                                                    double open_fail_cooldown_s,
                                                    double settle_wait_s) {
    HudFootprintsClaimResult out{};
    if (ctx.should_stop() || !ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper ||
        !ctx.vision || frame.empty()) {
        out.reason = "not_ready";
        return out;
    }
    // #1514：星订单整点优先，角标检测与冷却计数之前暂缓让路，查单后补领。
    if (resolve_star_order_precedes(state)) {
        state.resume_realtime_after_order = true;
        state.order_deferred = true;
        out.returned_to_hud = true;
        out.reason = "order_pending";
        return out;
    }
    state.resume_realtime_after_order = false;
    state.order_deferred = false;
    if (ctx.clock->now_s() < state.cooldown_until) {
        out.reason = "cooldown";
        return out;
    }

    out = execute_hud_footprints_claim(ctx, frame, state, false, false, false, settle_wait_s);
    if (!out.triggered) return out;
    if (!out.opened) {
        state.cooldown_until = ctx.clock->now_s() + open_fail_cooldown_s;
        emit_warn(ctx, "检测到右上角「络米足迹」角标但未能打开界面，已跳过并暂缓检测");
        return out;
    }
    if (!out.returned_to_hud) {
        state.cooldown_until = ctx.clock->now_s() + open_fail_cooldown_s;
        emit_warn(ctx, "「络米足迹」领奖后未能确认返回主世界 HUD，不报告恢复成功");
        return out;
    }
    if (out.claimed > 0) {
        state.cooldown_until = ctx.clock->now_s() + after_claim_cooldown_s;
        emit_ok(ctx, "「络米足迹」已快捷领取奖励 " + std::to_string(out.claimed) +
                         " 项并确认返回主世界，继续钓鱼");
    } else {
        state.cooldown_until = ctx.clock->now_s() + zero_claim_cooldown_s;
        emit_info(ctx, "「络米足迹」当前无可领奖励，已返回继续钓鱼");
    }
    return out;
}

HudFootprintsClaimResult maybe_claim_hud_footprints_scheduled(TaskContext& ctx,
                                                              const ImageView& frame,
                                                              HudFootprintsClaimState& state,
                                                              FootprintsBoundaryKind boundary,
                                                              const WallLocalTime* wall_override) {
    HudFootprintsClaimResult out{};
    if (ctx.should_stop() || !ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper ||
        !ctx.vision || frame.empty()) {
        out.reason = "not_ready";
        return out;
    }

    const double now_s = ctx.clock->now_s();
    if (!state.scheduler_initialized) {
        state.scheduler.start_session(now_s);
        state.scheduler_initialized = true;
    }
    if (state.scheduler.consume_invalid_time_warning()) {
        emit_warn(ctx, "定时领取络米足迹时间配置无效（" + state.scheduler.config().schedule_time +
                           "），已自动回退使用默认时间 05:50");
    }

    const WallLocalTime local_now = (wall_override != nullptr) ? *wall_override : WallLocalTime::now_local();
    const bool order_precedes = resolve_star_order_precedes(state);
    const FootprintsDecision dec = state.scheduler.evaluate(now_s, local_now, boundary, order_precedes);
    state.resume_realtime_after_order = state.scheduler.resume_realtime_after_order();
    state.order_deferred = (dec.reason == "order_pending");
    if (!dec.should_check) {
        out.returned_to_hud = true;
        out.reason = dec.reason;
        return out;
    }

    out = execute_hud_footprints_claim(
        ctx, frame, state, dec.force_open_without_badge, dec.daily_only, dec.is_scheduled_run, 0.8);

    FootprintsAttemptOutcome outcome{};
    const bool scheduled_entry_miss = dec.is_scheduled_run && out.reason == "entry_not_found";
    outcome.triggered = out.triggered || scheduled_entry_miss;
    outcome.opened = out.opened;
    outcome.returned_to_hud = out.returned_to_hud;
    outcome.claim_unverified = out.claim_unverified;
    outcome.claimed_count = out.claimed;
    outcome.is_scheduled_run = dec.is_scheduled_run;
    outcome.reason = out.reason;

    const WallLocalTime end_local = (wall_override != nullptr) ? *wall_override : WallLocalTime::now_local();
    state.scheduler.record_attempt_result(outcome, ctx.clock->now_s(), end_local);

    if (!out.triggered) {
        if (scheduled_entry_miss) {
            emit_warn(ctx, "每日定点领取「络米足迹」本帧未定位到右上入口（未触屏），已跳过并将在冷却后重试");
        }
        return out;
    }
    if (!out.opened) {
        emit_warn(ctx, dec.is_scheduled_run
                           ? "每日定点领取「络米足迹」未能打开手册，未标记本日完成，将在冷却后重试"
                           : "检测到「络米足迹」角标但未能打开手册，已跳过并暂缓检测");
        return out;
    }
    if (!out.returned_to_hud) {
        emit_warn(ctx, dec.is_scheduled_run
                           ? "每日定点领取「络米足迹」后未能确认返回主世界 HUD，未标记本日完成"
                           : "「络米足迹」领奖后未能确认返回主世界 HUD");
        return out;
    }
    if (out.claim_unverified && out.claimed == 0) {
        emit_warn(ctx, "「络米足迹」领取点击后未确认状态变化，未标记成功/完成");
        return out;
    }
    if (out.claimed > 0) {
        emit_ok(ctx, (dec.is_scheduled_run ? std::string("每日定点领取「络米足迹」完成：")
                                           : std::string("顺手领取「络米足迹」完成：")) +
                         "共 " + std::to_string(out.claimed) + " 项（常驻 " +
                         std::to_string(out.claimed_perm) + " / 每日 " +
                         std::to_string(out.claimed_daily) + "），已确认返回继续钓鱼");
    } else if (dec.is_scheduled_run) {
        emit_info(ctx, "每日定点检查「络米足迹」当前无可领奖励，已确认返回，本日不再重复打开");
    } else {
        emit_info(ctx, "「络米足迹」当前无可领奖励，已确认返回继续钓鱼");
    }
    return out;
}

} // namespace petit::detail
