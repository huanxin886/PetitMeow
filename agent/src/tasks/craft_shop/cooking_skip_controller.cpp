#include "cooking_skip_controller.hpp"

#include <algorithm>
#include <string>
#include <utility>

#include "petit/common/json/json_extract.hpp"
#include "petit/json_lite.hpp"
#include "petit/radiant_screenshot.hpp"
#include "petit/tasks_v2.hpp"
#include "../task_internal.hpp"

namespace petit::detail::cook {

MobileCookingSkipController::MobileCookingSkipController(const MobileCookingVision& vision,
                                                         bool require_menu_gate,
                                                         bool enable_skip,
                                                         bool enable_confirm,
                                                         bool require_full_reward,
                                                         double post_skip_window_s,
                                                         double skip_cooldown_s,
                                                         double stage2_cooldown_s,
                                                         double reward_cooldown_s,
                                                         double reward_fade_hold_s)
    : vision_(vision),
      require_menu_gate_(require_menu_gate),
      enable_skip_(enable_skip),
      enable_confirm_(enable_confirm),
      require_full_reward_(require_full_reward),
      post_skip_window_s_(std::max(1.0, post_skip_window_s)),
      skip_cooldown_s_(std::max(0.05, skip_cooldown_s)),
      stage2_cooldown_s_(std::max(0.05, stage2_cooldown_s)),
      reward_cooldown_s_(std::max(0.05, reward_cooldown_s)),
      reward_fade_hold_s_(std::max(0.0, reward_fade_hold_s)) {}

void MobileCookingSkipController::disarm_sequence() noexcept {
    phase_ = Phase::Idle;
    armed_until_ = 0.0;
    reward_miss_ = 0;
    reward_presses_ = 0;
    reward_fade_since_ = std::nullopt;
    reward_ready_since_ = std::nullopt;
}

MobileCookingSkipController::Decision MobileCookingSkipController::step(
    const ImageView& frame,
    const CoordMapper& mapper,
    double now_s,
    bool allow_standalone_reward) {
    if (frame.empty()) {
        return {};
    }
    if (cook_menu_armed_until_ > 0.0 && now_s > cook_menu_armed_until_) {
        cook_menu_armed_until_ = 0.0;
    }
    const Point safe_pt = CookingDetector::safe_continue_point(mapper);

    // #968：当 require_full_reward 开启时，先检查完整奖励结算页，防止残影跳过按钮或未淡入完成的结算页被提前误点。
    if (require_full_reward_ && enable_confirm_ &&
        (phase_ != Phase::Idle || (allow_standalone_reward && is_menu_armed(now_s)))) {
        if (auto rw = vision_.detect_reward(frame, mapper); rw.has_value()) {
            reward_fade_since_ = std::nullopt;
            if (phase_ == Phase::RewardClosing && reward_presses_ >= kMaxRewardPresses) {
                disarm_sequence();
                return {Action::None, Kind::Done, {}, 0.0};
            }
            if (phase_ != Phase::RewardClosing) {
                if (!reward_ready_since_.has_value()) {
                    reward_ready_since_ = now_s;
                }
                if ((now_s - *reward_ready_since_) < reward_fade_hold_s_) {
                    return {Action::None, Kind::RewardFade, {}, 0.0};
                }
            }
            return {Action::ClickContinue, Kind::Reward, safe_pt, reward_cooldown_s_};
        }
        reward_ready_since_ = std::nullopt;
    }

    // Stage 1: 点击右上角无键帽跳过图标。
    if (enable_skip_ && (phase_ != Phase::Idle || is_menu_armed(now_s))) {
        if (auto sk = vision_.detect_skip(frame, mapper); sk.has_value()) {
            return {Action::ClickSkip, Kind::Skip, sk->click_pt, skip_cooldown_s_};
        }
    }

    if (phase_ == Phase::Idle) {
        if (enable_confirm_ && allow_standalone_reward && is_menu_armed(now_s)) {
            if (!require_full_reward_) {
                if (auto rw = vision_.detect_reward(frame, mapper); rw.has_value()) {
                    reward_fade_since_ = std::nullopt;
                    return {Action::ClickContinue, Kind::Reward, safe_pt, reward_cooldown_s_};
                }
            }
            // #728/#968：若 Stage 1 漏检且结算页「点击屏幕继续」淡入延迟，保留金色「获得物品」标题兜底。
            if (vision_.detect_reward_title(frame, mapper).has_value()) {
                if (!reward_fade_since_.has_value()) {
                    reward_fade_since_ = now_s;
                }
                if (require_full_reward_ || (now_s - *reward_fade_since_) < reward_fade_hold_s_) {
                    return {Action::None, Kind::RewardFade, {}, 0.0};
                }
                return {Action::ClickContinue, Kind::Reward, safe_pt, reward_cooldown_s_};
            }
            reward_fade_since_ = std::nullopt;
        } else {
            reward_fade_since_ = std::nullopt;
        }
        return {Action::None, Kind::Idle, {}, 0.0};
    }

    if (now_s > armed_until_) {
        disarm_sequence();
        return {Action::None, Kind::Done, {}, 0.0};
    }

    if (!enable_confirm_) {
        return {Action::None, Kind::Idle, {}, 0.0};
    }

    // Stage 3: 完整「获得物品」+「点击屏幕继续」结算界面（require_full_reward=false 路径）。
    if (!require_full_reward_) {
        if (auto rw = vision_.detect_reward(frame, mapper); rw.has_value()) {
            if (phase_ == Phase::RewardClosing && reward_presses_ >= kMaxRewardPresses) {
                disarm_sequence();
                return {Action::None, Kind::Done, {}, 0.0};
            }
            return {Action::ClickContinue, Kind::Reward, safe_pt, reward_cooldown_s_};
        }
    }

    // 一旦进入 RewardClosing，连续 2 帧不见结算页即收束，严禁退回盲点 Stage 2。
    if (phase_ == Phase::RewardClosing) {
        if (++reward_miss_ >= 2) {
            disarm_sequence();
            return {Action::None, Kind::Done, {}, 0.0};
        }
        return {Action::None, Kind::RewardClosing, {}, 0.0};
    }

    // Stage 2: 若金色「获得物品」横幅已淡入，短暂等待「点击屏幕继续」出现再单点关闭。
    if (vision_.detect_reward_title(frame, mapper).has_value()) {
        if (!reward_fade_since_.has_value()) {
            reward_fade_since_ = now_s;
        }
        if (require_full_reward_ || (now_s - *reward_fade_since_) < reward_fade_hold_s_) {
            return {Action::None, Kind::RewardFade, {}, 0.0};
        }
        return {Action::ClickContinue, Kind::Reward, safe_pt, reward_cooldown_s_};
    }
    reward_fade_since_ = std::nullopt;

    return {Action::ClickContinue, Kind::Stage2, safe_pt, stage2_cooldown_s_};
}

void MobileCookingSkipController::on_acted(const Decision& d, double now_s) noexcept {
    if (d.action == Action::None) return;
    if (d.kind == Kind::Skip) {
        phase_ = Phase::Stage2;
        armed_until_ = now_s + post_skip_window_s_;
        reward_miss_ = 0;
        reward_presses_ = 0;
        reward_fade_since_ = std::nullopt;
        reward_ready_since_ = std::nullopt;
    } else if (d.kind == Kind::Reward) {
        if (phase_ != Phase::RewardClosing) {
            phase_ = Phase::RewardClosing;
            armed_until_ = now_s + kRewardCloseWindowS;
            reward_presses_ = 1;
        } else {
            ++reward_presses_;
        }
        reward_miss_ = 0;
        reward_fade_since_ = std::nullopt;
        reward_ready_since_ = std::nullopt;
        cook_menu_armed_until_ = std::max(cook_menu_armed_until_, now_s + kCookMenuArmWindowS);
    } else if (d.kind == Kind::Stage2) {
        phase_ = Phase::Stage2;
        reward_fade_since_ = std::nullopt;
        reward_ready_since_ = std::nullopt;
    }
}

bool MiracleFeastRoundTracker::try_capture(TaskContext& ctx,
                                           const ImageView& frame,
                                           AutoCookTaskResult& res,
                                           const MobileCookingVision* vision) {
    if (!enabled || handled || ctx.should_stop() || frame.empty()) {
        return false;
    }
    bool matched = false;
    if (vision != nullptr && ctx.mapper != nullptr) {
        const CookResultTitleKind title = vision->detect_result_title(frame, *ctx.mapper);
        if (title == CookResultTitleKind::MiracleFeast) {
            matched = true;
        } else if (title == CookResultTitleKind::Perfect) {
            handled = true;
            return false;
        }
    }
    if (!matched && ctx.ocr != nullptr) {
        // 仅裁剪左上结果标题横幅（与 detect_result_title 共用 kResultTitleRoi720），消除逐帧全屏 OCR 抖动。
        const Rect title_roi = (ctx.mapper != nullptr)
                                   ? ctx.mapper->map_roi(MobileCookingVision::kResultTitleRoi720)
                                         .clamped(frame.width(), frame.height())
                                   : Rect{20, 12, 330, 80}.clamped(frame.width(), frame.height());
        if (!title_roi.empty()) {
            const auto hits = ctx.ocr->recognize(frame, title_roi);
            for (const auto& h : hits) {
                if (is_miracle_feast_text(h.text)) {
                    matched = true;
                    break;
                }
            }
        }
    }
    if (!matched || ctx.should_stop()) {
        return false;
    }

    handled = true;
    ++res.miracle_feast_detected;
    if (pause_s > 0.0 && ctx.clock != nullptr) {
        ctx.clock->sleep_s(pause_s);
    }
    if (ctx.should_stop()) {
        return true;
    }

    Image fresh_frame;
    ImageView primary{};
    if (ctx.frames != nullptr) {
        if (auto cap = ctx.frames->capture(); cap.ok() && !cap.value.empty()) {
            fresh_frame = std::move(cap.value);
            primary = fresh_frame.view();
        }
    }
    if (ctx.should_stop()) {
        return true;
    }

    RadiantScreenshotConfig shot_cfg{};
    shot_cfg.enabled = true;
    shot_cfg.dir = dir.empty() ? std::string(kDefaultMiracleFeastDir) : dir;
    shot_cfg.mask_uid = mask_uid;
    const auto saved = save_radiant_catch_screenshot(
        ctx, shot_cfg, primary, frame, "奇迹的盛宴", "miracle_feast");
    if (saved.saved) {
        ++res.miracle_feast_screenshots;
    }
    return true;
}

void dismiss_hq_warning(TaskContext& ctx,
                        const MobileCookingVision& vision,
                        const Point& cancel_pt) {
    if (ctx.touch == nullptr) return;
    (void)ctx.touch->click(cancel_pt.x, cancel_pt.y);
    if (ctx.clock != nullptr) ctx.clock->sleep_s(0.35);
    if (ctx.should_stop() || ctx.frames == nullptr || ctx.mapper == nullptr) return;

    auto check = ctx.frames->capture();
    if (!check.ok() || check.value.empty()) return;
    if (auto still_open = vision.detect_high_quality_warning(check.value.view(), *ctx.mapper, true, ctx.ocr);
        still_open.has_value() && !ctx.should_stop()) {
        (void)ctx.touch->click(still_open->cancel_pt.x, still_open->cancel_pt.y);
        if (ctx.clock != nullptr) ctx.clock->sleep_s(0.35);
    }
}

MaximizeBatchOutcome set_batch_quantity(TaskContext& ctx,
                                        const MobileCookingVision& vision,
                                        Image frame,
                                        CookStartButtonHit btn,
                                        int target,
                                        double click_delay_s,
                                        BatchQuantityReadFn quantity_reader,
                                        BatchControlCheckFn has_bar_fn) {
    MaximizeBatchOutcome out{};
    out.frame = std::move(frame);
    out.btn = btn;
    const int clamped_target = std::clamp(target, 1, MobileCookingVision::kCookMaxBatch);
    const double step_delay_s = std::max(0.0, click_delay_s);

    auto check_has_bar = [&](const ImageView& fv, const CookStartButtonHit& cur_btn) -> bool {
        if (has_bar_fn) return has_bar_fn(fv, cur_btn);
        if (const auto bubble = vision.detect_quantity_bubble(fv, *ctx.mapper, cur_btn);
            bubble.has_value() && bubble->area_720 >= MobileCookingVision::kCountBubbleMinArea720) {
            return true;
        }
        return vision.detect_quantity_plus_button(fv, *ctx.mapper, cur_btn).has_value();
    };
    auto read_qty = [&](const ImageView& fv, const CookStartButtonHit& cur_btn) -> std::optional<int> {
        if (quantity_reader) return quantity_reader(fv, cur_btn);
        return vision.read_batch_quantity(fv, *ctx.mapper, ctx.ocr, cur_btn);
    };

    if (!check_has_bar(out.frame.view(), *out.btn)) {
        out.count = 1;
        out.state = BatchQuantityState::None;
        return out;
    }

    std::optional<int> count = read_qty(out.frame.view(), *out.btn);
    int passes = 0;
    int done = 0;
    int blind_steps = 0;
    bool bar_vanished = false;

    while (passes < MobileCookingVision::kQuantityPasses && done < MobileCookingVision::kQuantityMaxClicks) {
        if (ctx.should_stop() || !out.btn.has_value() || !out.btn->enabled ||
            (count.has_value() && *count == clamped_target)) {
            break;
        }
        if (!count.has_value()) {
            // #1687：漏读份数时先等一拍重拍重读，严禁直接沿用旧状态重复发点击。
            if (step_delay_s > 0.0) {
                ctx.clock->sleep_s(step_delay_s);
            }
            if (ctx.should_stop()) break;
            auto cap = ctx.frames->capture();
            if (!cap.ok()) {
                out.capture_failed = true;
                out.capture_error = cap.error;
                out.btn = std::nullopt;
                return out;
            }
            out.frame = std::move(cap.value);
            if (auto hq = vision.detect_high_quality_warning(out.frame.view(), *ctx.mapper, false, ctx.ocr);
                hq.has_value()) {
                out.btn = std::nullopt;
                out.hq_hit = hq;
                return out;
            }
            out.btn = vision.detect_cook_button(out.frame.view(), *ctx.mapper);
            if (!out.btn.has_value() || !out.btn->enabled) break;
            if (!check_has_bar(out.frame.view(), *out.btn)) {
                bar_vanished = true;
                break;
            }
            count = read_qty(out.frame.view(), *out.btn);
            if (count.has_value() && *count == clamped_target) {
                break;
            }
        }

        const int hud_shift_px = static_cast<int>(std::lround(
            MobileCookingVision::compute_right_hud_shift_px(*ctx.mapper, out.btn)));
        const int max_x = std::max(0, out.frame.width() - 1);
        Point minus_pt = ctx.mapper->map_point(MobileCookingVision::kQuantityMinusPoint720);
        Point plus_pt = ctx.mapper->map_point(MobileCookingVision::kQuantityPlusPoint720);
        minus_pt.x = std::clamp(minus_pt.x + hud_shift_px, 0, max_x);
        plus_pt.x = std::clamp(plus_pt.x + hud_shift_px, 0, max_x);
        if (const auto plus_hit = vision.detect_quantity_plus_button(out.frame.view(), *ctx.mapper, out.btn);
            plus_hit.has_value()) {
            plus_pt = plus_hit->click_pt;
        }

        bool clicking_plus = false;
        int times = 0;
        if (count.has_value()) {
            clicking_plus = (*count < clamped_target);
            times = clicking_plus ? (clamped_target - *count) : (*count - clamped_target);
        } else if (passes == 0) {
            // 仅初始漏读允许盲退到底（退回 1 份）。
            clicking_plus = false;
            times = MobileCookingVision::kCookMaxBatch;
        } else if (blind_steps > 0) {
            // 仅在刚盲退到底后盲加一次目标增量。
            clicking_plus = true;
            times = blind_steps;
        } else {
            // #1687：已调整过且重看仍不可读，绝不基于动作前的旧读数重复加/减量。
            break;
        }

        times = std::min(times, MobileCookingVision::kQuantityMaxClicks - done);
        if (times <= 0) break;

        const Point target_pt = clicking_plus ? plus_pt : minus_pt;
        int sent_clicks = 0;
        for (int k = 0; k < times; ++k) {
            if (ctx.should_stop()) break;
            (void)ctx.touch->click(target_pt.x, target_pt.y);
            ++sent_clicks;
            if (step_delay_s > 0.0) {
                ctx.clock->sleep_s(step_delay_s);
            }
        }
        ++passes;
        done += sent_clicks;
        out.clicks = done;
        const bool sent_all = (sent_clicks == times);
        blind_steps = (!count.has_value() && !clicking_plus && sent_all) ? (clamped_target - 1) : 0;
        if (ctx.should_stop()) break;

        auto cap = ctx.frames->capture();
        if (!cap.ok()) {
            out.capture_failed = true;
            out.capture_error = cap.error;
            out.btn = std::nullopt;
            return out;
        }
        out.frame = std::move(cap.value);
        if (auto hq = vision.detect_high_quality_warning(out.frame.view(), *ctx.mapper, false, ctx.ocr);
            hq.has_value()) {
            out.btn = std::nullopt;
            out.hq_hit = hq;
            return out;
        }
        out.btn = vision.detect_cook_button(out.frame.view(), *ctx.mapper);
        if (!out.btn.has_value() || !out.btn->enabled) break;

        const std::optional<int> before = count;
        count = read_qty(out.frame.view(), *out.btn);
        if (sent_all && clicking_plus && before.has_value() && count.has_value() &&
            *count == *before && *count < clamped_target) {
            // 点 + 后份数不再上升，说明当前食材库存已达单锅上限。
            break;
        }
    }

    out.count = count;
    if (bar_vanished) {
        out.state = BatchQuantityState::None;
    } else {
        out.state = count.has_value() ? BatchQuantityState::Read : BatchQuantityState::Unread;
    }
    return out;
}

MaximizeBatchOutcome maximize_batch_quantity(TaskContext& ctx,
                                             const MobileCookingVision& vision,
                                             Image frame,
                                             CookStartButtonHit btn,
                                             double click_delay_s,
                                             int target_batch) {
    const int clamped_target = std::clamp(target_batch, 1, MobileCookingVision::kCookMaxBatch);
    const auto init_bubble = vision.detect_quantity_bubble(frame.view(), *ctx.mapper, btn);
    const bool has_bubble =
        init_bubble.has_value() && init_bubble->area_720 >= MobileCookingVision::kCountBubbleMinArea720;
    // 当存在 OCR 且检测到数量条气泡（或请求非拉满的精确份数 < 5）时，启用 #1687 读数闭环调节器防重复加量；
    // 无 OCR 或旧合成画面仅含白色「+」按钮时，保留原有逐点至「+」消失的安全回退路径。
    if ((ctx.ocr != nullptr && has_bubble) || clamped_target < MobileCookingVision::kCookMaxBatch) {
        return set_batch_quantity(ctx, vision, std::move(frame), btn, clamped_target, click_delay_s);
    }

    MaximizeBatchOutcome out{};
    out.frame = std::move(frame);
    out.btn = btn;

    for (int i = 0; i < kQuantityMaxPlusClicks; ++i) {
        if (ctx.should_stop() || !out.btn.has_value() || !out.btn->enabled) {
            break;
        }
        const auto plus_btn = vision.detect_quantity_plus_button(out.frame.view(), *ctx.mapper, out.btn);
        if (!plus_btn.has_value()) {
            break;
        }
        (void)ctx.touch->click(plus_btn->click_pt.x, plus_btn->click_pt.y);
        ++out.clicks;
        if (click_delay_s > 0.0) {
            ctx.clock->sleep_s(click_delay_s);
        }
        if (ctx.should_stop()) {
            break;
        }
        auto cap = ctx.frames->capture();
        if (!cap.ok()) {
            out.capture_failed = true;
            out.capture_error = cap.error;
            out.btn = std::nullopt;
            return out;
        }
        out.frame = std::move(cap.value);
        if (auto hq = vision.detect_high_quality_warning(out.frame.view(), *ctx.mapper, false, ctx.ocr);
            hq.has_value()) {
            out.btn = std::nullopt;
            out.hq_hit = hq;
            return out;
        }
        out.btn = vision.detect_cook_button(out.frame.view(), *ctx.mapper);
    }
    return out;
}

int check_cook_network_guard(TaskContext& ctx,
                             NetworkReconnectGuard& net_guard,
                             const ImageView& fv,
                             bool require_visual_hint,
                             AutoCookTaskResult& res) {
    const auto nr = require_visual_hint
                        ? net_guard.check_throttled(ctx, fv, nullptr, 2.0, true, 8.0)
                        : net_guard.check_and_recover(ctx, fv, nullptr, false);
    if (nr.outcome == NetworkRecoveryOutcome::Ok) return 0;
    if (nr.recovered()) return 1;
    res.ok = false;
    res.error_code = nr.error_code;
    if (nr.is_fatal()) {
        res.stop_reason = "network_fatal";
        res.interrupt_reason = "network_fatal";
    } else {
        res.stop_reason = "manual_stop";
    }
    res.message = nr.error_code.empty() ? nr.message : ("[" + nr.error_code + "] " + nr.message);
    return -1;
}

bool run_cook_preflight(TaskContext& ctx,
                        const AutoCookTaskConfig& cfg,
                        const MobileCookingVision& vision,
                        NetworkReconnectGuard& net_guard,
                        AutoCookTaskResult& res) {
    const auto has_reward_overlay = [&](const ImageView& frame) -> bool {
        return vision.detect_reward(frame, *ctx.mapper).has_value() ||
               vision.detect_reward_title(frame, *ctx.mapper).has_value();
    };

    double start_deadline = ctx.clock->now_s() + std::max(0.2, cfg.start_wait_s);
    double hard_start_deadline = start_deadline + 12.0;
    MobileCookingSkipController preflight_ctrl(
        vision, false, cfg.skip_animation, cfg.auto_confirm,
        /*require_full_reward=*/true, kPostSkipWindowS,
        cfg.skip_cooldown_s, cfg.stage2_cooldown_s, cfg.reward_cooldown_s, cfg.reward_fade_hold_s);
    double next_skip_at = 0.0;
    bool had_transition = false;
    MiracleFeastRoundTracker preflight_miracle{
        cfg.auto_miracle_feast_screenshot,
        false,
        cfg.miracle_feast_screenshot_dir,
        cfg.miracle_feast_screenshot_mask_uid,
        cfg.miracle_feast_pause_s,
    };

    while (!ctx.should_stop()) {
        auto cap = ctx.frames->capture();
        if (!cap.ok()) {
            res.ok = false;
            res.stop_reason = "capture_failed";
            res.message = "截屏失败: " + cap.error;
            return false;
        }
        const ImageView fv = cap.value.view();
        if (const int net_rc = check_cook_network_guard(ctx, net_guard, fv, /*require_visual_hint=*/true, res);
            net_rc < 0) {
            return false;
        } else if (net_rc > 0) {
            start_deadline = std::max(start_deadline, ctx.clock->now_s() + std::max(0.2, cfg.start_wait_s));
            continue;
        }
        if (auto hq = vision.detect_high_quality_warning(fv, *ctx.mapper, false, ctx.ocr); hq.has_value()) {
            ++res.hq_cancels;
            dismiss_hq_warning(ctx, vision, hq->cancel_pt);
            apply_confirm_modal_cancel_result(*hq, res);
            detail::emit_warn(ctx, res.message);
            return false;
        }
        if (!has_reward_overlay(fv)) {
            const auto pre_btn = vision.detect_cook_button(fv, *ctx.mapper);
            if (pre_btn.has_value() && !pre_btn->dimmed()) {
                // 若经历过结算遮罩/暗幕/跳过过渡，待按钮亮起后补齐 settle_s 稳定等待，避免右侧槽位尚在淡入即早停。
                if (had_transition && cfg.settle_s > 0.0) {
                    ctx.clock->sleep_s(cfg.settle_s);
                }
                return true;
            }
            if (pre_btn.has_value() && pre_btn->dimmed()) {
                had_transition = true;
            }
        } else {
            had_transition = true;
        }

        const double now = ctx.clock->now_s();
        const auto d = preflight_ctrl.step(fv, *ctx.mapper, now, true);
        double step_sleep = cfg.poll_s;
        double deadline_now = now;
        if (d.action != MobileCookingSkipController::Action::None) {
            if (now >= next_skip_at) {
                if ((d.kind == MobileCookingSkipController::Kind::Stage2 ||
                     d.kind == MobileCookingSkipController::Kind::Reward) &&
                    preflight_miracle.try_capture(ctx, fv, res, &vision)) {
                    start_deadline = std::max(start_deadline, ctx.clock->now_s() + 4.0);
                    hard_start_deadline = std::max(hard_start_deadline, start_deadline + 12.0);
                    continue;
                }
                (void)ctx.touch->click(d.click_pt.x, d.click_pt.y);
                ctx.clock->sleep_s(d.kind == MobileCookingSkipController::Kind::Stage2 ? 0.02 : 0.08);
                if (d.kind == MobileCookingSkipController::Kind::Skip) ++res.skips;
                else if (d.kind == MobileCookingSkipController::Kind::Reward) ++res.rewards;
                else ++res.stage2_clicks;
                const double now_done = ctx.clock->now_s();
                preflight_ctrl.on_acted(d, now_done);
                had_transition = true;
                PETIT_DBG_LOG(ctx, "[COOK_PRE] act kind=" + std::to_string(static_cast<int>(d.kind)) +
                                       " pt=(" + std::to_string(d.click_pt.x) + "," + std::to_string(d.click_pt.y) +
                                       ") cd_ms=" + std::to_string(static_cast<int>(std::lround(d.cooldown_s * 1000.0))));
                next_skip_at = now_done + d.cooldown_s;
                if (d.kind != MobileCookingSkipController::Kind::Stage2) {
                    start_deadline = std::min(hard_start_deadline, std::max(start_deadline, now_done + 4.0));
                }
                deadline_now = now_done;
            }
            step_sleep = preflight_ctrl.in_stage2() ? std::min(cfg.poll_s, cfg.stage2_poll_s) : cfg.poll_s;
        } else if (d.kind == MobileCookingSkipController::Kind::RewardFade ||
                   d.kind == MobileCookingSkipController::Kind::RewardClosing) {
            had_transition = true;
            if (d.kind == MobileCookingSkipController::Kind::RewardFade) {
                start_deadline = std::min(hard_start_deadline, std::max(start_deadline, now + 4.0));
            }
            step_sleep = (d.kind == MobileCookingSkipController::Kind::RewardFade)
                             ? std::min(cfg.poll_s, cfg.stage2_poll_s)
                             : cfg.poll_s;
        }
        if (deadline_now >= start_deadline) {
            res.ok = false;
            res.stop_reason = "cooking_ui_not_found";
            res.message = "未检测到烹饪界面与「开始烹饪」按钮，请先在灶台选好菜谱后再启动。";
            detail::emit_warn(ctx, res.message);
            return false;
        }
        ctx.clock->sleep_s(step_sleep);
    }
    return true;
}

AutoCookTaskResult run_assist_only_loop(TaskContext& ctx,
                                        const AutoCookTaskConfig& cfg,
                                        const MobileCookingVision& vision) {
    AutoCookTaskResult res{};
    const int max_dishes = cfg.effective_assist_max_dishes();
    double armed_until = -1e9;
    double last_act = -1e9;
    double last_seen = ctx.clock->now_s();
    int reward_miss_streak = 0;
    bool saw_reward_in_dish = false;
    const BackpackItemRecognizer* bp =
        ctx.coastal_ai ? ctx.coastal_ai->resolve_backpack_item_recognizer(ctx.resolver) : nullptr;
    const std::vector<std::string> clean_excluded = sanitize_excluded_items(cfg.excluded_items);
    const bool has_excluded_items = !clean_excluded.empty();
    if (has_excluded_items &&
        (bp == nullptr || !bp->ready() || !bp->bank_ready() || !bp->bank().has_catalog() || bp->circuit_open())) {
        res.ok = false;
        res.stop_reason = "excluded_item_model_unavailable";
        res.message = "已配置禁用物品但物品识别模型未就绪/已熔断，为防止误耗已停止烹饪。";
        detail::emit_err(ctx, res.message);
        return res;
    }
    NetworkReconnectGuard net_guard{};
    MiracleFeastRoundTracker miracle_tracker{
        cfg.auto_miracle_feast_screenshot,
        false,
        cfg.miracle_feast_screenshot_dir,
        cfg.miracle_feast_screenshot_mask_uid,
        cfg.miracle_feast_pause_s,
    };

    while (!ctx.should_stop()) {
        if (max_dishes > 0 && res.dishes_completed >= max_dishes) {
            res.stop_reason = "max_dishes_reached";
            break;
        }
        const double now = ctx.clock->now_s();
        if (cfg.idle_timeout_s > 0.0 && (now - last_seen) >= cfg.idle_timeout_s) {
            res.stop_reason = "idle_timeout";
            detail::emit_info(ctx, "烹饪辅助空闲超时，安全结束（已完成 " +
                                       std::to_string(res.dishes_completed) + " 道）");
            break;
        }

        auto cap = ctx.frames->capture();
        if (!cap.ok()) {
            res.ok = false;
            res.stop_reason = "capture_failed";
            res.message = "截屏失败: " + cap.error;
            break;
        }
        const ImageView fv = cap.value.view();
        if (const int net_rc = check_cook_network_guard(ctx, net_guard, fv, /*require_visual_hint=*/true, res);
            net_rc < 0) {
            break;
        } else if (net_rc > 0) {
            last_seen = ctx.clock->now_s();
            continue;
        }
        const bool armed = (now <= armed_until);
        const Point safe_cont_pt = CookingDetector::safe_continue_point(*ctx.mapper);

        if (!armed) {
            if (auto hq = vision.detect_high_quality_warning(fv, *ctx.mapper, false, ctx.ocr); hq.has_value()) {
                ++res.hq_cancels;
                dismiss_hq_warning(ctx, vision, hq->cancel_pt);
                apply_confirm_modal_cancel_result(*hq, res);
                detail::emit_warn(ctx, res.message);
                break;
            }
            const auto slot_rep = MobileCookingVision::inspect_slots(
                fv, *ctx.mapper, cfg.max_quality, std::nullopt, bp, cfg.crab_guard_enabled, clean_excluded);
            if (slot_rep.blocked_reason == "excluded_item_model_unavailable") {
                res.ok = false;
                res.stop_reason = slot_rep.blocked_reason;
                res.message = slot_block_message_cn(slot_rep.blocked_reason, cfg.max_quality);
                detail::emit_err(ctx, res.message);
                break;
            }
            if (slot_rep.blocked_reason == "excluded_item_slot") {
                res.stop_reason = slot_rep.blocked_reason;
                res.message = format_excluded_slot_block_message(slot_rep);
                PETIT_DBG_LOG(ctx, "[COOK_ASSIST] excluded_item_slot slot=" +
                                       std::to_string(slot_rep.excluded_slot_index) +
                                       " id=" + std::to_string(slot_rep.excluded_item_id) +
                                       " cos=" + std::to_string(slot_rep.excluded_item_cos) +
                                       " rule=" + slot_rep.excluded_rule);
                detail::emit_warn(ctx, res.message);
                break;
            }
            if (slot_rep.blocked_reason == "radiant_slot" ||
                slot_rep.blocked_reason == "gold_slot" ||
                slot_rep.blocked_reason == "purple_slot" ||
                slot_rep.blocked_reason == "blue_slot" ||
                slot_rep.blocked_reason == "crab_slot") {
                res.stop_reason = slot_rep.blocked_reason;
                res.message = (slot_rep.blocked_reason == "crab_slot")
                                  ? std::string("检测到螃蟹食材进入右侧槽位（已开启螃蟹防误烧护栏），已安全停机。")
                                  : slot_block_message_cn(slot_rep.blocked_reason, cfg.max_quality);
                detail::emit_warn(ctx, res.message);
                break;
            }
        }

        if (cfg.skip_animation) {
            if (auto sk = vision.detect_skip(fv, *ctx.mapper); sk.has_value() && (now - last_act) >= 0.40) {
                if (saw_reward_in_dish) {
                    ++res.dishes_completed;
                    ++res.rounds_completed;
                    detail::emit_ok(ctx, "完成第 " + std::to_string(res.dishes_completed) + " 道菜品");
                }
                (void)ctx.touch->click(sk->click_pt.x, sk->click_pt.y);
                ++res.skips;
                PETIT_DBG_LOG(ctx, "[COOK_ASSIST] skip_click count=" + std::to_string(res.skips) +
                                       " pt=(" + std::to_string(sk->click_pt.x) + "," +
                                       std::to_string(sk->click_pt.y) + ")");
                armed_until = now + 15.0;
                last_act = now;
                last_seen = now;
                saw_reward_in_dish = false;
                reward_miss_streak = 0;
                miracle_tracker.handled = false;
                ctx.clock->sleep_s(0.10);
                continue;
            }
        }

        if (cfg.auto_confirm && (armed || !cfg.skip_animation)) {
            if (auto rw = vision.detect_reward(fv, *ctx.mapper); rw.has_value() && (now - last_act) >= 0.40) {
                (void)miracle_tracker.try_capture(ctx, fv, res, &vision);
                if (ctx.should_stop()) break;
                (void)ctx.touch->click(safe_cont_pt.x, safe_cont_pt.y);
                ++res.rewards;
                PETIT_DBG_LOG(ctx, "[COOK_ASSIST] reward_click count=" + std::to_string(res.rewards));
                saw_reward_in_dish = true;
                reward_miss_streak = 0;
                last_act = now;
                last_seen = now;
                ctx.clock->sleep_s(0.10);
                continue;
            }
            if (saw_reward_in_dish && ++reward_miss_streak >= 2) {
                ++res.dishes_completed;
                ++res.rounds_completed;
                detail::emit_ok(ctx, "完成第 " + std::to_string(res.dishes_completed) +
                                         (max_dishes > 0 ? ("/" + std::to_string(max_dishes)) : "") + " 道菜品");
                saw_reward_in_dish = false;
                reward_miss_streak = 0;
                miracle_tracker.handled = false;
            }
            if (auto sh = vision.detect_showcase(fv, *ctx.mapper); sh.has_value() && (now - last_act) >= 0.22) {
                (void)miracle_tracker.try_capture(ctx, fv, res, &vision);
                if (ctx.should_stop()) break;
                (void)ctx.touch->click(safe_cont_pt.x, safe_cont_pt.y);
                ++res.showcases;
                last_act = now;
                last_seen = now;
            }
        }
        ctx.clock->sleep_s(armed ? 0.10 : 0.20);
    }

    if (res.message.empty()) {
        if (ctx.should_stop()) {
            res.ok = false;
            res.stop_reason = "manual_stop";
            res.message = "自动烹饪（辅助模式）已手动停止";
        } else {
            res.message = "自动烹饪（辅助模式）完成";
        }
    }
    res.message += "：菜品 " + std::to_string(res.dishes_completed) +
                   "，跳过 " + std::to_string(res.skips) +
                   "，领奖 " + std::to_string(res.rewards) +
                   "，展示 " + std::to_string(res.showcases);
    if (res.miracle_feast_screenshots > 0) {
        res.message += "，奇迹盛宴截图 " + std::to_string(res.miracle_feast_screenshots);
    }
    return res;
}

} // namespace petit::detail::cook

namespace petit {

// ---- PetitAutoCooking（经典自动烹饪辅助） ----

AutoCookingConfig AutoCookingConfig::from_json(std::string_view json_text) {
    AutoCookingConfig cfg{};
    if (json_text.empty()) return cfg;
    auto parsed = parse_json(json_text);
    if (!parsed.ok() || !parsed.value.is_object()) return cfg;
    const auto& o = parsed.value;
    if (o.find("max_dishes") != nullptr) {
        cfg.max_dishes = std::clamp(common::json_int(o, "max_dishes", 20), 0, 200);
    }
    cfg.skip_animation = common::json_bool(o, "skip_animation", cfg.skip_animation);
    cfg.auto_confirm = common::json_bool(o, "auto_confirm", cfg.auto_confirm);
    return cfg;
}

AutoCookingResult run_auto_cooking(TaskContext& ctx, const AutoCookingConfig& cfg) {
    AutoCookingResult res{};
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper || !ctx.vision) {
        res.ok = false;
        return res;
    }
    double armed_until = -1e9;
    double last_act = -1e9;
    double last_seen = ctx.clock->now_s();
    int reward_miss_streak = 0;
    bool saw_reward_in_dish = false;
    NetworkReconnectGuard net_guard{};

    while (!ctx.should_stop()) {
        PETIT_OP_ROUND(ctx);
        if (cfg.max_dishes > 0 && res.dishes_completed >= cfg.max_dishes) break;
        const double now = ctx.clock->now_s();
        if (cfg.idle_timeout_s > 0.0 && (now - last_seen) >= cfg.idle_timeout_s) break;

        auto cap = ctx.frames->capture();
        if (!cap.ok()) { res.ok = false; res.message = "截屏失败: " + cap.error; break; }
        const ImageView fv = cap.value.view();
        if (const auto nr = net_guard.check_throttled(
                ctx, fv, nullptr, 2.0, /*require_visual_hint=*/true, /*unconditional_ocr_interval_s=*/8.0);
            !nr.ok_to_continue()) {
            res.ok = false;
            res.error_code = nr.error_code;
            if (nr.is_fatal()) {
                res.interrupt_reason = "network_fatal";
            }
            res.message = nr.error_code.empty() ? nr.message : ("[" + nr.error_code + "] " + nr.message);
            break;
        } else if (nr.recovered()) {
            last_seen = ctx.clock->now_s();
            continue;
        }
        const bool armed = (now <= armed_until);
        const Point safe_cont_pt = CookingDetector::safe_continue_point(*ctx.mapper);

        // 安全食材槽品质巡检：允许普通与蓝色品质，检测到紫色/金色高阶食材立即安全停机。
        if (!armed) {
            const auto slot_rep = CookingDetector::inspect_ingredient_slots(fv, *ctx.mapper);
            if (slot_rep.blocked_reason == "purple_slot" || slot_rep.blocked_reason == "gold_slot") {
                res.message = (slot_rep.blocked_reason == "gold_slot")
                                  ? "检测到金色（顶级）食材槽位，安全停止自动烹饪"
                                  : "检测到紫色（特优）食材槽位，安全停止自动烹饪";
                detail::emit_warn(ctx, res.message);
                break;
            }
        }

        if (cfg.skip_animation) {
            if (auto sk = ctx.vision->cooking.detect_skip(fv, *ctx.mapper); sk && (now - last_act) >= 0.40) {
                if (saw_reward_in_dish) {
                    ++res.dishes_completed;
                    detail::emit_ok(ctx, "完成第 " + std::to_string(res.dishes_completed) + " 道菜品");
                }
                (void)ctx.touch->click(sk->click_pt.x, sk->click_pt.y);
                ++res.skips;
                PETIT_DBG_LOG(ctx, "[COOK_ASSIST] skip_click count=" + std::to_string(res.skips) +
                                       " pt=(" + std::to_string(sk->click_pt.x) + "," +
                                       std::to_string(sk->click_pt.y) + ")");
                armed_until = now + 15.0;
                last_act = now;
                last_seen = now;
                saw_reward_in_dish = false;
                reward_miss_streak = 0;
                ctx.clock->sleep_s(0.10);
                continue;
            }
        }
        if (cfg.auto_confirm && (armed || !cfg.skip_animation)) {
            if (auto rw = ctx.vision->cooking.detect_reward(fv, *ctx.mapper); rw && (now - last_act) >= 0.40) {
                (void)ctx.touch->click(safe_cont_pt.x, safe_cont_pt.y);
                ++res.rewards;
                PETIT_DBG_LOG(ctx, "[COOK_ASSIST] reward_click count=" + std::to_string(res.rewards));
                saw_reward_in_dish = true;
                reward_miss_streak = 0;
                last_act = now;
                last_seen = now;
                ctx.clock->sleep_s(0.10);
                continue;
            }
            if (saw_reward_in_dish && ++reward_miss_streak >= 2) {
                ++res.dishes_completed;
                detail::emit_ok(ctx, "完成第 " + std::to_string(res.dishes_completed) +
                                         (cfg.max_dishes > 0 ? ("/" + std::to_string(cfg.max_dishes)) : "") + " 道菜品");
                saw_reward_in_dish = false;
                reward_miss_streak = 0;
            }
            if (auto sh = ctx.vision->cooking.detect_showcase(fv, *ctx.mapper); sh && (now - last_act) >= 0.22) {
                (void)ctx.touch->click(safe_cont_pt.x, safe_cont_pt.y);
                ++res.showcases;
                last_act = now;
                last_seen = now;
            }
        }
        ctx.clock->sleep_s(armed ? 0.10 : 0.20);
    }
    if (res.message.empty()) {
        if (ctx.should_stop()) {
            res.ok = false;
            res.message = "已手动停止";
        } else {
            res.message = "自动烹饪完成";
        }
    }
    res.message += "：菜品 " + std::to_string(res.dishes_completed) +
                   "，跳过 " + std::to_string(res.skips) +
                   "，领奖 " + std::to_string(res.rewards) +
                   "，展示 " + std::to_string(res.showcases);
    return res;
}

} // namespace petit
