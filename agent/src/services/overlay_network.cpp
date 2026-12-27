#include "petit/services/overlay_guard.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "overlay_network_internal.hpp"
#include "petit/common/runtime/op_tracer.hpp"
#include "petit/common/runtime/task_profile.hpp"
#include "petit/common/text/ascii_str.hpp"
#include "petit/perception/ocr/ocr_utils.hpp"
#include "petit/runtime_file_utils.hpp"
#include "petit/services/phone_menu.hpp"

namespace petit::services {

namespace {

constexpr double kModalCenterX720 = 640.0;
constexpr double kModalCenterY720 = 360.0;

std::vector<std::string> to_lower_list(std::vector<std::string> items) {
    for (auto& s : items) {
        s = common::to_lower_ascii(s);
    }
    return items;
}

struct L2OverlayProfilePair {
    std::shared_ptr<const detail::OverlayGuardProfile> guard;
    std::shared_ptr<const detail::OverlayNetworkProfile> net;
};

const L2OverlayProfilePair& default_overlay_profiles() {
    static const L2OverlayProfilePair kDef{
        std::make_shared<const detail::OverlayGuardProfile>(),
        std::make_shared<const detail::OverlayNetworkProfile>(),
    };
    return kDef;
}

L2OverlayProfilePair load_overlay_profiles_cached(const ResourceResolver* resolver) {
    if (resolver == nullptr) {
        return default_overlay_profiles();
    }
    static common::FingerprintCache<L2OverlayProfilePair> g_cache;
    const std::string fp = common::TaskProfile::layer_fingerprint(resolver, "task_profiles/l2_guards.json");
    const auto cached = g_cache.get_or_load(fp, [&]() {
        const auto prof = common::TaskProfile::load(resolver, "task_profiles/l2_guards.json");
        const auto gsec = prof.root().section("overlay_guard");
        const auto nsec = prof.root().section("overlay_network");

        auto g = std::make_shared<detail::OverlayGuardProfile>();
        const detail::OverlayGuardProfile gdef{};
        g->pure_exit_confirm_keywords =
            gsec.read_string_list("pure_exit_confirm_keywords", gdef.pure_exit_confirm_keywords, true);
        g->reward_owned_prefix = gsec.read_string("reward_owned_prefix", gdef.reward_owned_prefix, /*allow_empty=*/true);
        g->reward_owned_min_score = gsec.read_double("reward_owned_min_score", gdef.reward_owned_min_score, 0.0, 1.0);
        g->max_reward_detail_recoveries =
            gsec.read_int("max_reward_detail_recoveries", gdef.max_reward_detail_recoveries, 0, 10);
        g->dismiss_sleep_s = gsec.read_double("dismiss_sleep_s", gdef.dismiss_sleep_s, 0.05, 5.0);
        g->friend_summary_sleep_s = gsec.read_double("friend_summary_sleep_s", gdef.friend_summary_sleep_s, 0.05, 5.0);
        g->call_hangup_sleep_s = gsec.read_double("call_hangup_sleep_s", gdef.call_hangup_sleep_s, 0.05, 5.0);

        auto n = std::make_shared<detail::OverlayNetworkProfile>();
        const detail::OverlayNetworkProfile ndef{};
        const auto center_pt = nsec.read_point720("modal_center_720", ndef.modal_center_x_720, ndef.modal_center_y_720);
        n->modal_center_x_720 = center_pt.x;
        n->modal_center_y_720 = center_pt.y;
        const auto fb_pt = nsec.read_point720(
            "right_reconnect_fallback_720", ndef.right_reconnect_fallback_x_720, ndef.right_reconnect_fallback_y_720);
        n->right_reconnect_fallback_x_720 = fb_pt.x;
        n->right_reconnect_fallback_y_720 = fb_pt.y;
        n->button_min_y_720 = nsec.read_double("button_min_y_720", ndef.button_min_y_720, 0.0, 720.0);
        n->retry_click_cooldown_s = nsec.read_double("retry_click_cooldown_s", ndef.retry_click_cooldown_s, 0.2, 30.0);
        n->ready_streak_need = nsec.read_int("ready_streak_need", ndef.ready_streak_need, 1, 10);
        n->disconnect_keywords = nsec.read_string_list("disconnect_keywords", ndef.disconnect_keywords, true);
        n->explicit_reconnect_btns = nsec.read_string_list("explicit_reconnect_btns", ndef.explicit_reconnect_btns, true);
        n->generic_reconnect_btns = nsec.read_string_list("generic_reconnect_btns", ndef.generic_reconnect_btns, true);
        n->confirm_btns = nsec.read_string_list("confirm_btns", ndef.confirm_btns, true);
        n->exit_button_forbid = nsec.read_string_list("exit_button_forbid", ndef.exit_button_forbid, true);
        n->left_exit_btns = nsec.read_string_list("left_exit_btns", ndef.left_exit_btns, true);
        n->remote_login_risk = to_lower_list(nsec.read_string_list("remote_login_risk", ndef.remote_login_risk, true));
        n->captcha_risk = to_lower_list(nsec.read_string_list("captcha_risk", ndef.captcha_risk, true));
        n->account_restrict_risk =
            to_lower_list(nsec.read_string_list("account_restrict_risk", ndef.account_restrict_risk, true));
        n->soft_manual_login_risk =
            to_lower_list(nsec.read_string_list("soft_manual_login_risk", ndef.soft_manual_login_risk, true));
        n->title_reentry_keywords = nsec.read_string_list("title_reentry_keywords", ndef.title_reentry_keywords, true);

        return std::make_shared<L2OverlayProfilePair>(L2OverlayProfilePair{std::move(g), std::move(n)});
    });
    return cached != nullptr ? *cached : default_overlay_profiles();
}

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

Point map_centered_modal_point(const CoordMapper& mapper,
                               double x_720,
                               double y_720,
                               double vscale,
                               double cx_720 = kModalCenterX720,
                               double cy_720 = kModalCenterY720) {
    const double vs = clamp_vscale(vscale);
    return mapper.map_point({Anchor::Center, x_720 - cx_720, (y_720 - cy_720) * vs});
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

bool is_network_forbidden_button(std::string_view text,
                                 const perception::UiLexicon& lexicon,
                                 const detail::OverlayNetworkProfile& cfg) {
    return common::contains_any(text, cfg.exit_button_forbid) ||
           lexicon.contains_any(text, perception::LexiconCategory::BattlePassPayForbid);
}

bool is_main_world_after_reconnect(ServiceContext& ctx, perception::FramePerception& fp) {
    if (!fp.has_frame() || ctx.mapper == nullptr) {
        return false;
    }
    if (detect_center_modal_cue_fast(fp.frame(), *ctx.mapper)) {
        return false;
    }
    return PhoneMenuService::is_main_world_hud(ctx, fp);
}

} // namespace

namespace detail {

std::shared_ptr<const OverlayGuardProfile> load_overlay_guard_profile(const ResourceResolver* resolver) {
    return load_overlay_profiles_cached(resolver).guard;
}

std::shared_ptr<const OverlayNetworkProfile> load_overlay_network_profile(const ResourceResolver* resolver) {
    return load_overlay_profiles_cached(resolver).net;
}

std::string detect_manual_login_risk(std::string_view joined_lower,
                                     const OverlayNetworkProfile& cfg) {
    if (common::contains_any(joined_lower, cfg.remote_login_risk)) {
        return "remote_login";
    }
    if (common::contains_any(joined_lower, cfg.account_restrict_risk)) {
        return "account_restricted";
    }
    if (common::contains_any(joined_lower, cfg.captcha_risk)) {
        return "security_captcha";
    }
    if (common::contains_any(joined_lower, cfg.soft_manual_login_risk)) {
        return (joined_lower.find("验证码") != std::string_view::npos) ? "security_captcha" : "manual_login";
    }
    return {};
}

std::optional<Point> locate_safe_reconnect_button(const std::vector<OcrHit>& hits,
                                                  const CoordMapper& mapper,
                                                  const perception::UiLexicon& lexicon,
                                                  const OverlayNetworkProfile& cfg) {
    const double vscale = clamp_vscale(mapper.vertical_scale());
    const double sc = std::max(0.25, mapper.scale());
    const Point center_pt = mapper.map_point({Anchor::Center, 0.0, 0.0});
    const int button_min_y = map_centered_modal_point(
        mapper, cfg.modal_center_x_720, cfg.button_min_y_720, vscale,
        cfg.modal_center_x_720, cfg.modal_center_y_720).y;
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
        if (c.y >= button_min_y && is_network_forbidden_button(t, lexicon, cfg)) {
            forbidden_centers.push_back(c);
            if (!left_exit_cx.has_value() && c.x < left_exit_max_x &&
                common::contains_any(t, cfg.left_exit_btns)) {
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

    const bool has_body = common::contains_any(joined, cfg.disconnect_keywords);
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
        if (t.empty() || is_network_forbidden_button(t, lexicon, cfg)) {
            continue;
        }
        if (common::contains_any(t, cfg.explicit_reconnect_btns) && safe_from_forbidden(c)) {
            return c;
        }
        if (!generic_btn.has_value() && common::contains_any(t, cfg.generic_reconnect_btns) &&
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
        if (t.empty() || is_network_forbidden_button(t, lexicon, cfg)) {
            continue;
        }
        const std::string cjk = extract_cjk_only(t);
        const bool is_confirm = std::any_of(cfg.confirm_btns.begin(), cfg.confirm_btns.end(),
                                            [&](const std::string& kw) { return !kw.empty() && cjk == kw; });
        if (is_confirm && safe_from_forbidden(c)) {
            return c;
        }
    }

    const bool right_has_forbidden =
        std::any_of(forbidden_centers.begin(), forbidden_centers.end(),
                    [left_exit_max_x](const Point& fc) { return fc.x >= left_exit_max_x; });
    if (left_exit_cx.has_value() && !right_has_forbidden) {
        return map_centered_modal_point(
            mapper, cfg.right_reconnect_fallback_x_720, cfg.right_reconnect_fallback_y_720, vscale,
            cfg.modal_center_x_720, cfg.modal_center_y_720);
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
    // 同时清理过期与未来时间戳（如测试时钟重置或异常回拨），避免残留记录永久占满 10 分钟熔断窗口。
    std::erase_if(timestamps_, [cutoff, now_s](double ts) { return ts < cutoff || ts > now_s; });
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

bool detect_dimmed_reward_overlay_cue_fast(const ImageView& frame_bgr, const CoordMapper& mapper) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3 ||
        frame_bgr.width() < 640 || frame_bgr.height() < 360) {
        return false;
    }
    const int ch = frame_bgr.channels();
    const int corner_step = std::max(2, static_cast<int>(std::lround(4.0 * std::max(0.25, mapper.scale()))));
    auto region_mean_luma = [&](const Rect& raw_r) -> double {
        const Rect r = raw_r.clamped(frame_bgr.width(), frame_bgr.height());
        if (r.empty()) return 255.0;
        double sum = 0.0;
        int cnt = 0;
        for (int y = r.y; y < r.bottom(); y += corner_step) {
            const std::uint8_t* row = frame_bgr.row(y);
            for (int x = r.x; x < r.right(); x += corner_step) {
                const std::uint8_t* p = row + static_cast<std::size_t>(x) * static_cast<std::size_t>(ch);
                sum += static_cast<double>(p[0] + 2 * p[1] + p[2]) * 0.25;
                ++cnt;
            }
        }
        return (cnt > 0) ? (sum / static_cast<double>(cnt)) : 255.0;
    };

    // 1. 全屏半透明暗幕校验：左右顶角均被压暗（排斥亮雪地/晴天主世界，同时排斥纯黑加载屏）。
    const double tl_mean = region_mean_luma(mapper.map_roi({Anchor::TopLeft, 20.0, 20.0, 100.0, 100.0}));
    const double tr_mean = region_mean_luma(mapper.map_roi({Anchor::TopRight, -120.0, 20.0, 100.0, 100.0}));
    if (tl_mean > 145.0 || tr_mean > 145.0 || (tl_mean < 4.0 && tr_mean < 4.0)) {
        return false;
    }

    // 2. 底部居中「点击任意处领取奖励 / 点击屏幕继续」白字窄带校验（暗底 + 清晰低饱和白字跳变边缘）。
    const Rect band = mapper.bottom_anchored_roi("blocking_prompt", 0)
                          .clamped(frame_bgr.width(), frame_bgr.height());
    // 取底部文字真实落区（约 y=605..705, x=430..850 @720p），避免卡片底缘杂入。
    const Rect text_band = Rect{
        band.x + band.w * 18 / 100,
        band.y + band.h * 35 / 100,
        band.w * 64 / 100,
        band.h * 58 / 100,
    }.clamped(frame_bgr.width(), frame_bgr.height());
    if (text_band.w < 40 || text_band.h < 16) {
        return false;
    }

    const int step = std::max(1, static_cast<int>(std::lround(2.0 * std::max(0.25, mapper.scale()))));
    int total = 0;
    int white_px = 0;
    int strong_edges = 0;
    int max_row_edges = 0;
    int min_white_x = text_band.right();
    int max_white_x = text_band.x - 1;
    double bg_sum = 0.0;
    int bg_cnt = 0;
    double white_sum = 0.0;
    for (int y = text_band.y; y < text_band.bottom(); y += step) {
        const std::uint8_t* row = frame_bgr.row(y);
        int prev_gray = -1;
        int row_edges = 0;
        for (int x = text_band.x; x < text_band.right(); x += step) {
            const std::uint8_t* p = row + static_cast<std::size_t>(x) * static_cast<std::size_t>(ch);
            const int b = p[0], g = p[1], rv = p[2];
            const int mx = std::max({b, g, rv});
            const int mn = std::min({b, g, rv});
            const int sat = (mx > 0) ? ((mx - mn) * 255 / mx) : 0;
            const int gray = (b + 2 * g + rv) / 4;
            ++total;
            if (gray >= 195 && sat <= 55) {
                ++white_px;
                white_sum += static_cast<double>(gray);
                if (x < min_white_x) min_white_x = x;
                if (x > max_white_x) max_white_x = x;
            } else {
                bg_sum += static_cast<double>(gray);
                ++bg_cnt;
            }
            if (prev_gray >= 0 && std::abs(gray - prev_gray) >= 65) {
                ++strong_edges;
                ++row_edges;
            }
            prev_gray = gray;
        }
        if (row_edges > max_row_edges) {
            max_row_edges = row_edges;
        }
    }
    if (total <= 0 || bg_cnt <= 0 || white_px < 10 || strong_edges < 12) {
        return false;
    }
    // 真实底部提示文字（「点击任意处领取奖励 / 点击屏幕继续」）呈宽水平展开且单行多笔画跳变；
    // 排斥鱼塘暗草地/傍晚场景中脚下 8-20px 窄垂直引导白线（跨度窄且单行仅 2 次边缘跳变）。
    const int min_text_span_px = std::max(28, static_cast<int>(std::lround(48.0 * std::max(0.25, mapper.scale()))));
    if (max_white_x < min_white_x || (max_white_x - min_white_x) < min_text_span_px || max_row_edges < 6) {
        return false;
    }
    const double white_ratio = static_cast<double>(white_px) / static_cast<double>(total);
    if (white_ratio < 0.0025 || white_ratio > 0.25) {
        return false;
    }
    const double bg_mean = bg_sum / static_cast<double>(bg_cnt);
    const double white_mean = white_sum / static_cast<double>(white_px);
    return bg_mean <= 135.0 && (white_mean - bg_mean) >= 75.0;
}

OverlayHandleResult OverlayGuard::handle_network_disconnect(
    ServiceContext& ctx,
    perception::FramePerception& fp,
    const OverlayVerdict& verdict,
    const GuardPolicy& policy) {
    PETIT_OP_SPAN(common::OpCategory::GuardNetwork, "network_reconnect");
    OverlayHandleResult res{};
    res.kind = OverlayKind::NetworkDisconnect;
    // 内部重连轮询必须使用局部 FramePerception，避免把栈上临时帧绑定到调用方 fp 触发 UAF；
    // 若重连已发起点击，退出前统一失效调用方 fp 槽位并清守卫帧缓存。
    struct CallerFpInvalidateGuard {
        OverlayGuard& self;
        perception::FramePerception& caller_fp;
        const OverlayHandleResult& result;
        ~CallerFpInvalidateGuard() noexcept {
            if (result.handled || result.clicks > 0) {
                caller_fp.invalidate();
                self.reset_frame_cache();
            }
        }
    } caller_fp_guard{*this, fp, res};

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
    PETIT_OP_PAUSE();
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

    const auto net_cfg = detail::load_overlay_network_profile(ctx.resolver);
    const NetworkCircuitConfig cfg = quota_->config();
    const double deadline = start_t + cfg.max_wait_seconds;
    ctx.clock.sleep_s(std::min(0.65, std::max(0.0, deadline - ctx.clock.now_s())));

    int ready_streak = 0;
    int stalled_iters = 0;
    double prev_now = ctx.clock.now_s();
    double last_modal_click_at = start_t;
    perception::FramePerception local_fp;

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

        auto cap = ctx.capture_scoped(local_fp);
        if (!cap.ok()) {
            res.error_code = cap.code;
            res.message = cap.error;
            return res;
        }

        const OverlayVerdict again = evaluate_overlay(local_fp, ctx, policy, ctx.clock.now_s());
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
            if ((cur_now - last_modal_click_at) >= net_cfg->retry_click_cooldown_s) {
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
            const auto title_res = local_fp.get_ocr_roi(ctx.ocr, ctx.mapper->roi("title_btn"));
            if (title_res.ok()) {
                if (const auto hit = perception::find_ocr_any(title_res.value, net_cfg->title_reentry_keywords);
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

        if (is_main_world_after_reconnect(ctx, local_fp)) {
            if (++ready_streak >= net_cfg->ready_streak_need) {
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
