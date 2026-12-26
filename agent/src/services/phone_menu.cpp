#include "petit/services/phone_menu.hpp"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "petit/common/runtime/op_tracer.hpp"
#include "petit/common/runtime/task_profile.hpp"
#include "petit/common/text/ascii_str.hpp"
#include "petit/common/text/utf8.hpp"
#include "petit/perception/ocr/ocr_utils.hpp"
#include "petit/runtime_file_utils.hpp"
#include "petit/zh_text.hpp"

namespace petit::services {

namespace {

struct PhoneMenuProfile {
    double template_threshold = 0.78;
    double close_x_720 = 83.0;
    double close_y_720 = 71.0;
    int open_attempts = 3;
    double open_wait_s = 3.0;
    int close_attempts = 2;
    double close_poll_s = 0.30;
    double render_poll_s = 0.25;
    double main_world_grace_s = 0.75;
};

std::shared_ptr<const PhoneMenuProfile> load_phone_menu_profile(const ResourceResolver* resolver) {
    static const auto kDef = std::make_shared<const PhoneMenuProfile>();
    if (resolver == nullptr) {
        return kDef;
    }
    static common::FingerprintCache<PhoneMenuProfile> g_cache;
    const std::string fp = common::TaskProfile::layer_fingerprint(resolver, "task_profiles/l2_guards.json");
    return g_cache.get_or_load(fp, [&]() {
        const auto prof = common::TaskProfile::load(resolver, "task_profiles/l2_guards.json");
        const auto sec = prof.root().section("phone_menu");
        auto cfg = std::make_shared<PhoneMenuProfile>();
        cfg->template_threshold = sec.read_double("template_threshold", 0.78, 0.30, 0.99);
        const auto close_pt = sec.read_point720("close_pt_720", 83.0, 71.0);
        cfg->close_x_720 = close_pt.x;
        cfg->close_y_720 = close_pt.y;
        cfg->open_attempts = sec.read_int("open_attempts", 3, 1, 10);
        cfg->open_wait_s = sec.read_double("open_wait_s", 3.0, 0.25, 15.0);
        cfg->close_attempts = sec.read_int("close_attempts", 2, 1, 10);
        cfg->close_poll_s = sec.read_double("close_poll_s", 0.30, 0.05, 2.0);
        cfg->render_poll_s = sec.read_double("render_poll_s", 0.25, 0.05, 2.0);
        cfg->main_world_grace_s = sec.read_double("main_world_grace_s", 0.75, 0.10, 5.0);
        return cfg;
    });
}

// 剥离空白、常见中英文标点与红点数字，返回用于手机 App 短标签比对的归一串。
std::string normalize_phone_app_label(std::string_view raw) {
    const std::string norm = common::to_lower_ascii(normalize_zh_ocr(common::trim_ascii_view(raw)));
    std::string out;
    out.reserve(norm.size());
    for (std::size_t i = 0; i < norm.size();) {
        const auto ch = static_cast<unsigned char>(norm[i]);
        if (ch < 0x80u) {
            if ((ch >= 'a' && ch <= 'z')) {
                out.push_back(static_cast<char>(ch));
            }
            ++i;
            continue;
        }
        std::size_t step = 1u;
        if ((ch & 0xE0u) == 0xC0u) step = 2u;
        else if ((ch & 0xF0u) == 0xE0u) step = 3u;
        else if ((ch & 0xF8u) == 0xF0u) step = 4u;
        step = std::min(step, norm.size() - i);
        const std::string_view glyph = std::string_view(norm).substr(i, step);
        if (glyph != "·" && glyph != "。" && glyph != "，" && glyph != "！" && glyph != "？" &&
            glyph != "：" && glyph != "；" && glyph != "、" && glyph != "（" && glyph != "）" &&
            glyph != "【" && glyph != "】" && glyph != "「" && glyph != "」") {
            out.append(glyph);
        }
        i += step;
    }
    return out;
}

bool detect_phone_open_uncached(const ServiceContext& ctx, perception::FramePerception& fp) {
    if (!fp.has_frame() || ctx.mapper == nullptr) {
        return false;
    }
    const auto cfg = load_phone_menu_profile(ctx.resolver);
    const double tpl_thr = cfg->template_threshold;
    const ImageView& frame = fp.frame();
    const CoordMapper& mapper = *ctx.mapper;

    // 1. 视觉模板快速探测（优先回调，其次可选 ClaimVision 指针）。
    if (ctx.find_phone_mail && ctx.find_phone_mail(frame, mapper, tpl_thr).has_value()) {
        return true;
    }
    if (ctx.find_phone_settings && ctx.find_phone_settings(frame, mapper, tpl_thr).has_value()) {
        return true;
    }
    if (ctx.claim_vision != nullptr) {
        if (ctx.claim_vision->find_phone_mail(frame, mapper, tpl_thr).has_value() ||
            ctx.claim_vision->find_phone_settings(frame, mapper, tpl_thr).has_value()) {
            return true;
        }
    }

    if (!ctx.ocr.valid()) {
        return false;
    }

    const Rect apps_roi = mapper.roi("phone_apps");
    const auto apps_res = fp.get_ocr_roi(ctx.ocr, apps_roi);
    if (!apps_res.ok() || apps_res.value.empty()) {
        return false;
    }

    const perception::UiLexicon& lexicon = ctx.active_lexicon();
    const std::vector<std::string> all_texts = perception::extract_ocr_texts(apps_res.value);
    // 主世界左侧常驻追踪栏（"暂无追踪" / "查看备忘" / "备忘录暂无" 等）在手机打开时会被遮挡；
    // 检出追踪栏说明处于 3D 主世界，严禁误判手机打开导致点击 (83,71) 反向打开手机形成死循环。
    if (lexicon.contains_any(all_texts, perception::LexiconCategory::PhoneMenuTrackerExclude)) {
        return false;
    }

    const double sc = std::max(0.25, mapper.scale());
    const int left_clip_max_x = apps_roi.x + std::max(8, static_cast<int>(std::lround(18.0 * sc)));
    const int min_app_icon_x = apps_roi.x + std::max(12, static_cast<int>(std::lround(28.0 * sc)));

    // 2. 无高置信视觉模板时，严禁仅凭单个 App 词（如任务追踪里的「星订单」「穿搭」「活动中心」）否决主世界：
    //    要求至少命中 >=2 个不同的独立短 App 标签（允许红点数字/标点，但拒绝长任务描述句）。
    const auto& app_words = lexicon.keywords(perception::LexiconCategory::PhoneMenuApps);
    std::vector<std::string> app_norm_words;
    std::vector<std::size_t> app_word_cps;
    app_norm_words.reserve(app_words.size());
    app_word_cps.reserve(app_words.size());
    for (const auto& w : app_words) {
        std::string nw = normalize_phone_app_label(w);
        app_word_cps.push_back(common::utf8_codepoint_count(nw));
        app_norm_words.push_back(std::move(nw));
    }

    std::vector<std::uint8_t> matched_apps(app_norm_words.size(), 0u);
    int distinct_app_hits = 0;
    for (const auto& h : apps_res.value) {
        if (h.text.empty()) {
            continue;
        }
        if (!h.box.empty() && h.box.x <= left_clip_max_x &&
            normalize_zh_ocr(h.text).find("备忘录") != std::string::npos) {
            return false;
        }
        if (!h.box.empty() && h.box.x < min_app_icon_x) {
            continue;
        }
        const std::string label = normalize_phone_app_label(h.text);
        if (label.empty()) {
            continue;
        }
        const std::size_t label_cp = common::utf8_codepoint_count(label);
        for (std::size_t i = 0; i < app_norm_words.size(); ++i) {
            if (matched_apps[i] || app_norm_words[i].empty()) continue;
            // 仅认可独立短 App 名称（允许最多 1 个 OCR 误识多余字），拦截「完成1次星订单」「前往活动中心」等长句。
            if (label_cp > app_word_cps[i] + 1u) continue;
            if (label.find(app_norm_words[i]) != std::string::npos) {
                matched_apps[i] = 1u;
                if (++distinct_app_hits >= 2) {
                    return true;
                }
                break;
            }
        }
    }
    return false;
}

} // namespace

const perception::HudPerception& PhoneMenuService::inspect_hud(
    const ServiceContext& ctx,
    perception::FramePerception& fp) {
    return fp.get_or_compute_hud([&](const ImageView& frame) -> perception::HudPerception {
        perception::HudPerception hud{};
        if (frame.empty() || ctx.mapper == nullptr) {
            return hud;
        }
        hud.is_phone_menu_open = detect_phone_open_uncached(ctx, fp);
        if (hud.is_phone_menu_open) {
            hud.matched_hud_label = "phone_menu";
            return hud;
        }

        hud.is_idle_hud = ctx.probe_idle_hud(frame);
        if (hud.is_idle_hud) {
            hud.is_main_world_hud = true;
            hud.matched_hud_label = "idle_hud";
            return hud;
        }

        if (ctx.ocr.valid()) {
            const auto tr = fp.get_ocr_roi(ctx.ocr, ctx.mapper->roi("top_right_hud"));
            if (tr.ok()) {
                const auto texts = perception::extract_ocr_texts(tr.value);
                const perception::UiLexicon& lexicon = ctx.active_lexicon();
                if (lexicon.is_top_right_hud(texts, /*reject_blocking=*/true)) {
                    hud.is_main_world_hud = true;
                    if (const auto m = lexicon.find_first_top_right_hud_match(texts); m.has_value()) {
                        hud.matched_hud_label = std::string(*m);
                    }
                }
            }
        }
        return hud;
    });
}

bool PhoneMenuService::is_phone_menu_open(
    const ServiceContext& ctx,
    perception::FramePerception& fp) {
    if (fp.cached_hud().has_value()) {
        return fp.cached_hud()->is_phone_menu_open;
    }
    return detect_phone_open_uncached(ctx, fp);
}

bool PhoneMenuService::is_main_world_hud(
    const ServiceContext& ctx,
    perception::FramePerception& fp) {
    return inspect_hud(ctx, fp).is_main_world_hud;
}

bool PhoneMenuService::wait_phone_render(
    ServiceContext& ctx,
    perception::FramePerception& fp,
    double timeout_s) {
    if (!ctx.capture_frame || ctx.mapper == nullptr) {
        return false;
    }
    const auto cfg = load_phone_menu_profile(ctx.resolver);
    const double start_t = ctx.clock.now_s();
    const double deadline = start_t + std::max(0.0, timeout_s);
    int stalled = 0;
    double prev_t = start_t;
    // 轮询等待阶段使用局部 FramePerception，绝不把栈上临时 Image 视图写入调用方 fp（防 UAF）。
    perception::FramePerception local_fp;

    while (!ctx.should_stop() && ctx.clock.now_s() < deadline) {
        ctx.clock.sleep_s(cfg->render_poll_s);
        if (ctx.should_stop()) {
            return false;
        }
        const double now = ctx.clock.now_s();
        if (now <= prev_t) {
            if (++stalled >= 20) {
                return false;
            }
        } else {
            prev_t = now;
            stalled = 0;
        }
        auto cap = ctx.capture_scoped(local_fp);
        if (!cap.ok()) {
            continue;
        }
        if (is_phone_menu_open(ctx, local_fp)) {
            fp.invalidate();
            return true;
        }
        if ((now - start_t) >= cfg->main_world_grace_s && is_main_world_hud(ctx, local_fp)) {
            return false;
        }
    }
    return false;
}

PhoneMenuResult PhoneMenuService::open_phone_menu(
    ServiceContext& ctx,
    perception::FramePerception& fp,
    const GuardPolicy& policy) {
    PETIT_OP_SPAN(common::OpCategory::PhoneMenu, "phone_open");
    PhoneMenuResult res{};
    struct CallerFpInvalidateGuard {
        perception::FramePerception& caller_fp;
        const PhoneMenuResult& result;
        ~CallerFpInvalidateGuard() noexcept {
            if (result.clicks > 0) {
                caller_fp.invalidate();
            }
        }
    } caller_fp_guard{fp, res};

    if (ctx.should_stop()) {
        res.error_code = ErrorCode::TaskCancelled;
        res.message = "phone_menu: stopped";
        return res;
    }
    if (policy.high_risk_no_touch) {
        res.deferred_by_policy = true;
        res.error_code = ErrorCode::TaskPreconditionFailed;
        res.message = "phone_menu: open deferred by high_risk_no_touch policy";
        return res;
    }
    if (!ctx.capture_frame || ctx.touch == nullptr || ctx.mapper == nullptr) {
        res.error_code = ErrorCode::EnvRuntimeUnavailable;
        res.message = "phone_menu: runtime dependencies unavailable";
        return res;
    }

    const auto cfg = load_phone_menu_profile(ctx.resolver);
    const Point btn = ctx.mapper->point("phone_button");
    bool released_joystick = false;
    perception::FramePerception local_fp;
    for (int attempt = 0; attempt < cfg->open_attempts; ++attempt) {
        if (ctx.should_stop()) {
            res.error_code = ErrorCode::TaskCancelled;
            res.message = "phone_menu: stopped";
            return res;
        }
        auto cap = ctx.capture_scoped(local_fp);
        if (!cap.ok()) {
            res.error_code = cap.code;
            res.message = cap.error;
            return res;
        }
        if (is_phone_menu_open(ctx, local_fp)) {
            res.ok = true;
            res.phone_open = true;
            res.message = "phone_menu_open";
            return res;
        }
        if (!released_joystick) {
            policy.prepare_touch_safely(ctx.touch);
            released_joystick = true;
        }
        // 第 1 次尝试保留常规 click() 轻快路径（零延迟回归，且兼容既有仅覆写 click() 的单测 Mock）；
        // 第 2/3 次重试阶梯延长按压至 130ms / 190ms（经 click_short 下发，远低于系统长按阈值，
        // ITouchBackend::click_short 默认转发至 click() 亦保持旧 Mock 100% 兼容）。
        const int hold_ms = resolve_open_phone_tap_hold_ms(attempt);
        const bool click_ok = (attempt <= 0)
            ? ctx.touch->click(btn.x, btn.y)
            : ctx.touch->click_short(btn.x, btn.y, hold_ms);
        if (!click_ok) {
            res.error_code = ErrorCode::TaskInternalError;
            res.message = "phone_menu: click phone_button failed";
            return res;
        }
        ++res.clicks;
        cap.value.reset();
        if (wait_phone_render(ctx, local_fp, cfg->open_wait_s)) {
            res.ok = true;
            res.phone_open = true;
            res.message = "phone_menu_opened";
            return res;
        }
    }

    if (ctx.should_stop()) {
        res.error_code = ErrorCode::TaskCancelled;
        res.message = "phone_menu: stopped";
        return res;
    }
    auto final_cap = ctx.capture_scoped(local_fp);
    if (final_cap.ok() && is_phone_menu_open(ctx, local_fp)) {
        res.ok = true;
        res.phone_open = true;
        res.message = "phone_menu_opened";
        return res;
    }
    res.error_code = ErrorCode::GuardOverlayTimeout;
    res.message = "phone_menu: open timeout";
    return res;
}

PhoneMenuResult PhoneMenuService::close_phone_menu(
    ServiceContext& ctx,
    perception::FramePerception& fp,
    const GuardPolicy& policy) {
    PETIT_OP_SPAN(common::OpCategory::PhoneMenu, "phone_close");
    PhoneMenuResult res{};
    struct CallerFpInvalidateGuard {
        perception::FramePerception& caller_fp;
        const PhoneMenuResult& result;
        ~CallerFpInvalidateGuard() noexcept {
            if (result.clicks > 0) {
                caller_fp.invalidate();
            }
        }
    } caller_fp_guard{fp, res};

    if (ctx.should_stop()) {
        res.error_code = ErrorCode::TaskCancelled;
        res.message = "phone_menu: stopped";
        return res;
    }
    if (policy.high_risk_no_touch) {
        res.deferred_by_policy = true;
        res.error_code = ErrorCode::TaskPreconditionFailed;
        res.message = "phone_menu: close deferred by high_risk_no_touch policy";
        return res;
    }
    if (!ctx.capture_frame || ctx.touch == nullptr || ctx.mapper == nullptr) {
        res.error_code = ErrorCode::EnvRuntimeUnavailable;
        res.message = "phone_menu: runtime dependencies unavailable";
        return res;
    }

    const auto cfg = load_phone_menu_profile(ctx.resolver);
    const Point close_pt = ctx.mapper->map_pt_720(cfg->close_x_720, cfg->close_y_720);
    bool released_joystick = false;
    perception::FramePerception local_fp;
    for (int attempt = 0; attempt < cfg->close_attempts; ++attempt) {
        if (ctx.should_stop()) {
            res.error_code = ErrorCode::TaskCancelled;
            res.message = "phone_menu: stopped";
            return res;
        }
        auto cap = ctx.capture_scoped(local_fp);
        if (!cap.ok()) {
            res.error_code = cap.code;
            res.message = cap.error;
            return res;
        }
        if (!is_phone_menu_open(ctx, local_fp)) {
            res.ok = true;
            res.closed_phone = (res.clicks > 0);
            res.in_main_world = is_main_world_hud(ctx, local_fp);
            res.message = "phone_menu_closed";
            return res;
        }
        if (!released_joystick) {
            policy.prepare_touch_safely(ctx.touch);
            released_joystick = true;
        }
        if (!ctx.touch->click(close_pt.x, close_pt.y)) {
            res.error_code = ErrorCode::TaskInternalError;
            res.message = "phone_menu: click close failed";
            return res;
        }
        ++res.clicks;
        cap.value.reset();
        for (int poll = 0; poll < 4; ++poll) {
            if (ctx.should_stop()) {
                res.error_code = ErrorCode::TaskCancelled;
                res.message = "phone_menu: stopped";
                return res;
            }
            ctx.clock.sleep_s(cfg->close_poll_s);
            auto pc = ctx.capture_scoped(local_fp);
            if (pc.ok() && !is_phone_menu_open(ctx, local_fp)) {
                res.ok = true;
                res.closed_phone = true;
                res.in_main_world = is_main_world_hud(ctx, local_fp);
                res.message = "phone_menu_closed";
                return res;
            }
        }
    }

    res.phone_open = true;
    res.error_code = ErrorCode::GuardOverlayTimeout;
    res.message = "phone_menu: close timeout";
    return res;
}

bool PhoneMenuService::click_close_x_or_fallback(
    ServiceContext& ctx,
    const ImageView& frame,
    double threshold) {
    if (ctx.touch == nullptr || ctx.mapper == nullptr) {
        return false;
    }
    if (!frame.empty()) {
        if (ctx.find_close_x) {
            if (const auto pt = ctx.find_close_x(frame, *ctx.mapper, threshold); pt.has_value()) {
                return ctx.touch->click(pt->x, pt->y);
            }
        }
        if (ctx.claim_vision != nullptr) {
            if (const auto pt = ctx.claim_vision->find_close_x(frame, *ctx.mapper, threshold);
                pt.has_value()) {
                return ctx.touch->click(pt->x, pt->y);
            }
        }
    }
    const Point fb = ctx.mapper->point("close_button");
    return ctx.touch->click(fb.x, fb.y);
}

PhoneMenuResult PhoneMenuService::close_subapp_and_phone_to_world(
    ServiceContext& ctx,
    perception::FramePerception& fp,
    OverlayGuard& overlay_guard,
    const StillInSubappFn& still_in_subapp,
    const GuardPolicy& policy,
    const PhoneExitOptions& opts) {
    PETIT_OP_SPAN(common::OpCategory::PhoneMenu, "phone_exit_subapp");
    PhoneMenuResult res{};
    bool screen_mutated = false;
    struct CallerFpInvalidateGuard {
        perception::FramePerception& caller_fp;
        const PhoneMenuResult& result;
        const bool& mutated;
        ~CallerFpInvalidateGuard() noexcept {
            if (mutated || result.clicks > 0 || result.closed_subapp || result.closed_phone) {
                caller_fp.invalidate();
            }
        }
    } caller_fp_guard{fp, res, screen_mutated};

    if (ctx.should_stop()) {
        res.error_code = ErrorCode::TaskCancelled;
        res.message = "phone_menu: stopped";
        return res;
    }
    if (policy.high_risk_no_touch) {
        res.deferred_by_policy = true;
        res.error_code = ErrorCode::TaskPreconditionFailed;
        res.message = "phone_menu: subapp exit deferred by high_risk_no_touch policy";
        return res;
    }
    if (!ctx.capture_frame || ctx.touch == nullptr || ctx.mapper == nullptr) {
        res.error_code = ErrorCode::EnvRuntimeUnavailable;
        res.message = "phone_menu: runtime dependencies unavailable";
        return res;
    }

    // 所有内部复核截屏均绑定至方法局部 local_fp 与单一 held_frame，避免写入调用方 fp 产生悬空引用。
    perception::FramePerception local_fp;
    ScopedPerceptionFrame held_frame;
    {
        auto cap = ctx.capture_scoped(local_fp);
        if (!cap.ok()) {
            res.error_code = cap.code;
            res.message = cap.error;
            return res;
        }
        held_frame = std::move(cap.value);
    }

    // 同一帧内缓存 still_in_subapp 判定，既保证子页标题优先于右上角 HUD 误命中，又避免重复 OCR。
    std::optional<bool> subapp_cached;
    auto is_still_in_subapp = [&]() -> bool {
        if (!still_in_subapp) {
            return false;
        }
        if (!subapp_cached.has_value()) {
            subapp_cached = still_in_subapp(local_fp.frame());
        }
        return *subapp_cached;
    };

    if (is_main_world_hud(ctx, local_fp) && !is_still_in_subapp()) {
        res.ok = true;
        res.in_main_world = true;
        res.message = "already_in_main_world";
        return res;
    }
    if (is_phone_menu_open(ctx, local_fp)) {
        if (!opts.close_phone_if_open) {
            res.ok = true;
            res.phone_open = true;
            res.message = "phone_menu_open";
            return res;
        }
        held_frame.reset();
        PhoneMenuResult closed = close_phone_menu(ctx, local_fp, policy);
        if (closed.clicks > 0 || closed.closed_phone) {
            screen_mutated = true;
        }
        return closed;
    }

    if (is_still_in_subapp()) {
        policy.prepare_touch_safely(ctx.touch);
        if (click_close_x_or_fallback(ctx, local_fp.frame(), opts.close_x_threshold)) {
            res.closed_subapp = true;
            ++res.clicks;
            screen_mutated = true;
        }
    } else {
        // 子 App 页头可能被残留领奖弹窗或误触「持有」遮挡，先交由 OverlayGuard 清理复核。
        const OverlayHandleResult gd = overlay_guard.dismiss_reward_popup_loop(
            ctx, local_fp, policy, /*max_taps=*/3, opts.assume_post_reward);
        res.clicks += gd.clicks;
        if (gd.handled || gd.clicks > 0 || gd.back_fallbacks > 0) {
            screen_mutated = true;
        }
        if (!gd.cleared || gd.blocked_unsafe) {
            res.error_code = (gd.error_code != ErrorCode::None)
                                 ? gd.error_code
                                 : ErrorCode::GuardOverlayTimeout;
            res.message = gd.message;
            return res;
        }
        if (gd.handled && !ctx.should_stop()) {
            auto after_guard = ctx.capture_scoped(local_fp);
            if (!after_guard.ok()) {
                res.error_code = after_guard.code;
                res.message = after_guard.error;
                return res;
            }
            held_frame = std::move(after_guard.value);
            subapp_cached.reset();
            if (is_main_world_hud(ctx, local_fp) && !is_still_in_subapp()) {
                res.ok = true;
                res.in_main_world = true;
                res.message = "returned_to_main_world_after_overlay";
                return res;
            }
            if (is_phone_menu_open(ctx, local_fp)) {
                if (!opts.close_phone_if_open) {
                    res.ok = true;
                    res.phone_open = true;
                    return res;
                }
                held_frame.reset();
                PhoneMenuResult closed = close_phone_menu(ctx, local_fp, policy);
                if (closed.clicks > 0 || closed.closed_phone) {
                    screen_mutated = true;
                }
                closed.clicks += res.clicks;
                return closed;
            }
            if (is_still_in_subapp()) {
                if (click_close_x_or_fallback(ctx, local_fp.frame(), opts.close_x_threshold)) {
                    res.closed_subapp = true;
                    ++res.clicks;
                    screen_mutated = true;
                }
            }
        }
        if (!res.closed_subapp && !opts.close_phone_if_open) {
            res.ok = true;
            res.message = "subapp_not_active";
            return res;
        }
    }

    held_frame.reset();
    const auto cfg = load_phone_menu_profile(ctx.resolver);
    const double start_t = ctx.clock.now_s();
    const double deadline = start_t + std::clamp(opts.wait_timeout_s, 0.25, 4.0);
    bool retried_close_x = false;
    int stalled = 0;
    double prev_t = start_t;

    while (!ctx.should_stop() && ctx.clock.now_s() < deadline) {
        ctx.clock.sleep_s(cfg->render_poll_s);
        if (ctx.should_stop()) {
            res.error_code = ErrorCode::TaskCancelled;
            res.message = "phone_menu: stopped";
            return res;
        }
        const double now = ctx.clock.now_s();
        if (now <= prev_t) {
            if (++stalled >= 20) {
                break;
            }
        } else {
            prev_t = now;
            stalled = 0;
        }
        auto pc = ctx.capture_scoped(local_fp);
        if (!pc.ok()) {
            res.error_code = pc.code;
            res.message = pc.error;
            return res;
        }
        held_frame = std::move(pc.value);
        subapp_cached.reset();
        if (is_phone_menu_open(ctx, local_fp)) {
            if (!opts.close_phone_if_open) {
                res.ok = true;
                res.phone_open = true;
                res.message = "returned_to_phone_menu";
                return res;
            }
            held_frame.reset();
            PhoneMenuResult closed = close_phone_menu(ctx, local_fp, policy);
            if (closed.clicks > 0 || closed.closed_phone) {
                screen_mutated = true;
            }
            closed.closed_subapp = res.closed_subapp;
            closed.clicks += res.clicks;
            return closed;
        }
        if (is_main_world_hud(ctx, local_fp) && !is_still_in_subapp()) {
            res.ok = true;
            res.in_main_world = true;
            res.message = "returned_to_main_world";
            return res;
        }
        if (res.closed_subapp && !retried_close_x && (now - start_t) >= cfg->main_world_grace_s &&
            is_still_in_subapp()) {
            retried_close_x = true;
            if (click_close_x_or_fallback(ctx, local_fp.frame(), opts.close_x_threshold)) {
                ++res.clicks;
                screen_mutated = true;
            }
        }
        held_frame.reset();
    }

    res.error_code = ErrorCode::GuardOverlayTimeout;
    res.message = "phone_menu: exit subapp to world timeout";
    return res;
}

} // namespace petit::services
