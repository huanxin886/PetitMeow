#include "petit/services/overlay_guard.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <string>
#include <utility>
#include <vector>

#include "overlay_network_internal.hpp"
#include "petit/common/text/ascii_str.hpp"
#include "petit/perception/ocr/ocr_utils.hpp"

namespace petit::services {

namespace {

constexpr double kModalCenterX720 = 640.0;
constexpr double kModalCenterY720 = 360.0;
constexpr double kRightReconnectFallbackX720 = 752.0;
constexpr double kRightReconnectFallbackY720 = 454.0;

constexpr std::array<std::string_view, 22> kDisconnectKeywords = {
    "网络异常", "网络波动", "网络连接异常", "网络连接失败", "网络连接中断",
    "网络连接已断开", "网络断开", "网络中断", "网络错误", "连接异常",
    "连接已断开", "连接断开", "连接中断", "连接超时", "连接失败",
    "与服务器断开", "服务器连接失败", "服务器断开", "请重新登录", "重新登录(",
    "请检查网络", "断线重连",
};

constexpr std::array<std::string_view, 2> kExplicitReconnectButtons = {
    "重新连接", "重连",
};

constexpr std::array<std::string_view, 2> kGenericReconnectButtons = {
    "重新登录", "重试",
};

constexpr std::array<std::string_view, 2> kConfirmButtons = {
    "确定", "确认",
};

constexpr std::array<std::string_view, 5> kExitButtonForbid = {
    "退出游戏", "退出", "离开", "关闭游戏", "取消",
};

constexpr std::array<std::string_view, 3> kLeftExitButtons = {
    "退出游戏", "退出", "离开",
};

constexpr std::array<std::string_view, 15> kRemoteLoginRisk = {
    "异地登录", "顶号", "其他设备登录", "已在其他设备", "登录状态已失效",
    "被迫下线", "别处登录", "在别处登录", "强制下线", "被踢下线",
    "账号已下线", "登录已失效", "登录失效", "登录已过期", "session expired",
};

constexpr std::array<std::string_view, 6> kCaptchaRisk = {
    "图形验证码", "滑动验证", "行为验证", "安全验证", "人机验证", "请完成验证",
};

constexpr std::array<std::string_view, 5> kAccountRestrictRisk = {
    "账号异常", "账号封禁", "封停", "风险提示", "环境异常",
};

constexpr std::array<std::string_view, 7> kSoftManualLoginRisk = {
    "验证码", "密码登录", "扫码登录", "账号登录", "手机登录", "请输入密码", "切换账号",
};

constexpr std::array<std::string_view, 8> kTitleReentryKeywords = {
    "开始游戏", "開始遊戲", "点击开始", "Start Game",
    "进入游戏", "進入遊戲", "点击进入", "Tap to Enter",
};

double clamp_vscale(double vscale) noexcept {
    if (!std::isfinite(vscale) || vscale <= 0.0) {
        return 1.0;
    }
    return std::clamp(vscale, 0.65, 1.35);
}

Rect map_centered_modal_rect(const CoordMapper& mapper,
                             double x1_720,
                             double y1_720,
                             double x2_720,
                             double y2_720,
                             double xscale,
                             double yscale) {
    const double xs = clamp_vscale(xscale);
    const double ys = clamp_vscale(yscale);
    return mapper.map_roi({
        Anchor::Center,
        (x1_720 - kModalCenterX720) * xs,
        (y1_720 - kModalCenterY720) * ys,
        std::max(1.0, (x2_720 - x1_720) * xs),
        std::max(1.0, (y2_720 - y1_720) * ys),
    });
}

Point map_centered_modal_point(const CoordMapper& mapper, double x_720, double y_720, double vscale) {
    const double vs = clamp_vscale(vscale);
    return mapper.map_point({Anchor::Center, x_720 - kModalCenterX720, (y_720 - kModalCenterY720) * vs});
}

std::string extract_cjk_only(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    std::size_t i = 0;
    while (i + 2 < text.size()) {
        const auto b0 = static_cast<unsigned char>(text[i]);
        if ((b0 & 0xF0u) == 0xE0u) {
            const auto b1 = static_cast<unsigned char>(text[i + 1]);
            const auto b2 = static_cast<unsigned char>(text[i + 2]);
            if ((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u) {
                const std::uint32_t cp =
                    ((static_cast<std::uint32_t>(b0 & 0x0Fu) << 12) |
                     (static_cast<std::uint32_t>(b1 & 0x3Fu) << 6) |
                     static_cast<std::uint32_t>(b2 & 0x3Fu));
                if (cp >= 0x4E00u && cp <= 0x9FFFu) {
                    out.push_back(text[i]);
                    out.push_back(text[i + 1]);
                    out.push_back(text[i + 2]);
                }
                i += 3;
                continue;
            }
        }
        ++i;
    }
    return out;
}

bool is_network_forbidden_button(std::string_view text, const perception::UiLexicon& lexicon) {
    return common::contains_any(text, kExitButtonForbid) ||
           lexicon.contains_any(text, perception::LexiconCategory::BattlePassPayForbid);
}

bool is_main_world_after_reconnect(ServiceContext& ctx, perception::FramePerception& fp) {
    if (!fp.has_frame() || ctx.mapper == nullptr) {
        return false;
    }
    const ImageView& frame = fp.frame();
    if (detect_center_modal_cue_fast(frame, *ctx.mapper)) {
        return false;
    }
    if (ctx.probe_idle_hud(frame)) {
        return true;
    }
    if (!ctx.ocr.valid()) {
        return false;
    }
    const auto tr = fp.get_ocr_roi(ctx.ocr, ctx.mapper->roi("top_right_hud"));
    if (!tr.ok()) {
        return false;
    }
    const auto texts = perception::extract_ocr_texts(tr.value);
    return ctx.active_lexicon().is_top_right_hud(texts, /*reject_blocking=*/true);
}

} // namespace

namespace detail {

std::string detect_manual_login_risk(std::string_view joined_lower) {
    if (common::contains_any(joined_lower, kRemoteLoginRisk)) {
        return "remote_login";
    }
    if (common::contains_any(joined_lower, kAccountRestrictRisk)) {
        return "account_restricted";
    }
    if (common::contains_any(joined_lower, kCaptchaRisk)) {
        return "security_captcha";
    }
    if (common::contains_any(joined_lower, kSoftManualLoginRisk)) {
        return (joined_lower.find("验证码") != std::string_view::npos) ? "security_captcha" : "manual_login";
    }
    return {};
}

std::optional<Point> locate_safe_reconnect_button(const std::vector<OcrHit>& hits,
                                                  const CoordMapper& mapper,
                                                  const perception::UiLexicon& lexicon) {
    const double vscale = clamp_vscale(mapper.vertical_scale());
    const double sc = std::max(0.25, mapper.scale());
    const Point center_pt = mapper.map_point({Anchor::Center, 0.0, 0.0});
    const int button_min_y = map_centered_modal_point(mapper, kModalCenterX720, 390.0, vscale).y;
    const int left_exit_max_x = center_pt.x - static_cast<int>(std::lround(20.0 * sc));
    const int safe_right_min_x = center_pt.x - static_cast<int>(std::lround(5.0 * sc));
    const int forbid_x_margin = std::max(24, static_cast<int>(std::lround(100.0 * sc)));

    std::vector<Point> forbidden_centers;
    std::optional<int> left_exit_cx;
    std::string joined;
    for (const auto& h : hits) {
        const std::string_view t = common::trim_ascii_view(h.text);
        if (t.empty()) {
            continue;
        }
        joined.append(t);
        if (h.box.empty()) {
            continue;
        }
        const Point c = h.box.center();
        if (c.y >= button_min_y && is_network_forbidden_button(t, lexicon)) {
            forbidden_centers.push_back(c);
            if (!left_exit_cx.has_value() && c.x < left_exit_max_x &&
                common::contains_any(t, kLeftExitButtons)) {
                left_exit_cx = c.x;
            }
        }
    }

    auto safe_from_forbidden = [&](Point pt) -> bool {
        for (const Point& fc : forbidden_centers) {
            if (std::abs(pt.x - fc.x) < forbid_x_margin) {
                return false;
            }
        }
        if (left_exit_cx.has_value() && pt.x < safe_right_min_x) {
            return false;
        }
        return true;
    };

    const bool has_body = common::contains_any(joined, kDisconnectKeywords);
    std::optional<Point> generic_btn;
    for (const auto& h : hits) {
        if (h.box.empty()) {
            continue;
        }
        const Point c = h.box.center();
        if (c.y < button_min_y) {
            continue;
        }
        const std::string_view t = common::trim_ascii_view(h.text);
        if (t.empty() || is_network_forbidden_button(t, lexicon)) {
            continue;
        }
        if (common::contains_any(t, kExplicitReconnectButtons) && safe_from_forbidden(c)) {
            return c;
        }
        if (!generic_btn.has_value() && common::contains_any(t, kGenericReconnectButtons) &&
            safe_from_forbidden(c)) {
            generic_btn = c;
        }
    }

    if (!has_body) {
        return std::nullopt;
    }
    if (generic_btn.has_value()) {
        return generic_btn;
    }
    for (const auto& h : hits) {
        if (h.box.empty()) {
            continue;
        }
        const Point c = h.box.center();
        if (c.y < button_min_y) {
            continue;
        }
        const std::string_view t = common::trim_ascii_view(h.text);
        if (t.empty() || is_network_forbidden_button(t, lexicon)) {
            continue;
        }
        const std::string cjk = extract_cjk_only(t);
        if ((cjk == kConfirmButtons[0] || cjk == kConfirmButtons[1]) && safe_from_forbidden(c)) {
            return c;
        }
    }

    const bool right_has_forbidden =
        std::any_of(forbidden_centers.begin(), forbidden_centers.end(),
                    [left_exit_max_x](const Point& fc) { return fc.x >= left_exit_max_x; });
    if (left_exit_cx.has_value() && !right_has_forbidden) {
        return map_centered_modal_point(mapper, kRightReconnectFallbackX720, kRightReconnectFallbackY720, vscale);
    }
    return std::nullopt;
}

} // namespace detail

// ---- SessionNetworkQuota ----

SessionNetworkQuota::SessionNetworkQuota(NetworkCircuitConfig cfg) {
    configure(cfg);
}

void SessionNetworkQuota::configure(NetworkCircuitConfig cfg) {
    std::lock_guard<std::mutex> lock(mutex_);
    cfg_.enabled = cfg.enabled;
    cfg_.max_retries = std::clamp(cfg.max_retries, 1, 20);
    cfg_.window_seconds = std::clamp(cfg.window_seconds, 30.0, 3600.0);
    cfg_.max_wait_seconds = std::clamp(cfg.max_wait_seconds, 1.0, 600.0);
}

NetworkCircuitConfig SessionNetworkQuota::config() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return cfg_;
}

void SessionNetworkQuota::prune_locked(double now_s) const {
    if (!std::isfinite(now_s)) {
        return;
    }
    const double cutoff = now_s - std::max(1.0, cfg_.window_seconds);
    std::erase_if(timestamps_, [cutoff](double ts) { return ts < cutoff; });
}

int SessionNetworkQuota::retries_in_window(double now_s) const {
    std::lock_guard<std::mutex> lock(mutex_);
    prune_locked(now_s);
    return static_cast<int>(timestamps_.size());
}

bool SessionNetworkQuota::is_open(double now_s) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!cfg_.enabled || !std::isfinite(now_s)) {
        return true;
    }
    prune_locked(now_s);
    return static_cast<int>(timestamps_.size()) >= cfg_.max_retries;
}

bool SessionNetworkQuota::can_attempt(double now_s) const {
    return !is_open(now_s);
}

bool SessionNetworkQuota::try_consume(double now_s, int* out_used_in_window) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!std::isfinite(now_s)) {
        if (out_used_in_window != nullptr) {
            *out_used_in_window = static_cast<int>(timestamps_.size());
        }
        return false;
    }
    prune_locked(now_s);
    if (!cfg_.enabled || static_cast<int>(timestamps_.size()) >= cfg_.max_retries) {
        if (out_used_in_window != nullptr) {
            *out_used_in_window = static_cast<int>(timestamps_.size());
        }
        return false;
    }
    timestamps_.push_back(now_s);
    if (out_used_in_window != nullptr) {
        *out_used_in_window = static_cast<int>(timestamps_.size());
    }
    return true;
}

void SessionNetworkQuota::reset() {
    std::lock_guard<std::mutex> lock(mutex_);
    timestamps_.clear();
}

SessionNetworkQuota& shared_session_network_quota() noexcept {
    static SessionNetworkQuota instance{};
    return instance;
}

bool detect_center_modal_cue_fast(const ImageView& frame_bgr, const CoordMapper& mapper) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3 ||
        frame_bgr.width() < 640 || frame_bgr.height() < 360) {
        return false;
    }
    const double vscale = clamp_vscale(mapper.vertical_scale());
    const int step = std::max(2, static_cast<int>(std::lround(4.0 * std::max(0.25, mapper.scale()))));
    const int ch = frame_bgr.channels();

    auto warm_ratio_and_mean = [&](const Rect& raw_r, double& out_mean) -> double {
        const Rect r = raw_r.clamped(frame_bgr.width(), frame_bgr.height());
        if (r.empty()) {
            out_mean = 0.0;
            return 0.0;
        }
        int total = 0;
        int warm = 0;
        double sum = 0.0;
        for (int y = r.y; y < r.bottom(); y += step) {
            const std::uint8_t* row = frame_bgr.row(y);
            for (int x = r.x; x < r.right(); x += step) {
                const std::uint8_t* p = row + static_cast<std::size_t>(x) * static_cast<std::size_t>(ch);
                const int b = p[0];
                const int g = p[1];
                const int rv = p[2];
                const int mx = std::max({b, g, rv});
                const int mn = std::min({b, g, rv});
                const int sat = (mx > 0) ? ((mx - mn) * 255 / mx) : 0;
                const int gray = (b + 2 * g + rv) / 4;
                sum += static_cast<double>(gray);
                ++total;
                if (mx >= 160 && sat <= 58 && rv >= (b - 8) && (rv - b) <= 55) {
                    ++warm;
                }
            }
        }
        out_mean = (total > 0) ? (sum / static_cast<double>(total)) : 0.0;
        return (total > 0) ? (static_cast<double>(warm) / static_cast<double>(total)) : 0.0;
    };

    double card_mean = 0.0;
    const Rect card = map_centered_modal_rect(mapper, 420.0, 230.0, 860.0, 440.0, 1.0, vscale);
    const double card_warm = warm_ratio_and_mean(card, card_mean);
    if (card_warm < 0.55) {
        return false;
    }

    double tl_mean = 0.0;
    double tr_mean = 0.0;
    const double tl_warm =
        warm_ratio_and_mean(mapper.map_roi({Anchor::TopLeft, 20.0, 20.0, 100.0, 100.0}), tl_mean);
    const double tr_warm =
        warm_ratio_and_mean(mapper.map_roi({Anchor::TopRight, -120.0, 20.0, 100.0, 100.0}), tr_mean);
    if (tl_warm >= 0.70 && tr_warm >= 0.70) {
        return false;
    }
    return (card_mean - 0.5 * (tl_mean + tr_mean)) >= 35.0;
}

OverlayHandleResult OverlayGuard::handle_network_disconnect(
    ServiceContext& ctx,
    perception::FramePerception& fp,
    const OverlayVerdict& verdict,
    const GuardPolicy& policy) {
    OverlayHandleResult res{};
    res.kind = OverlayKind::NetworkDisconnect;

    if (!policy.can_act_network_reconnect()) {
        res.deferred_by_policy = true;
        res.message = "overlay_guard: network reconnect deferred by GuardPolicy";
        return res;
    }

    if (ctx.touch == nullptr || ctx.mapper == nullptr) {
        res.error_code = ErrorCode::EnvRuntimeUnavailable;
        res.message = "overlay_guard: touch or mapper unavailable";
        return res;
    }

    const double start_t = ctx.clock.now_s();
    if (!std::isfinite(start_t)) {
        res.requires_stop = true;
        res.error_code = ErrorCode::GuardOverlayTimeout;
        res.message = "overlay_guard: non-finite clock timestamp";
        return res;
    }

    policy.prepare_touch_safely(ctx.touch);
    int used_in_window = 0;
    if (!quota_->try_consume(start_t, &used_in_window)) {
        res.circuit_open = true;
        res.requires_stop = true;
        res.retries_in_window = used_in_window;
        res.error_code = ErrorCode::GuardNetworkCircuitOpen;
        res.message = "overlay_guard: network reconnect circuit open (10m quota exhausted)";
        ctx.emit_err("[GUARD_NETWORK_CIRCUIT_OPEN] 10 分钟滑动窗口断网重连配额已耗尽，触发会话级熔断");
        return res;
    }

    res.retries_in_window = used_in_window;

    if (policy.on_pause_metrics) {
        policy.on_pause_metrics();
    }
    struct MetricsResumeGuard {
        const std::function<void()>& fn;
        ~MetricsResumeGuard() noexcept {
            if (fn) {
                fn();
            }
        }
    } resume_guard{policy.on_resume_metrics};

    if (!ctx.touch->click(verdict.action_pt.x, verdict.action_pt.y)) {
        res.error_code = ErrorCode::TaskInternalError;
        res.message = "overlay_guard: reconnect click failed";
        return res;
    }
    res.handled = true;
    ++res.clicks;

    if (!ctx.capture_frame) {
        res.cleared = true;
        res.message = "network_reconnect_clicked";
        return res;
    }

    const NetworkCircuitConfig cfg = quota_->config();
    const double deadline = start_t + cfg.max_wait_seconds;
    ctx.clock.sleep_s(std::min(0.65, std::max(0.0, deadline - ctx.clock.now_s())));

    int ready_streak = 0;
    int stalled_iters = 0;
    double prev_now = ctx.clock.now_s();
    double last_modal_click_at = start_t;

    while (!ctx.should_stop()) {
        const double now = ctx.clock.now_s();
        if (!std::isfinite(now) || now >= deadline) {
            res.requires_stop = true;
            res.error_code = ErrorCode::GuardOverlayTimeout;
            res.message = "overlay_guard: network reconnect wait timeout";
            return res;
        }
        if (now <= prev_now) {
            if (++stalled_iters > 200) {
                res.requires_stop = true;
                res.error_code = ErrorCode::GuardOverlayTimeout;
                res.message = "overlay_guard: clock stalled during reconnect";
                return res;
            }
        } else {
            prev_now = now;
            stalled_iters = 0;
        }

        auto cap = ctx.capture_into_perception(fp);
        if (!cap.ok()) {
            res.error_code = cap.code;
            res.message = cap.error;
            return res;
        }

        const OverlayVerdict again = evaluate_overlay(fp, ctx, policy, ctx.clock.now_s());
        if (again.kind == OverlayKind::NetworkFatalRisk) {
            res.blocked_unsafe = true;
            res.requires_stop = true;
            res.error_code = again.error_code;
            res.message = "overlay_guard: manual login/security risk during reconnect";
            ctx.emit_risk(again.risk_category, res.message);
            return res;
        }
        if (again.kind == OverlayKind::PaymentRiskBlocked) {
            res.blocked_unsafe = true;
            res.requires_stop = true;
            res.error_code = ErrorCode::GuardPaymentRiskBlocked;
            res.message = "overlay_guard: payment/exit risk during reconnect";
            return res;
        }
        if (again.kind == OverlayKind::NetworkDisconnect) {
            ready_streak = 0;
            const double cur_now = ctx.clock.now_s();
            if (!std::isfinite(cur_now)) {
                res.requires_stop = true;
                res.error_code = ErrorCode::GuardOverlayTimeout;
                res.message = "overlay_guard: non-finite clock during retry";
                return res;
            }
            if ((cur_now - last_modal_click_at) >= 2.2) {
                int used = 0;
                if (!quota_->try_consume(cur_now, &used)) {
                    res.circuit_open = true;
                    res.requires_stop = true;
                    res.retries_in_window = used;
                    res.error_code = ErrorCode::GuardNetworkCircuitOpen;
                    res.message = "overlay_guard: network reconnect circuit open during retry";
                    return res;
                }
                res.retries_in_window = used;
                last_modal_click_at = cur_now;
                if (ctx.touch->click(again.action_pt.x, again.action_pt.y)) {
                    ++res.clicks;
                }
                ctx.clock.sleep_s(std::min(0.65, std::max(0.0, deadline - ctx.clock.now_s())));
                continue;
            }
            ctx.clock.sleep_s(std::min(0.40, std::max(0.05, deadline - cur_now)));
            continue;
        }

        if (ctx.ocr.valid()) {
            const auto title_res = fp.get_ocr_roi(ctx.ocr, ctx.mapper->roi("title_btn"));
            if (title_res.ok()) {
                if (const auto hit = perception::find_ocr_any(title_res.value, kTitleReentryKeywords);
                    hit.has_value()) {
                    ready_streak = 0;
                    const Point pt = !hit->box.empty() ? hit->box.center() : ctx.mapper->point("title_start_button");
                    if (ctx.touch->click(pt.x, pt.y)) {
                        ++res.clicks;
                    }
                    ctx.clock.sleep_s(std::min(1.0, std::max(0.0, deadline - ctx.clock.now_s())));
                    continue;
                }
            }
        }

        if (is_main_world_after_reconnect(ctx, fp)) {
            if (++ready_streak >= 2) {
                res.cleared = true;
                res.message = "network_reconnected";
                return res;
            }
            ctx.clock.sleep_s(std::min(0.45, std::max(0.05, deadline - ctx.clock.now_s())));
            continue;
        }
        ready_streak = 0;

        if (policy.can_act_overlay() && again.safe_to_act &&
            (again.kind == OverlayKind::MonthlyCardReward ||
             again.kind == OverlayKind::BattlePassFreeClaim ||
             again.kind == OverlayKind::RewardPopup ||
             again.kind == OverlayKind::GuideModal ||
             again.kind == OverlayKind::BlankCloseOverlay)) {
            if (ctx.touch->click(again.action_pt.x, again.action_pt.y)) {
                ++res.clicks;
            }
        }
        ctx.clock.sleep_s(std::min(0.50, std::max(0.05, deadline - ctx.clock.now_s())));
    }

    res.error_code = ErrorCode::TaskCancelled;
    res.message = "overlay_guard: reconnect stopped";
    return res;
}

} // namespace petit::services
