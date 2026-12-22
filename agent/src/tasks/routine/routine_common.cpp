#include "routine_common.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "petit/common/json/json_extract.hpp"
#include "petit/common/text/ascii_str.hpp"
#include "petit/json_lite.hpp"

namespace petit::routine {

namespace {

struct RoutineCommonProfile {
    double exit_subapp_close_x_threshold = 0.78;
    double exit_subapp_timeout_s = 2.0;
    common::Rect720 unity_kb_bottom_btn_roi{1120, 600, 160, 120};
    std::vector<std::string> unity_kb_keywords = {"确定", "完成", "Done", "DONE"};
    common::Rect720 left_memo_roi{16, 105, 385, 215};
    common::Point720 left_memo_log_icon_pt{88.0, 138.0};
    common::Point720 left_memo_app_fallback_pt{408.0, 413.0};
    common::Point720 left_memo_close_fallback_pt{1212.0, 52.0};
    std::vector<std::string> left_memo_no_track_kws = {
        "暂无追踪", "查看备忘录", "未追踪", "获得", "钓获", "上鱼", "体力", "背包", "鱼线",
    };
    std::vector<std::string> left_memo_pinned_footprint_kws = {
        "每日当季足迹", "当季足迹", "每日足迹", "每日當季足跡", "當季足跡",
        "沙滩拾取", "沙灘拾取", "今日伐木", "星空街市", "收获10朵", "收穫10朵",
    };
};

std::shared_ptr<const RoutineCommonProfile> load_routine_common_profile(const ResourceResolver* resolver) {
    static const auto kDef = std::make_shared<const RoutineCommonProfile>();
    if (resolver == nullptr) return kDef;
    struct CacheEntry {
        std::string fingerprint;
        std::shared_ptr<const RoutineCommonProfile> prof;
    };
    static std::mutex g_mtx;
    static CacheEntry g_cache;
    const std::string fp = common::TaskProfile::layer_fingerprint(resolver, "task_profiles/routine.json");
    {
        std::lock_guard<std::mutex> lk(g_mtx);
        if (g_cache.fingerprint == fp && g_cache.prof != nullptr) {
            return g_cache.prof;
        }
    }
    const auto prof = common::TaskProfile::load(resolver, "task_profiles/routine.json");
    const auto sec = prof.root().section("routine_common");
    auto cfg = std::make_shared<RoutineCommonProfile>();
    const RoutineCommonProfile def{};
    cfg->exit_subapp_close_x_threshold =
        sec.read_double("exit_subapp_close_x_threshold", def.exit_subapp_close_x_threshold, 0.30, 0.99);
    cfg->exit_subapp_timeout_s =
        sec.read_double("exit_subapp_timeout_s", def.exit_subapp_timeout_s, 0.25, 10.0);
    cfg->unity_kb_bottom_btn_roi = sec.read_rect720("unity_kb_bottom_btn_roi", 1120, 600, 160, 120);
    cfg->unity_kb_keywords = sec.read_string_list("unity_kb_keywords", def.unity_kb_keywords, true);
    cfg->left_memo_roi = sec.read_rect720("left_memo_roi", 16, 105, 385, 215);
    cfg->left_memo_log_icon_pt = sec.read_point720("left_memo_log_icon_pt", 88.0, 138.0);
    cfg->left_memo_app_fallback_pt = sec.read_point720("left_memo_app_fallback_pt", 408.0, 413.0);
    cfg->left_memo_close_fallback_pt = sec.read_point720("left_memo_close_fallback_pt", 1212.0, 52.0);
    cfg->left_memo_no_track_kws = sec.read_string_list("left_memo_no_track_kws", def.left_memo_no_track_kws, true);
    cfg->left_memo_pinned_footprint_kws =
        sec.read_string_list("left_memo_pinned_footprint_kws", def.left_memo_pinned_footprint_kws, true);
    std::shared_ptr<const RoutineCommonProfile> out = std::move(cfg);
    {
        std::lock_guard<std::mutex> lk(g_mtx);
        g_cache.fingerprint = fp;
        g_cache.prof = out;
    }
    return out;
}

} // namespace

void sync_claim_vision_from_resolver(const ResourceResolver* resolver) {
    static std::mutex g_mtx;
    static std::string g_last_fp;
    static bool g_initialized = false;
    const std::string fp = common::TaskProfile::layer_fingerprint(resolver, "task_profiles/l2_guards.json");
    {
        std::lock_guard<std::mutex> lk(g_mtx);
        if (g_initialized && g_last_fp == fp) {
            return;
        }
    }
    if (resolver == nullptr) {
        ClaimVision::reset_profile_defaults();
    } else {
        const auto prof = common::TaskProfile::load(resolver, "task_profiles/l2_guards.json");
        if (prof.has_data()) {
            ClaimVision::configure_from_profile(prof);
        } else {
            ClaimVision::reset_profile_defaults();
        }
    }
    std::lock_guard<std::mutex> lk(g_mtx);
    g_last_fp = fp;
    g_initialized = true;
}

void mark_capture_failed(ClaimTaskResult& res, std::string_view stage, std::string_view err) {
    res.ok = false;
    res.message = std::string(stage) + "截屏失败" + (err.empty() ? std::string{} : (": " + std::string(err)));
}

std::optional<Image> capture_frame_checked(TaskContext& ctx, ClaimTaskResult& res, std::string_view stage) {
    auto cap = ctx.frames->capture();
    if (!cap.ok() || cap.value.empty()) {
        mark_capture_failed(res, stage, cap.error);
        return std::nullopt;
    }
    return std::move(cap.value);
}

bool click_target_checked(TaskContext& ctx, const std::optional<OcrHit>& hit, const Point& fallback) {
    if (!ctx.touch || ctx.should_stop()) return false;
    const Point pt = (hit.has_value() && !hit->box.empty()) ? hit->box.center() : fallback;
    return ctx.touch->click(pt.x, pt.y);
}

bool has_reward_popup_overlay(TaskContext& ctx, const ImageView& fv) {
    if (!ctx.ocr || !ctx.mapper || fv.empty()) return false;
    const auto p_hits = detail::ocr_roi(ctx, fv, ctx.mapper->roi("reward_prompt"));
    if (ClaimVision::is_reward_popup_prompt(p_hits)) return true;
    const auto t_hits = detail::ocr_roi(ctx, fv, ctx.mapper->roi("reward_title"));
    return ClaimVision::is_reward_popup_title(t_hits);
}

bool is_popup_texts_payment_or_exit_safe(const std::vector<std::string>& texts) {
    if (texts.empty()) return true;
    const auto& lexicon = perception::default_ui_lexicon();
    const bool is_bp = lexicon.contains_any(texts, perception::LexiconCategory::BattlePassTitle);
    // 保留每日福利卡低天数续期提醒过滤，避免安全每日领奖弹窗被误判付费阻断；战令弹窗保持全量严检。
    const std::vector<std::string> pay_check =
        is_bp ? texts : filter_daily_card_low_days_renewal_lines(texts);
    return !has_blocking_overlay_forbid_texts(texts) &&
           !lexicon.has_exit_forbid(texts) &&
           !lexicon.has_payment_or_forbid_risk(pay_check) &&
           !lexicon.contains_any(pay_check, perception::LexiconCategory::BattlePassPayForbid);
}

int dismiss_reward_popup(TaskContext& ctx, int max_taps, bool assume_clicked) {
    const RewardPopupGuardResult gd = assume_clicked
                                          ? guard_post_reward_click(ctx, max_taps, /*allow_back_fallback=*/true)
                                          : guard_dismiss_reward_popup(ctx, max_taps, /*allow_back_fallback=*/true);
    if (gd.blocked_unsafe || gd.limit_exceeded || (!gd.cleared && !ctx.should_stop())) {
        return -1;
    }
    return gd.dismissed_clicks + gd.back_fallbacks;
}

int dismiss_reward_popup(TaskContext& ctx,
                         ClaimTaskResult& res,
                         std::string_view stage,
                         int max_taps,
                         bool assume_clicked) {
    const RewardPopupGuardResult gd = assume_clicked
                                          ? guard_post_reward_click(ctx, max_taps, /*allow_back_fallback=*/true)
                                          : guard_dismiss_reward_popup(ctx, max_taps, /*allow_back_fallback=*/true);
    const int dismissed = gd.dismissed_clicks + gd.back_fallbacks;
    res.popups_dismissed += dismissed;
    if (gd.blocked_unsafe || gd.limit_exceeded || (!gd.cleared && !ctx.should_stop())) {
        res.ok = false;
        res.message = std::string(stage) + "清弹窗异常" +
                      (gd.stop_reason.empty() ? std::string{} : (": " + gd.stop_reason));
        return -1;
    }
    return dismissed;
}

ClaimVerifyStatus click_and_verify_claim(TaskContext& ctx,
                                         ClaimTaskResult& res,
                                         std::string_view stage_prefix,
                                         const Point& click_pt,
                                         double post_click_sleep_s,
                                         const Rect& sig_roi,
                                         const ImageView& before_frame,
                                         const std::function<bool(const ImageView&)>& extra_gone_check) {
    if (!ctx.touch || ctx.should_stop()) return ClaimVerifyStatus::Aborted;
    const Image before_sig = ClaimVision::header_signature(before_frame, sig_roi);
    if (!ctx.touch->click(click_pt.x, click_pt.y)) {
        return ClaimVerifyStatus::TouchFailed;
    }
    ctx.clock->sleep_s(post_click_sleep_s);
    const int popped = dismiss_reward_popup(ctx, res, std::string(stage_prefix) + "领取后", 4, /*assume_clicked=*/true);
    if (popped < 0) return ClaimVerifyStatus::Aborted;
    if (popped > 0) return ClaimVerifyStatus::Verified;
    if (ctx.should_stop()) return ClaimVerifyStatus::Aborted;

    auto post_frame = capture_frame_checked(ctx, res, std::string(stage_prefix) + "领后确认");
    if (!post_frame.has_value()) return ClaimVerifyStatus::Aborted;
    const ImageView pfv = post_frame->view();
    const bool extra_ok = extra_gone_check && extra_gone_check(pfv);
    const bool roi_changed = !ClaimVision::is_same_header(
        before_sig.view(), ClaimVision::header_signature(pfv, sig_roi).view());
    return (extra_ok || roi_changed) ? ClaimVerifyStatus::Verified : ClaimVerifyStatus::Unverified;
}

bool badge_near_point(const std::vector<BadgeHit>& badges, const Point& ref, double radius) {
    for (const auto& b : badges) {
        if (std::hypot(static_cast<double>(b.center.x - ref.x),
                       static_cast<double>(b.center.y - ref.y)) <= radius) {
            return true;
        }
    }
    return false;
}

bool point_in_tried(const Point& pt, const std::vector<Point>& tried, double min_dist) {
    for (const auto& t : tried) {
        if (std::hypot(static_cast<double>(pt.x - t.x), static_cast<double>(pt.y - t.y)) <= min_dist) {
            return true;
        }
    }
    return false;
}

int parse_max_rounds(std::string_view json_text, int def_val, int max_val) {
    if (json_text.empty()) return def_val;
    auto parsed = parse_json(json_text);
    if (!parsed.ok() || !parsed.value.is_object()) return def_val;
    if (parsed.value.find("max_rounds") != nullptr) {
        return std::clamp(common::json_int(parsed.value, "max_rounds", def_val), 1, max_val);
    }
    return def_val;
}

void exit_subapp_to_world(TaskContext& ctx,
                          ClaimTaskResult& res,
                          std::string_view pre_dismiss_stage,
                          const std::function<bool(const ImageView&)>& in_subapp,
                          bool pre_dismiss_before_exit,
                          std::string_view retry_warn_msg) {
    if (!res.ok || ctx.should_stop()) return;
    const bool had_claim = (res.claimed_count > 0 || res.popups_dismissed > 0);
    if (pre_dismiss_before_exit) {
        if (dismiss_reward_popup(ctx, res, pre_dismiss_stage, 3, /*assume_clicked=*/had_claim) < 0 ||
            ctx.should_stop()) {
            return;
        }
    }
    const auto rc = load_routine_common_profile(ctx.resolver);
    const bool closed = detail::close_subapp_and_phone_to_world(
        ctx, in_subapp, /*close_phone_if_open=*/true,
        rc->exit_subapp_close_x_threshold, rc->exit_subapp_timeout_s, had_claim);
    if (!closed && !retry_warn_msg.empty() && !ctx.should_stop()) {
        detail::emit_warn(ctx, retry_warn_msg);
        (void)detail::close_subapp_and_phone_to_world(
            ctx, in_subapp, /*close_phone_if_open=*/true,
            rc->exit_subapp_close_x_threshold, rc->exit_subapp_timeout_s, had_claim);
    }
}

void finalize_claim_result(TaskContext& ctx,
                           ClaimTaskResult& res,
                           std::string_view fail_msg,
                           std::string_view ok_msg,
                           std::string_view unverified_zero_msg) {
    if (!res.ok) {
        if (res.message.empty()) res.message = std::string(fail_msg);
    } else if (ctx.should_stop()) {
        res.ok = false;
        res.message = "已手动停止";
    } else if (!unverified_zero_msg.empty() && res.claim_unverified && res.claimed_count == 0) {
        res.message = std::string(unverified_zero_msg);
    } else {
        res.message = std::string(ok_msg);
    }
}

bool dismiss_unity_keyboard_bar_on_frame(TaskContext& ctx,
                                         const ImageView& fv,
                                         bool allow_wide_right_scan) {
    if (!ctx.touch || !ctx.clock || !ctx.mapper || fv.empty()) return false;
    const auto rc = load_routine_common_profile(ctx.resolver);
    const auto& kb_kws = rc->unity_kb_keywords;

    const Rect bottom_btn_roi = detail::map_720(
        *ctx.mapper, rc->unity_kb_bottom_btn_roi.x, rc->unity_kb_bottom_btn_roi.y,
        rc->unity_kb_bottom_btn_roi.w, rc->unity_kb_bottom_btn_roi.h);
    if (auto hit = find_ocr_roi_vec(ctx, fv, bottom_btn_roi, kb_kws);
        hit.has_value() && !hit->box.empty()) {
        (void)ctx.touch->click(hit->box.center().x, hit->box.center().y);
        ctx.clock->sleep_s(0.35);
        return true;
    }

    // 物理屏有软键盘遮挡时，扫描中部全宽纯白横条或深色主题暗灰横条，并在其右侧找「确定/完成」。
    if (fv.channels() >= 3) {
        const double sc = std::max(0.25, ctx.mapper->scale());
        const Rect scan = detail::map_720(*ctx.mapper, 100, 240, 960, 360).clamped(fv.width(), fv.height());
        const int step_y = std::max(4, static_cast<int>(std::lround(12.0 * sc)));
        const int step_x = std::max(8, scan.w / 32);
        const int max_dark_bar_h = std::max(step_y * 4, static_cast<int>(std::lround(140.0 * sc)));

        auto scan_horizontal_bar = [&](auto&& pixel_pred, int max_bar_h) -> std::pair<int, int> {
            int bar_top = -1;
            int bar_bot = -1;
            for (int y = scan.y; y < scan.bottom(); y += step_y) {
                int total = 0;
                int matched = 0;
                for (int x = scan.x; x < scan.right(); x += step_x) {
                    const std::uint8_t* p = fv.ptr(x, y);
                    ++total;
                    if (pixel_pred(p[0], p[1], p[2])) ++matched;
                }
                if (total > 0 && matched * 4 >= total * 3) {
                    if (bar_top < 0) bar_top = y;
                    bar_bot = y + step_y;
                } else if (bar_top >= 0 && (bar_bot - bar_top) >= step_y * 2 &&
                           (max_bar_h <= 0 || (bar_bot - bar_top) <= max_bar_h)) {
                    return {bar_top, bar_bot};
                } else {
                    bar_top = -1;
                    bar_bot = -1;
                }
            }
            if (bar_top >= 0 && (bar_bot - bar_top) >= step_y * 2 &&
                (max_bar_h <= 0 || (bar_bot - bar_top) <= max_bar_h)) {
                return {bar_top, bar_bot};
            }
            return {-1, -1};
        };

        auto try_click_bar_right = [&](int bar_top, int bar_bot) -> bool {
            if (bar_top < 0 || (bar_bot - bar_top) < step_y * 2) return false;
            const Rect right_roi = detail::map_720(*ctx.mapper, 1080, 0, 200, 720);
            const Rect bar_btn = Rect{right_roi.x, bar_top - step_y, right_roi.w, (bar_bot - bar_top) + step_y * 2}
                                     .clamped(fv.width(), fv.height());
            if (auto hit = find_ocr_roi_vec(ctx, fv, bar_btn, kb_kws);
                hit.has_value() && !hit->box.empty()) {
                (void)ctx.touch->click(hit->box.center().x, hit->box.center().y);
                ctx.clock->sleep_s(0.35);
                return true;
            }
            return false;
        };

        const auto [white_top, white_bot] = scan_horizontal_bar(
            [](std::uint8_t b, std::uint8_t g, std::uint8_t r) {
                return b >= 230 && g >= 230 && r >= 230;
            },
            0);
        if (try_click_bar_right(white_top, white_bot)) return true;

        const auto [dark_top, dark_bot] = scan_horizontal_bar(
            [](std::uint8_t b, std::uint8_t g, std::uint8_t r) {
                const int mx = std::max({static_cast<int>(b), static_cast<int>(g), static_cast<int>(r)});
                const int mn = std::min({static_cast<int>(b), static_cast<int>(g), static_cast<int>(r)});
                return mx >= 12 && mx <= 95 && (mx - mn) <= 24;
            },
            max_dark_bar_h);
        if (try_click_bar_right(dark_top, dark_bot)) return true;
    }

    if (allow_wide_right_scan) {
        const Rect mid_right_roi = detail::map_720(*ctx.mapper, 1080, 180, 200, 440);
        for (const auto& h : detail::ocr_roi(ctx, fv, mid_right_roi)) {
            if (h.box.empty()) continue;
            const std::string_view sv = common::trim_ascii_view(h.text);
            const bool matched = std::any_of(kb_kws.begin(), kb_kws.end(),
                                             [&](const std::string& kw) { return !kw.empty() && sv == kw; });
            if (matched) {
                (void)ctx.touch->click(h.box.center().x, h.box.center().y);
                ctx.clock->sleep_s(0.35);
                return true;
            }
        }
    }
    return false;
}

bool dismiss_unity_keyboard_bar(TaskContext& ctx) {
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper) return false;
    auto cap = ctx.frames->capture();
    if (!cap.ok()) return false;
    return dismiss_unity_keyboard_bar_on_frame(ctx, cap.value.view());
}

} // namespace petit::routine

namespace petit::detail {

bool maybe_untrack_left_memo(TaskContext& ctx, const ImageView& frame) {
    if (ctx.should_stop() || !ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper ||
        !ctx.ocr || frame.empty()) {
        return false;
    }
    const auto rc = routine::load_routine_common_profile(ctx.resolver);
    const Rect left_memo_roi = map_720(
        *ctx.mapper, rc->left_memo_roi.x, rc->left_memo_roi.y, rc->left_memo_roi.w, rc->left_memo_roi.h);
    const auto hits = ocr_roi(ctx, frame, left_memo_roi);
    if (hits.empty()) return false;

    std::vector<std::string> texts;
    texts.reserve(hits.size());
    for (const auto& h : hits) {
        if (h.text.size() >= 4) texts.push_back(h.text);
    }
    if (texts.empty()) return false;

    if (routine::contains_any_keyword_vec(texts, rc->left_memo_no_track_kws) || !is_main_world_hud(ctx, frame)) {
        return false;
    }

    // 优先处理左上角图钉页（「每日当季足迹」等固定列表），点击左侧日志图标收起。
    if (routine::contains_any_keyword_vec(texts, rc->left_memo_pinned_footprint_kws)) {
        ctx.touch->release_all();
        emit_info(ctx, "检测到左上角图钉固定任务栏（每日当季足迹），点击左侧日志图标 (88,138) 收起以避免文字遮挡……");
        const Point log_icon_pt = map_pt_720(*ctx.mapper, rc->left_memo_log_icon_pt.x, rc->left_memo_log_icon_pt.y);
        (void)ctx.touch->click(log_icon_pt.x, log_icon_pt.y);
        ctx.clock->sleep_s(0.45);
        if (auto after = ctx.frames->capture(); after.ok() && !after.value.empty()) {
            std::vector<std::string> after_texts;
            for (const auto& h : ocr_roi(ctx, after.value.view(), left_memo_roi)) {
                if (h.text.size() >= 4) after_texts.push_back(h.text);
            }
            if (!routine::contains_any_keyword_vec(after_texts, rc->left_memo_pinned_footprint_kws)) {
                emit_ok(ctx, "已点击左侧日志图标收起「每日当季足迹」任务栏");
                return true;
            }
            emit_warn(ctx, "点击左侧日志图标后「每日当季足迹」仍可见，跳过手机备忘录流程");
        }
        return false;
    }

    ctx.touch->release_all();
    emit_info(ctx, "检测到左侧存在备忘录任务追踪，打开手机进入「备忘录」取消追踪……");
    if (!open_phone_menu(ctx)) {
        emit_warn(ctx, "打开手机菜单失败，跳过取消备忘录追踪");
        return false;
    }
    if (ctx.should_stop()) return false;

    Point memo_pt = map_pt_720(*ctx.mapper, rc->left_memo_app_fallback_pt.x, rc->left_memo_app_fallback_pt.y);
    if (auto pc = ctx.frames->capture(); pc.ok() && !pc.value.empty()) {
        if (auto mhit = find_ocr_roi(ctx, pc.value.view(), ctx.mapper->roi("phone_apps"), {"备忘录", "備忘錄"}); mhit) {
            memo_pt = mhit->box.center();
            const double s = std::max(0.25, ctx.mapper->scale());
            memo_pt.y = std::max(20, memo_pt.y - static_cast<int>(std::lround(36.0 * s)));
        }
    }
    (void)ctx.touch->click(memo_pt.x, memo_pt.y);
    ctx.clock->sleep_s(0.90);

    const Rect memo_tabs_roi = map_720(*ctx.mapper, 35, 15, 480, 72);
    const Rect untrack_roi = map_720(*ctx.mapper, 960, 575, 300, 100);
    auto in_memo = [&](const ImageView& fv) {
        return find_ocr_roi(ctx, fv, memo_tabs_roi, {"主要备忘", "友邻备忘", "主要備忘", "友鄰備忘"}).has_value() ||
               find_ocr_roi(ctx, fv, untrack_roi, {"取消追踪", "开始追踪"}).has_value();
    };

    bool memo_opened = false;
    for (int i = 0; i < 6 && !ctx.should_stop(); ++i) {
        if (auto mc = ctx.frames->capture(); mc.ok() && !mc.value.empty() && in_memo(mc.value.view())) {
            memo_opened = true;
            break;
        }
        ctx.clock->sleep_s(0.30);
    }

    bool untracked = false;
    if (memo_opened && !ctx.should_stop()) {
        auto try_click_untrack = [&]() -> bool {
            auto mc = ctx.frames->capture();
            if (!mc.ok() || mc.value.empty()) return false;
            auto uhit = find_ocr_roi(ctx, mc.value.view(), untrack_roi, {"取消追踪", "取消追蹤"});
            if (!uhit.has_value()) return false;
            (void)ctx.touch->click(uhit->box.center().x, uhit->box.center().y);
            ctx.clock->sleep_s(0.55);
            if (auto after = ctx.frames->capture(); after.ok() && !after.value.empty()) {
                return !find_ocr_roi(ctx, after.value.view(), untrack_roi, {"取消追踪", "取消追蹤"}).has_value() ||
                       find_ocr_roi(ctx, after.value.view(), untrack_roi, {"开始追踪", "開始追蹤"}).has_value();
            }
            return false;
        };
        untracked = try_click_untrack();
        if (!untracked && !ctx.should_stop()) {
            const std::array<Point, 2> tab_pts = {
                map_pt_720(*ctx.mapper, 158, 50),
                map_pt_720(*ctx.mapper, 388, 50),
            };
            for (const Point& tp : tab_pts) {
                if (ctx.should_stop()) break;
                (void)ctx.touch->click(tp.x, tp.y);
                ctx.clock->sleep_s(0.45);
                if (try_click_untrack()) {
                    untracked = true;
                    break;
                }
            }
        }
        if (!ctx.should_stop()) {
            if (auto cc = ctx.frames->capture(); cc.ok() && !cc.value.empty()) {
                routine::click_close_x_or_fallback(ctx, cc.value.view());
            } else {
                const Point cx = map_pt_720(
                    *ctx.mapper, rc->left_memo_close_fallback_pt.x, rc->left_memo_close_fallback_pt.y);
                (void)ctx.touch->click(cx.x, cx.y);
            }
            ctx.clock->sleep_s(0.75);
        }
    }

    if (!ctx.should_stop()) {
        (void)close_phone_menu(ctx);
        ctx.clock->sleep_s(0.45);
    }
    if (untracked) {
        emit_ok(ctx, "已取消左侧备忘录任务追踪并回到主世界，继续钓鱼");
    } else {
        emit_info(ctx, "备忘录中未找到待取消追踪项，已返回主世界继续钓鱼");
    }
    return untracked;
}

} // namespace petit::detail
