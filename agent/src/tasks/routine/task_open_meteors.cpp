#include "open_meteors_internal.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "petit/coastal_ai.hpp"
#include "petit/common/runtime/timing.hpp"
#include "petit/food_vision.hpp"
#include "petit/perception/frame_perception.hpp"
#include "petit/perception/ocr/ocr_utils.hpp"
#include "petit/png_loader.hpp"
#include "petit/services/overlay_guard.hpp"
#include "petit/tasks_v2.hpp"
#include "routine_common.hpp"
#include "../task_internal.hpp"

namespace petit {

namespace {

using namespace open_meteors_detail;

double clock_now_s(const TaskContext& ctx) {
    return (ctx.clock != nullptr) ? ctx.clock->now_s() : 0.0;
}

void sleep_ctx(TaskContext& ctx, double seconds) {
    (void)common::sleep_interruptible(
        ctx.clock,
        seconds,
        [&ctx]() { return ctx.should_stop(); },
        0.10);
}

std::vector<OcrHit> recognize_cached_roi(TaskContext& ctx,
                                         perception::FramePerception& fp,
                                         const Rect& roi) {
    if (!ctx.ocr || !fp.has_frame() || roi.empty()) return {};
    const auto res = fp.get_ocr_roi(*ctx.ocr, roi);
    return res.ok() ? res.value : std::vector<OcrHit>{};
}

bool is_bag_open(TaskContext& ctx,
                 const OpenMeteorsProfile& mp,
                 perception::FramePerception& fp,
                 double sx,
                 double sy) {
    if (!ctx.ocr || !fp.has_frame()) return false;
    const ImageView& frame = fp.frame();
    const Rect header_roi = scale_rect_ref(mp.bag_header_roi, sx, sy, frame.width(), frame.height());
    const auto header_hits = recognize_cached_roi(ctx, fp, header_roi);
    if (contains_any_keyword_vec(header_hits, mp.bag_tab_keywords)) {
        return true;
    }
    const Rect footer_roi = scale_rect_ref(mp.bag_footer_roi, sx, sy, frame.width(), frame.height());
    const auto footer_hits = recognize_cached_roi(ctx, fp, footer_roi);
    if (contains_any_keyword(footer_hits, {"默认顺序", "按品质", "按数量", "按获取", "排序"})) {
        return true;
    }
    const Rect meal_roi = scale_rect_ref(kBagMealPackRoi, sx, sy, frame.width(), frame.height());
    const auto meal_hits = recognize_cached_roi(ctx, fp, meal_roi);
    return contains_any_keyword(meal_hits, {"便携餐食包", "餐食包"});
}

bool is_bag_open(TaskContext& ctx, const OpenMeteorsProfile& mp, const ImageView& frame, double sx, double sy) {
    if (!ctx.ocr || frame.empty()) return false;
    perception::FramePerception fp;
    fp.reset_for_frame(frame, 1);
    return is_bag_open(ctx, mp, fp, sx, sy);
}

bool is_consumables_tab_active(TaskContext& ctx,
                               const OpenMeteorsProfile& mp,
                               perception::FramePerception& fp,
                               double sx,
                               double sy) {
    if (!ctx.ocr || !fp.has_frame()) return false;
    const ImageView& frame = fp.frame();
    const Rect header_roi = scale_rect_ref(mp.bag_header_roi, sx, sy, frame.width(), frame.height());
    const auto header_hits = recognize_cached_roi(ctx, fp, header_roi);
    return contains_any_keyword(header_hits, {"消耗品"});
}

bool ensure_bag_consumables_open(TaskContext& ctx, const OpenMeteorsProfile& mp) {
    if (!ctx.frames || !ctx.touch || !ctx.ocr) return false;
    // 同帧共享 FramePerception 缓存：is_consumables_tab_active 与 is_bag_open 复用同一 header_roi OCR 结果，
    // 消除每轮切页/开包探测对同一 header_roi 的重复 PP-OCRv6 推理。
    perception::FramePerception fp;
    std::uint64_t frame_seq = 0;
    for (int attempt = 0; attempt < 4 && !ctx.should_stop(); ++attempt) {
        auto cap = ctx.frames->capture();
        if (!cap.ok() || cap.value.empty()) return false;
        double sx = 1.0, sy = 1.0;
        compute_frame_scales(cap.value.view(), sx, sy);
        fp.reset_for_frame(cap.value.view(), ++frame_seq);

        if (is_consumables_tab_active(ctx, mp, fp, sx, sy)) {
            return true;
        }
        if (is_bag_open(ctx, mp, fp, sx, sy)) {
            fp.detach_frame();
            const Point tab_pt = scale_point_ref(mp.consumables_tab_pt, sx, sy, cap.value.width(), cap.value.height());
            ctx.touch->click(tab_pt.x, tab_pt.y);
            sleep_ctx(ctx, 0.45);
            continue;
        }

        // 从主 HUD 打开背包。
        const Rect hud_roi = scale_rect_ref(mp.hud_entry_roi, sx, sy, cap.value.width(), cap.value.height());
        const auto hud_hits = recognize_cached_roi(ctx, fp, hud_roi);
        fp.detach_frame();
        const auto bag_btn = find_action_button(hud_hits, "背包");
        const Point bag_pt = (bag_btn.has_value() && !bag_btn->box.empty())
                                 ? bag_btn->box.center()
                                 : scale_point_ref(mp.hud_fallback_pt, sx, sy, cap.value.width(), cap.value.height());
        ctx.touch->click(bag_pt.x, bag_pt.y);
        sleep_ctx(ctx, 0.75);
    }

    if (ctx.should_stop()) return false;
    auto cap = ctx.frames->capture();
    if (!cap.ok() || cap.value.empty()) return false;
    double sx = 1.0, sy = 1.0;
    compute_frame_scales(cap.value.view(), sx, sy);
    fp.reset_for_frame(cap.value.view(), ++frame_seq);
    return is_consumables_tab_active(ctx, mp, fp, sx, sy);
}

void scroll_bag_grid(TaskContext& ctx, const ImageView& frame, bool down) {
    if (!ctx.touch || frame.empty()) return;
    double sx = 1.0, sy = 1.0;
    compute_frame_scales(frame, sx, sy);
    const Point p_start = scale_point_ref(down ? kBagSwipeDownStart : kBagSwipeDownEnd, sx, sy, frame.width(), frame.height());
    const Point p_end = scale_point_ref(down ? kBagSwipeDownEnd : kBagSwipeDownStart, sx, sy, frame.width(), frame.height());
    ctx.touch->swipe(p_start.x, p_start.y, p_end.x, p_end.y, 260);
    sleep_ctx(ctx, 0.45);
}

void scroll_bag_to_top(TaskContext& ctx, const OpenMeteorsProfile& mp) {
    if (!ctx.frames || !ctx.touch) return;
    for (int i = 0; i < 4 && !ctx.should_stop(); ++i) {
        auto before = ctx.frames->capture();
        if (!before.ok() || before.value.empty()) return;
        double sx = 1.0, sy = 1.0;
        compute_frame_scales(before.value.view(), sx, sy);
        const Rect grid_roi = scale_rect_ref(mp.bag_grid_roi, sx, sy, before.value.width(), before.value.height());
        scroll_bag_grid(ctx, before.value.view(), /*down=*/false);
        auto after = ctx.frames->capture();
        if (!after.ok() || after.value.empty()) return;
        if (!bag_grid_changed(before.value.view(), after.value.view(), grid_roi)) {
            break;
        }
    }
}

void close_bag_to_main_hud(TaskContext& ctx, const OpenMeteorsProfile& mp) {
    if (!ctx.frames || !ctx.touch || !ctx.ocr) return;
    for (int i = 0; i < 3 && !ctx.should_stop(); ++i) {
        auto cap = ctx.frames->capture();
        if (!cap.ok() || cap.value.empty()) return;
        double sx = 1.0, sy = 1.0;
        compute_frame_scales(cap.value.view(), sx, sy);
        if (!is_bag_open(ctx, mp, cap.value.view(), sx, sy)) return;
        const Point close_pt = scale_point_ref(mp.close_x_pt, sx, sy, cap.value.width(), cap.value.height());
        ctx.touch->click(close_pt.x, close_pt.y);
        sleep_ctx(ctx, 0.45);
    }
}

void dismiss_blocking_modal(TaskContext& ctx, const ImageView& frame, double sx, double sy) {
    if (!ctx.touch || !ctx.ocr || frame.empty()) return;
    if (ctx.mapper != nullptr) {
        services::ServiceContext sctx = detail::make_service_context(ctx);
        services::GuardPolicy policy = services::GuardPolicy::standard();
        policy.release_joystick_before_act = false;
        perception::FramePerception fp;
        fp.reset_for_frame(frame, 1);
        services::OverlayEvalOptions opts{};
        opts.check_network_modal = false;
        opts.check_incoming_call = false;
        opts.check_friend_summary = false;
        services::OverlayGuard guard{};
        const auto v = guard.evaluate_overlay(fp, sctx, policy, clock_now_s(ctx), opts);
        if (v.kind == services::OverlayKind::PaymentRiskBlocked ||
            v.kind == services::OverlayKind::NetworkFatalRisk) {
            detail::emit_warn(ctx, "[GUARD_PAYMENT_RISK_BLOCKED] 自动打开流星弹窗命中付费/退出风险词，已零点击阻断");
            return;
        }
    }
    const Rect confirm_roi = scale_rect_ref(kBlockingConfirmRoi, sx, sy, frame.width(), frame.height());
    const auto hits = ctx.ocr->recognize(frame, confirm_roi);
    if (!routine::is_popup_texts_payment_or_exit_safe(perception::extract_ocr_texts(hits))) {
        detail::emit_warn(ctx, "[GUARD_PAYMENT_RISK_BLOCKED] 自动打开流星弹窗命中付费/退出风险词，已零点击阻断");
        return;
    }
    for (const std::string_view kw : {"确定", "确认", "知道了", "关闭", "取消"}) {
        if (auto btn = find_action_button(hits, kw); btn.has_value() && !btn->box.empty()) {
            const Point c = btn->box.center();
            ctx.touch->click(c.x, c.y);
            sleep_ctx(ctx, 0.4);
            return;
        }
    }
    const Point safe_pt = scale_point_ref(kSafeEmptyPt, sx, sy, frame.width(), frame.height());
    ctx.touch->click(safe_pt.x, safe_pt.y);
    sleep_ctx(ctx, 0.4);
}

enum class PostcardOutcome {
    Claimed,
    BlockedFull,
    Timeout,
    Stopped,
};

PostcardOutcome wait_and_claim_postcard(TaskContext& ctx, const OpenMeteorsProfile& mp, MeteorKind expected_kind) {
    const double started = clock_now_s(ctx);
    const double deadline = started + mp.postcard_timeout_s;
    bool clicked_claim = false;
    bool retried_open = false;

    while (!ctx.should_stop()) {
        auto cap = ctx.frames->capture();
        if (!cap.ok() || cap.value.empty()) {
            return PostcardOutcome::Timeout;
        }
        const ImageView fv = cap.value.view();
        double sx = 1.0, sy = 1.0;
        compute_frame_scales(fv, sx, sy);

        const Rect prompt_roi = scale_rect_ref(mp.blocking_prompt_roi, sx, sy, fv.width(), fv.height());
        const auto prompt_hits = ctx.ocr->recognize(fv, prompt_roi);
        if (contains_any_keyword_vec(prompt_hits, mp.blocking_keywords)) {
            dismiss_blocking_modal(ctx, fv, sx, sy);
            return PostcardOutcome::BlockedFull;
        }

        const Rect claim_roi = scale_rect_ref(mp.postcard_claim_roi, sx, sy, fv.width(), fv.height());
        const auto claim_hits = ctx.ocr->recognize(fv, claim_roi);
        if (auto claim_btn = find_action_button(claim_hits, "领取", {"已领取", "无法领取"});
            claim_btn.has_value() && !claim_btn->box.empty()) {
            const Point c = claim_btn->box.center();
            ctx.touch->click(c.x, c.y);
            sleep_ctx(ctx, 0.55);
            clicked_claim = true;
            break;
        }

        const double elapsed = clock_now_s(ctx) - started;
        if (!retried_open && elapsed >= kOpenRetryAfterS) {
            const Rect title_roi = scale_rect_ref(kDetailTitleRoi, sx, sy, fv.width(), fv.height());
            const auto title_hits = ctx.ocr->recognize(fv, title_roi);
            if (classify_meteor_detail_title(title_hits) == expected_kind) {
                const Rect open_roi = scale_rect_ref(mp.detail_open_roi, sx, sy, fv.width(), fv.height());
                const auto open_hits = ctx.ocr->recognize(fv, open_roi);
                if (auto open_btn = find_action_button(open_hits, "打开");
                    open_btn.has_value() && !open_btn->box.empty()) {
                    const Point c = open_btn->box.center();
                    ctx.touch->click(c.x, c.y);
                    sleep_ctx(ctx, 0.45);
                    retried_open = true;
                    continue;
                }
            }
        }

        if (clock_now_s(ctx) >= deadline) {
            return PostcardOutcome::Timeout;
        }
        sleep_ctx(ctx, 0.25);
    }

    if (ctx.should_stop()) return PostcardOutcome::Stopped;
    if (!clicked_claim) return PostcardOutcome::Timeout;

    // 等待明信片淡出并回到背包界面。
    const double return_deadline = clock_now_s(ctx) + kReturnBagTimeoutS;
    bool retried_claim = false;
    while (!ctx.should_stop()) {
        auto cap = ctx.frames->capture();
        if (!cap.ok() || cap.value.empty()) {
            return PostcardOutcome::Claimed;
        }
        const ImageView fv = cap.value.view();
        double sx = 1.0, sy = 1.0;
        compute_frame_scales(fv, sx, sy);

        if (is_bag_open(ctx, mp, fv, sx, sy)) {
            return PostcardOutcome::Claimed;
        }
        if (!retried_claim) {
            const Rect claim_roi = scale_rect_ref(mp.postcard_claim_roi, sx, sy, fv.width(), fv.height());
            const auto claim_hits = ctx.ocr->recognize(fv, claim_roi);
            if (auto claim_btn = find_action_button(claim_hits, "领取", {"已领取", "无法领取"});
                claim_btn.has_value() && !claim_btn->box.empty()) {
                const Point c = claim_btn->box.center();
                ctx.touch->click(c.x, c.y);
                sleep_ctx(ctx, 0.55);
                retried_claim = true;
                continue;
            }
        }
        if (ctx.mapper != nullptr && routine::has_reward_popup_overlay(ctx, fv)) {
            if (routine::dismiss_reward_popup(ctx, /*max_taps=*/3, /*assume_clicked=*/true) < 0) {
                detail::emit_warn(ctx, "[GUARD_PAYMENT_RISK_BLOCKED] 自动打开流星领奖弹窗命中付费/退出风险词或清窗异常，已安全阻断");
                return PostcardOutcome::BlockedFull;
            }
            sleep_ctx(ctx, 0.25);
            continue;
        }
        if (clock_now_s(ctx) >= return_deadline) {
            return PostcardOutcome::Claimed;
        }
        sleep_ctx(ctx, 0.25);
    }

    return PostcardOutcome::Stopped;
}

bool is_skipped_point(const Point& pt, const std::vector<Point>& skipped, int rx, int ry) {
    for (const auto& s : skipped) {
        if (std::abs(pt.x - s.x) <= rx && std::abs(pt.y - s.y) <= ry) {
            return true;
        }
    }
    return false;
}

}  // namespace

OpenMeteorsResult run_open_meteors(
    TaskContext& ctx,
    const OpenMeteorsConfig& cfg,
    const Image* flying_tpl_override,
    const Image* drifting_tpl_override) {
    OpenMeteorsResult res;
    if (!ctx.frames || !ctx.touch || !ctx.ocr || !ctx.clock) {
        res.stop_reason = "missing_runtime";
        res.message = "【自动打开流星】运行上下文缺失，无法执行。";
        return res;
    }
    routine::sync_claim_vision_from_resolver(ctx.resolver);

    Image loaded_fly;
    Image loaded_dri;
    const Image* fly_ptr = flying_tpl_override;
    const Image* dri_ptr = drifting_tpl_override;

    if (fly_ptr == nullptr && ctx.resolver != nullptr) {
        if (auto p = ctx.resolver->resolve_image("ui/meteor_flying.png"); p.has_value()) {
            if (auto img = load_png_file(*p); img.ok() && !img.value.empty()) {
                loaded_fly = std::move(img.value);
                fly_ptr = &loaded_fly;
            }
        }
    }
    if (dri_ptr == nullptr && ctx.resolver != nullptr) {
        if (auto p = ctx.resolver->resolve_image("ui/meteor_drifting.png"); p.has_value()) {
            if (auto img = load_png_file(*p); img.ok() && !img.value.empty()) {
                loaded_dri = std::move(img.value);
                dri_ptr = &loaded_dri;
            }
        }
    }

    const BackpackItemRecognizer* recognizer =
        (ctx.coastal_ai != nullptr) ? ctx.coastal_ai->resolve_backpack_item_recognizer(ctx.resolver) : nullptr;
    const bool has_model_recognizer =
        recognizer != nullptr && recognizer->ready() && !recognizer->circuit_open();

    const bool need_fly = kind_allowed(MeteorKind::Flying, cfg.meteor_types);
    const bool need_dri = kind_allowed(MeteorKind::Drifting, cfg.meteor_types);
    if (!has_model_recognizer &&
        ((need_fly && (fly_ptr == nullptr || fly_ptr->empty())) ||
         (need_dri && (dri_ptr == nullptr || dri_ptr->empty())))) {
        res.stop_reason = "missing_template";
        res.message = "缺少流星图标模板资源，无法执行【自动打开流星】。";
        detail::emit_err(ctx, res.message);
        return res;
    }

    const OpenMeteorsProfile mp = load_open_meteors_profile(ctx.resolver);
    const int limit = OpenMeteorsConfig::parse_max_open(cfg.max_open);
    const int effective_limit = (limit > 0) ? std::min(limit, OpenMeteorsConfig::kHardMaxOpen)
                                            : OpenMeteorsConfig::kHardMaxOpen;

    detail::emit_info(ctx, "开始执行【自动打开流星】……");

    if (!ensure_bag_consumables_open(ctx, mp)) {
        if (ctx.should_stop()) {
            res.stop_reason = "stopped";
            res.message = "【自动打开流星】已停止。";
            return res;
        }
        res.stop_reason = "bag_open_failed";
        res.message = "未能打开背包或切换到「消耗品」页签，已安全退出。";
        detail::emit_err(ctx, res.message);
        close_bag_to_main_hud(ctx, mp);
        return res;
    }

    scroll_bag_to_top(ctx, mp);

    std::vector<Point> skipped_points;
    int scroll_pages = 0;
    int no_change_scrolls = 0;
    int consecutive_failures = 0;
    std::string stop_reason = "completed";
    NetworkReconnectGuard net_guard{};

    while (!ctx.should_stop()) {
        PETIT_OP_ROUND(ctx);
        PETIT_OP_SPAN(common::OpCategory::Action, "open_meteor");
        if (res.total_opened() >= effective_limit) {
            stop_reason = (limit > 0) ? "max_open_reached" : "hard_limit_reached";
            break;
        }

        auto cap = ctx.frames->capture();
        if (!cap.ok() || cap.value.empty()) {
            stop_reason = "capture_failed";
            break;
        }
        if (const int net_rc = routine::check_network_result(
                ctx, net_guard, cap.value.view(), res, nullptr,
                /*throttled=*/true, /*require_visual_hint=*/true);
            net_rc < 0) {
            return res;
        } else if (net_rc > 0) {
            skipped_points.clear();
            continue;
        }

        double sx = 1.0, sy = 1.0;
        compute_frame_scales(cap.value.view(), sx, sy);

        if (!is_bag_open(ctx, mp, cap.value.view(), sx, sy)) {
            PETIT_DBG_LOG(ctx, "[METEOR] bag_not_open_reopen");
            if (!ensure_bag_consumables_open(ctx, mp)) {
                stop_reason = ctx.should_stop() ? "stopped" : "bag_lost";
                if (!ctx.should_stop()) {
                    detail::emit_warn(ctx, "【自动打开流星】背包界面丢失且重开失败，安全退出。");
                }
                break;
            }
            cap = ctx.frames->capture();
            if (!cap.ok() || cap.value.empty()) {
                stop_reason = "capture_failed";
                break;
            }
            compute_frame_scales(cap.value.view(), sx, sy);
        }

        const ImageView fly_view = (fly_ptr != nullptr && !fly_ptr->empty()) ? fly_ptr->view() : ImageView{};
        const ImageView dri_view = (dri_ptr != nullptr && !dri_ptr->empty()) ? dri_ptr->view() : ImageView{};
        const auto candidates = detect_meteors_in_grid(
            cap.value.view(),
            fly_view.empty() ? nullptr : &fly_view,
            dri_view.empty() ? nullptr : &dri_view,
            cfg.meteor_types,
            sx,
            sy,
            mp.match_thr,
            mp.bag_grid_roi,
            recognizer);

        const int skip_rx = std::max(16, static_cast<int>(std::lround(24.0 * sx)));
        const int skip_ry = std::max(16, static_cast<int>(std::lround(24.0 * sy)));

        std::optional<MeteorCandidate> next_cand;
        for (const auto& c : candidates) {
            if (!is_skipped_point(c.center, skipped_points, skip_rx, skip_ry)) {
                next_cand = c;
                break;
            }
        }

        if (!next_cand.has_value()) {
            if (scroll_pages >= mp.max_scroll_pages) {
                stop_reason = "max_scroll_pages";
                break;
            }
            const Rect grid_roi = scale_rect_ref(mp.bag_grid_roi, sx, sy, cap.value.width(), cap.value.height());
            scroll_bag_grid(ctx, cap.value.view(), /*down=*/true);
            auto after = ctx.frames->capture();
            if (after.ok() && !after.value.empty() &&
                bag_grid_changed(cap.value.view(), after.value.view(), grid_roi)) {
                ++scroll_pages;
                PETIT_DBG_LOG(ctx, "[METEOR] bag_scroll_page=" + std::to_string(scroll_pages) +
                                       " raw_cands=" + std::to_string(candidates.size()));
                no_change_scrolls = 0;
                skipped_points.clear();
            } else {
                ++no_change_scrolls;
                if (no_change_scrolls >= 2) {
                    stop_reason = "completed";
                    break;
                }
            }
            continue;
        }

        // Stage 2: 点击候选格子并通过 OCR 校验详情气泡标题。
        ctx.touch->click(next_cand->center.x, next_cand->center.y);
        sleep_ctx(ctx, 0.45);
        if (ctx.should_stop()) {
            stop_reason = "stopped";
            break;
        }

        std::optional<MeteorKind> confirmed_kind;
        Image detail_frame;
        for (int verify_try = 0; verify_try < 2 && !ctx.should_stop(); ++verify_try) {
            auto dcap = ctx.frames->capture();
            if (!dcap.ok() || dcap.value.empty()) break;
            double dsx = 1.0, dsy = 1.0;
            compute_frame_scales(dcap.value.view(), dsx, dsy);
            const Rect title_roi = scale_rect_ref(kDetailTitleRoi, dsx, dsy, dcap.value.width(), dcap.value.height());
            const auto title_hits = ctx.ocr->recognize(dcap.value.view(), title_roi);
            auto k = classify_meteor_detail_title(title_hits);
            if (k.has_value() && kind_allowed(*k, cfg.meteor_types)) {
                confirmed_kind = k;
                detail_frame = std::move(dcap.value);
                break;
            }
            sleep_ctx(ctx, 0.25);
        }

        if (ctx.should_stop()) {
            stop_reason = "stopped";
            break;
        }
        if (!confirmed_kind.has_value() || detail_frame.empty()) {
            PETIT_DBG_LOG(ctx, "[METEOR] detail_verify_miss pt=(" + std::to_string(next_cand->center.x) +
                                   "," + std::to_string(next_cand->center.y) + ") score=" +
                                   std::to_string(static_cast<int>(std::lround(next_cand->score * 100.0))) + "%");
            skipped_points.push_back(next_cand->center);
            continue;
        }

        // Stage 3: 在详情气泡内定位并点击「打开」。
        double dsx = 1.0, dsy = 1.0;
        compute_frame_scales(detail_frame.view(), dsx, dsy);
        const Rect open_roi = scale_rect_ref(mp.detail_open_roi, dsx, dsy, detail_frame.width(), detail_frame.height());
        const auto open_hits = ctx.ocr->recognize(detail_frame.view(), open_roi);
        const auto open_btn = find_action_button(open_hits, "打开");
        if (!open_btn.has_value() || open_btn->box.empty()) {
            skipped_points.push_back(next_cand->center);
            ++consecutive_failures;
            if (consecutive_failures >= mp.max_open_failures) {
                stop_reason = "open_button_missing";
                break;
            }
            continue;
        }

        const Point open_pt = open_btn->box.center();
        ctx.touch->click(open_pt.x, open_pt.y);
        sleep_ctx(ctx, 0.45);

        const PostcardOutcome outcome = wait_and_claim_postcard(ctx, mp, *confirmed_kind);
        if (outcome == PostcardOutcome::Stopped) {
            stop_reason = "stopped";
            break;
        }
        if (outcome == PostcardOutcome::BlockedFull) {
            stop_reason = "backpack_full";
            break;
        }
        if (outcome == PostcardOutcome::Claimed) {
            if (*confirmed_kind == MeteorKind::Flying) {
                ++res.opened_flying;
            } else {
                ++res.opened_drifting;
            }
            consecutive_failures = 0;
            no_change_scrolls = 0;
            skipped_points.clear();
            detail::emit_info(
                ctx,
                std::string("已打开 ") + meteor_kind_cn(*confirmed_kind) +
                    "（累计 " + std::to_string(res.total_opened()) + " 个：飞流星 " +
                    std::to_string(res.opened_flying) + "，漂流星 " +
                    std::to_string(res.opened_drifting) + "）。");
            continue;
        }

        skipped_points.push_back(next_cand->center);
        ++consecutive_failures;
        if (consecutive_failures >= mp.max_open_failures) {
            stop_reason = "postcard_timeout";
            break;
        }
    }

    if (ctx.should_stop()) {
        stop_reason = "stopped";
    } else {
        close_bag_to_main_hud(ctx, mp);
    }

    res.stop_reason = stop_reason;
    res.succeeded = (stop_reason == "completed" ||
                     stop_reason == "max_open_reached" ||
                     stop_reason == "hard_limit_reached" ||
                     stop_reason == "backpack_full" ||
                     stop_reason == "max_scroll_pages");

    const int total = res.total_opened();
    const std::string stats = "飞流星 " + std::to_string(res.opened_flying) +
                              " 个，漂流星 " + std::to_string(res.opened_drifting) + " 个";
    if (stop_reason == "stopped") {
        res.message = "【自动打开流星】已停止：本次共打开 " + std::to_string(total) + " 个流星（" + stats + "）。";
    } else if (!res.succeeded) {
        res.message = "【自动打开流星】执行失败（" + stop_reason + "）：本次已打开 " +
                      std::to_string(total) + " 个流星（" + stats + "）。";
    } else if (stop_reason == "backpack_full") {
        res.message = "【自动打开流星】检测到背包已满或无法继续打开，已安全停止：本次共打开 " +
                      std::to_string(total) + " 个流星（" + stats + "）。";
    } else if (stop_reason == "max_open_reached") {
        res.message = "【自动打开流星】已达到单次上限（" + std::to_string(limit) +
                      " 个）：本次共打开 " + std::to_string(total) + " 个流星（" + stats + "）。";
    } else if (total == 0) {
        res.message = "【自动打开流星】完成：背包消耗品中未发现可打开的目标流星。";
    } else {
        res.message = "【自动打开流星】完成：共打开 " + std::to_string(total) + " 个流星（" + stats + "）。";
    }

    return res;
}

}  // namespace petit
