#include "fishing_core.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "petit/common/input/input_guards.hpp"
#include "petit/fishing_funnel.hpp"
#include "petit/redline_detector.hpp"
#include "petit/reel_background.hpp"

namespace petit {

namespace {

inline bool is_toast_white_bgr(const std::uint8_t* p) noexcept {
    const int b = p[0], g = p[1], r = p[2];
    const int mx = std::max({b, g, r});
    if (mx < 200) return false;
    const int mn = std::min({b, g, r});
    return (mx - mn) * 255 <= 65 * mx;
}

struct CatchToastDiffStats {
    double mean_l1 = 0.0;
    int white_xor_px = 0;
    double white_xor_ratio = 0.0;
};

// 计算两张同尺寸 catch_toast 裁剪图的通道均值 L1 差异与白字掩膜空间异或比例，
// 既能排除静态常驻备忘录（白字坐标重合 XOR≈0），也能避免备忘录 white_px 触顶 240 钳位时屏蔽新弹出鱼获条。
CatchToastDiffStats compare_catch_toast_crops(const ImageView& cur, const ImageView& base) {
    CatchToastDiffStats out{};
    if (cur.empty() || base.empty() || cur.width() != base.width() || cur.height() != base.height() ||
        cur.channels() < 3 || base.channels() < 3) {
        return out;
    }
    std::int64_t l1_sum = 0;
    std::int64_t l1_cnt = 0;
    int cur_white = 0;
    int base_white = 0;
    int xor_white = 0;
    for (int y = 0; y < cur.height(); y += 2) {
        const std::uint8_t* ra = cur.row(y);
        const std::uint8_t* rb = base.row(y);
        for (int x = 0; x < cur.width(); x += 2) {
            const std::uint8_t* pa = ra + static_cast<std::size_t>(x) * static_cast<std::size_t>(cur.channels());
            const std::uint8_t* pb = rb + static_cast<std::size_t>(x) * static_cast<std::size_t>(base.channels());
            l1_sum += std::abs(static_cast<int>(pa[0]) - static_cast<int>(pb[0])) +
                      std::abs(static_cast<int>(pa[1]) - static_cast<int>(pb[1])) +
                      std::abs(static_cast<int>(pa[2]) - static_cast<int>(pb[2]));
            l1_cnt += 3;
            const bool wa = is_toast_white_bgr(pa);
            const bool wb = is_toast_white_bgr(pb);
            if (wa) ++cur_white;
            if (wb) ++base_white;
            if (wa != wb) ++xor_white;
        }
    }
    if (l1_cnt > 0) {
        out.mean_l1 = static_cast<double>(l1_sum) / static_cast<double>(l1_cnt);
    }
    out.white_xor_px = xor_white;
    const int white_denom = cur_white + base_white;
    if (white_denom > 0) {
        out.white_xor_ratio = static_cast<double>(xor_white) / static_cast<double>(white_denom);
    }
    return out;
}

} // namespace

// 零 OCR 极速识别右下角钓鱼主按钮状态（<0.15ms），支持早/白/昏/夜全时段基线差分：
// 1) 普通钓鱼：咬钩点击后保持俯视角+鱼竿图标，按钮周围持续出现亮黄色波动环 (spool_core < 0.34)，需高频连点；
//    若提供咬钩前平静帧 calm_baseline，则要求相对背景有真实正向黄度增量，抑制黄昏/暖木静态背景误触发，
//    同时对暗夜低亮度黄波放宽 V>=175（需强 ΔR>=48, ΔG>=36, Δ(R-B)>=40）保证暗夜不漏检；
// 2) 需要拉线的钓鱼：点击起竿后切换为白色圆形渔轮摇柄图标且无黄色波动 (white_ratio >= 0.042, spool_core >= 0.34)。
ReelButtonVisual inspect_reel_button_visual(const ImageView& fv,
                                            const CoordMapper& mapper,
                                            const ImageView& calm_baseline) {
    ReelButtonVisual out{};
    if (fv.empty() || fv.channels() < 3 || fv.width() < 320 || fv.height() < 240) {
        return out;
    }
    const double s = std::max(0.25, mapper.scale());
    const int fw = fv.width();
    const int fh = fv.height();
    const bool has_baseline = !calm_baseline.empty() && calm_baseline.channels() >= 3 &&
                              calm_baseline.width() == fw && calm_baseline.height() == fh;
    const int x0 = std::clamp(static_cast<int>(std::lround(fw - 245.0 * s)), 0, fw - 1);
    const int x1 = std::clamp(static_cast<int>(std::lround(fw - 45.0 * s)), x0 + 1, fw);
    const int y0 = std::clamp(static_cast<int>(std::lround(fh - 275.0 * s)), 0, fh - 1);
    const int y1 = std::clamp(static_cast<int>(std::lround(fh - 75.0 * s)), y0 + 1, fh);
    const int step = std::max(1, static_cast<int>(std::lround(2.0 * s)));

    auto is_spool_white = [](int b, int g, int r) noexcept -> bool {
        if (r < 190 || g < 190 || b < 180) return false;
        const int mx = std::max({b, g, r});
        const int mn = std::min({b, g, r});
        return mx >= 195 && (mx - mn) * 255 <= 52 * mx;
    };

    int total = 0;
    int yellow_cnt = 0;
    int yellow_quad_cnt[4] = {0, 0, 0, 0};
    const int roi_cx = (x0 + x1) / 2;
    const int roi_cy = (y0 + y1) / 2;
    std::vector<int> wx;
    std::vector<int> wy;
    wx.reserve(256);
    wy.reserve(256);

    for (int y = y0; y < y1; y += step) {
        const std::uint8_t* row = fv.ptr(0, y);
        const std::uint8_t* brow = has_baseline ? calm_baseline.ptr(0, y) : nullptr;
        for (int x = x0; x < x1; x += step) {
            const int b = row[x * 3 + 0];
            const int g = row[x * 3 + 1];
            const int r = row[x * 3 + 2];
            ++total;
            bool is_yellow_px = false;
            if (has_baseline) {
                const int bb = brow[x * 3 + 0];
                const int bg = brow[x * 3 + 1];
                const int br = brow[x * 3 + 2];
                const int dr = r - br;
                const int dg = g - bg;
                const int db = b - bb;
                const int l1_diff = std::abs(dr) + std::abs(dg) + std::abs(db);
                const bool has_warm_delta = (dr >= 22 && dg >= 16) || (l1_diff >= 45 && dr >= 15);
                if (has_warm_delta) {
                    const bool bright_day_cand = (r >= 215 && g >= 185 && (r - b) >= 105 && (g - b) >= 75);
                    const bool dark_night_cand =
                        (r >= 180 && g >= 150 && (r - b) >= 85 && (g - b) >= 55 &&
                         dr >= 48 && dg >= 36 && (dr - db) >= 40);
                    if (bright_day_cand || dark_night_cand) {
                        std::uint8_t hh = 0, ss = 0, vv = 0;
                        bgr_to_hsv_pixel(static_cast<std::uint8_t>(b),
                                         static_cast<std::uint8_t>(g),
                                         static_cast<std::uint8_t>(r), hh, ss, vv);
                        if ((bright_day_cand && hh >= 21 && hh <= 34 && ss >= 135 && vv >= 210) ||
                            (dark_night_cand && hh >= 19 && hh <= 36 && ss >= 115 && vv >= 175)) {
                            is_yellow_px = true;
                        }
                    }
                }
            } else if (r >= 215 && g >= 185 && (r - b) >= 105 && (g - b) >= 75) {
                std::uint8_t hh = 0, ss = 0, vv = 0;
                bgr_to_hsv_pixel(static_cast<std::uint8_t>(b),
                                 static_cast<std::uint8_t>(g),
                                 static_cast<std::uint8_t>(r), hh, ss, vv);
                if (hh >= 21 && hh <= 34 && ss >= 135 && vv >= 210) {
                    is_yellow_px = true;
                }
            }
            if (is_yellow_px) {
                ++yellow_cnt;
                const int q = (y >= roi_cy ? 2 : 0) + (x >= roi_cx ? 1 : 0);
                ++yellow_quad_cnt[q];
            }
            if (is_spool_white(b, g, r)) {
                wx.push_back(x);
                wy.push_back(y);
            }
        }
    }
    if (total <= 0) {
        return out;
    }
    out.bright_yellow_ratio = static_cast<double>(yellow_cnt) / static_cast<double>(total);
    out.white_ratio = static_cast<double>(wx.size()) / static_cast<double>(total);

    if (out.white_ratio >= 0.042 && wx.size() >= 12) {
        auto mid_x = wx.begin() + static_cast<std::ptrdiff_t>(wx.size() / 2);
        auto mid_y = wy.begin() + static_cast<std::ptrdiff_t>(wy.size() / 2);
        std::nth_element(wx.begin(), mid_x, wx.end());
        std::nth_element(wy.begin(), mid_y, wy.end());
        const int wcx = *mid_x;
        const int wcy = *mid_y;
        const int rad = std::max(4, static_cast<int>(std::lround(19.0 * s)));
        const int cx0 = std::max(x0, wcx - rad);
        const int cx1 = std::min(x1, wcx + rad + 1);
        const int cy0 = std::max(y0, wcy - rad);
        const int cy1 = std::min(y1, wcy + rad + 1);
        int core_total = 0;
        int core_white = 0;
        for (int y = cy0; y < cy1; y += step) {
            const std::uint8_t* row = fv.ptr(0, y);
            for (int x = cx0; x < cx1; x += step) {
                ++core_total;
                if (is_spool_white(row[x * 3 + 0], row[x * 3 + 1], row[x * 3 + 2])) {
                    ++core_white;
                }
            }
        }
        if (core_total > 0) {
            out.spool_core_fill = static_cast<double>(core_white) / static_cast<double>(core_total);
        }
    }

    int yellow_quads = 0;
    const int min_quad_px = std::max(3, total / 250);
    for (int q = 0; q < 4; ++q) {
        if (yellow_quad_cnt[q] >= min_quad_px) {
            ++yellow_quads;
        }
    }
    out.has_reel_spool = (out.white_ratio >= 0.042 && out.spool_core_fill >= 0.34);
    out.has_yellow_ripple =
        !out.has_reel_spool && (out.bright_yellow_ratio >= 0.025) && (yellow_quads >= 3);
    return out;
}

namespace fishing_core {

// 零 OCR 极速评分左侧渔获弹窗帧（<0.1ms）：捕获收线末段仅存 ~0.9s 的左侧白字暗底鱼获浮条。
double score_catch_toast_frame(const ImageView& fv, const CoordMapper& mapper, const ReelTuningProfile* reel_prof) {
    static const ReelTuningProfile kDef{};
    const ReelTuningProfile& rp = (reel_prof != nullptr) ? *reel_prof : kDef;
    if (fv.empty() || fv.channels() < 3) return 0.0;
    const Rect r = mapper.roi("catch_toast");
    if (r.w < 24 || r.h < 16) return 0.0;
    const int x0 = std::clamp(r.x, 0, fv.width() - 1);
    const int y0 = std::clamp(r.y, 0, fv.height() - 1);
    const int x1 = std::clamp(r.right(), x0 + 1, fv.width());
    const int y1 = std::clamp(r.bottom(), y0 + 1, fv.height());
    int white_px = 0, left_white_px = 0, dark_px = 0, total = 0;
    const int left_cut = x0 + std::max(1, (x1 - x0) / 2);
    for (int y = y0; y < y1; y += 2) {
        const std::uint8_t* row = fv.ptr(0, y);
        for (int x = x0; x < x1; x += 2) {
            const int b = row[x * 3 + 0], g = row[x * 3 + 1], rr = row[x * 3 + 2];
            const int mx = std::max({b, g, rr});
            const int mn = std::min({b, g, rr});
            const int sat = (mx > 0) ? ((mx - mn) * 255 / mx) : 0;
            ++total;
            if (mx >= 200 && sat <= 65) {
                ++white_px;
                if (x < left_cut) ++left_white_px;
            } else if (mx <= rp.toast_dark_luma_max) {
                ++dark_px;
            }
        }
    }
    if (total <= 0) return 0.0;
    const double white_ratio = static_cast<double>(white_px) / static_cast<double>(total);
    const double dark_ratio = static_cast<double>(dark_px) / static_cast<double>(total);
    if (white_px < 10 || left_white_px < 5 || white_ratio > rp.toast_white_ratio_max || dark_ratio < rp.toast_dark_ratio_min) {
        return 0.0;
    }
    return static_cast<double>(std::min(white_px, 240)) * (1.0 + dark_ratio);
}

bool is_new_catch_toast_pop_in(double cur_score, const ImageView& cur_crop, double base_score,
                               const ImageView& base_crop, const ReelTuningProfile* reel_prof) {
    static const ReelTuningProfile kDef{};
    const ReelTuningProfile& rp = (reel_prof != nullptr) ? *reel_prof : kDef;
    if (cur_score <= 0.0) return false;
    if (base_score <= 0.0) return true;
    if (base_crop.empty()) return cur_score >= base_score + 15.0;
    const CatchToastDiffStats diff = compare_catch_toast_crops(cur_crop, base_crop);
    if (diff.mean_l1 < rp.toast_diff_mean_l1_min) return false;
    if (cur_score >= base_score + 15.0) return true;
    // 兼容左栏常驻备忘录已触发 white_px >= 240 钳位导致分值增量被压扁的场景：白字分布重构即判为新弹出鱼获条。
    return diff.white_xor_px >= rp.toast_xor_px_min && diff.white_xor_ratio >= rp.toast_xor_ratio_min;
}

bool has_explicit_catch_verb_texts(const std::vector<std::string>& texts) {
    if (texts.empty() || is_line_snap_texts(texts)) return false;
    // 10c C2：通用动词「获得」不再单独放行无鱼名渔获结算（防「获得经验/获得物品」误计），
    // 带真实鱼名的「获得 虹鳟鱼 x1」仍由 extract_catch_info 产出 fish_name 走快速放行。
    for (const auto& t : texts) {
        if (t.find("钓到") != std::string::npos || t.find("钓上") != std::string::npos ||
            t.find("捕获") != std::string::npos) {
            return true;
        }
    }
    return false;
}

bool is_non_choice_dialogue(const DialogueDetector* dlg,
                            const ImageView& frame,
                            const CoordMapper& mapper) {
    if (dlg == nullptr || frame.empty()) return false;
    const auto hit = dlg->detect(frame, mapper);
    // 10c C1：普通选项气泡（DialogueKind::Choice）绝不视为新图鉴渔获对话。
    return hit.has_value() && hit->kind != DialogueKind::Choice;
}

bool has_new_catch_dialogue_evidence(const std::vector<std::string>& texts) {
    if (texts.empty() || is_line_snap_texts(texts)) return false;
    for (const auto& t : texts) {
        if (t.find("钓到") != std::string::npos || t.find("钓上") != std::string::npos ||
            t.find("捕获") != std::string::npos || t.find("新图鉴") != std::string::npos ||
            t.find("图鉴") != std::string::npos || t.find("新纪录") != std::string::npos ||
            t.find("新记录") != std::string::npos || t.find("焕彩") != std::string::npos ||
            t.find("少见的") != std::string::npos || t.find("第一次") != std::string::npos) {
            return true;
        }
    }
    return false;
}

} // namespace fishing_core

ReelResult run_reel_loop(TaskContext& ctx,
                         const FixedFishingConfig& cfg,
                         IlluminantCache& illum_cache,
                         const ImageView& calm_button_baseline) {
    PETIT_OP_SPAN(common::OpCategory::Action, "reel");
    ReelResult res{};
    if (ctx.frames == nullptr || ctx.touch == nullptr || ctx.clock == nullptr || ctx.mapper == nullptr) {
        res.outcome = ReelOutcome::CaptureFailed;
        return res;
    }

    const auto fishing_prof = load_fishing_tuning_profile(ctx.resolver);
    const ReelTuningProfile& rp = fishing_prof->reel;
    const double eff_initial_lift_hold_s =
        (std::abs(cfg.initial_lift_hold_s - FixedFishingConfig{}.initial_lift_hold_s) < 1e-9)
            ? rp.initial_lift_hold_s : cfg.initial_lift_hold_s;

    const Point cast_pt = ctx.mapper->point("cast_button");
    const double start_s = ctx.clock->now_s();
    RedLinePulser pulser(ctx.touch->capability(), rp.redline_clear_confirm_frames, rp.redline_event_debounce_s);
    RoundLineLock line_lock(ctx.mapper->roi("red_line"), ctx.mapper->scale(), rp.round_lock_pad_x_720, rp.round_lock_pad_y_720);
    ReelBackgroundModel bg_model(ctx.mapper->roi("red_line"), ctx.mapper->scale());

    bool holding = false;
    auto ensure_hold = [&]() {
        if (!holding && ctx.touch->down(0, cast_pt.x, cast_pt.y)) {
            holding = true;
        }
    };
    auto ensure_release = [&]() {
        if (holding || ctx.touch->is_pressed(0)) {
            (void)ctx.touch->up(0);
            holding = false;
        }
    };

    const CastStrategyProfile cast_prof = resolve_effective_cast_strategy_profile(cfg.cast_strategy, ctx.resolver);
    if (cast_prof.reel_immediate_hold_on_bite) {
        ensure_hold();
    } else {
        // mobile_refined：咬钩后先执行一次起竿短点，让客户端切换出「普通鱼黄色波动」或「拉线鱼白色渔轮」。
        ensure_hold();
        ctx.clock->sleep_s(0.060);
        ensure_release();
        ctx.clock->sleep_s(0.055);
    }

    bool ordinary_ripple_mode = false;
    bool line_pull_confirmed = false;
    bool logged_ordinary_mode = false;
    bool logged_pull_mode = false;
    [[maybe_unused]] double reel_cap_ms_sum = 0.0;
    [[maybe_unused]] int reel_frames = 0;
    [[maybe_unused]] auto reel_outcome_str = [](ReelOutcome oc) noexcept -> const char* {
        switch (oc) {
        case ReelOutcome::Caught: return "caught";
        case ReelOutcome::NewCatch: return "new_catch";
        case ReelOutcome::Timeout: return "timeout";
        case ReelOutcome::Stopped: return "stopped";
        case ReelOutcome::CaptureFailed: return "capture_failed";
        }
        return "unknown";
    };
    auto reel_telem_guard = common::make_scope_guard(
        [&]() {
            [[maybe_unused]] const double total_ms = std::max(0.0, (ctx.clock->now_s() - start_s) * 1000.0);
            PETIT_DBG_LOG(
                ctx,
                "[TELEM][REEL] algo=" + std::string(active_fishing_algo()) +
                    " outcome=" + std::string(reel_outcome_str(res.outcome)) +
                    " total_ms=" + std::to_string(static_cast<int>(std::lround(total_ms))) +
                    " cap_ms=" + std::to_string(static_cast<int>(std::lround(reel_cap_ms_sum))) +
                    " frames=" + std::to_string(reel_frames) +
                    " mode=" + std::string(line_pull_confirmed ? "pull" : (ordinary_ripple_mode ? "tap" : "init")) +
                    " red_ev=" + std::to_string(res.red_events) +
                    " taps=" + std::to_string(res.pulse_taps));
        },
        [&ctx](std::string_view err) {
            ctx.emit_log(std::string("[warn] ReelTelemGuard 退出日志异常: ") + std::string(err));
        });
    double last_yellow_ripple_t = start_s;
    int idle_streak = 0;
    double last_reel_metric_t = start_s;
    double last_popup_check_t = start_s;
    double last_bg_red_sample_t = start_s - 1.0;
    std::vector<Segment> bg_pending_segments;
    bg_pending_segments.reserve(6);
    std::vector<Segment> bg_ignore_segments;
    bg_ignore_segments.reserve(6);
    const int full_red_roi_px = ctx.mapper->roi("red_line").area();
    struct ToastCand {
        double score = 0.0;
        double t_s = 0.0;
        CatchToastFrame frame;
    };
    std::vector<ToastCand> toast_buf;
    toast_buf.reserve(4);
    std::vector<std::pair<double, CatchToastFrame>> recent_reel_frames;
    recent_reel_frames.reserve(6);
    double best_toast_full_score = 0.0;
    double best_toast_full_t_s = -1e9;
    Image best_toast_full_frame;
    const bool track_catch_toasts = cfg.ocr_catch_name || cfg.radiant_screenshot.enabled;
    bool toast_baseline_captured = false;
    double baseline_toast_score = 0.0;
    Image baseline_toast_crop;
    bool saw_toast_visual_pop_in = false;
    double last_red_tension_t = -1e9;
    Image last_pre_idle_snap_crop;
    Image first_idle_snap_crop;
    const Rect snap_roi_full = detail::line_snap_roi(*ctx.mapper);
    const Rect toast_primary_roi = ctx.mapper->roi("catch_toast");
    auto make_snap_crop = [&](const Image& frame) -> Image {
        const Rect r = snap_roi_full.clamped(frame.width(), frame.height());
        return r.empty() ? Image{} : frame.crop(r);
    };
    auto check_toast_visual_pop_in = [&](const Image& frame, double ts) {
        if (saw_toast_visual_pop_in || ts <= 0.0) return;
        const Rect r = toast_primary_roi.clamped(frame.width(), frame.height());
        if (r.empty()) return;
        const Image cur_crop = frame.crop(r);
        if (fishing_core::is_new_catch_toast_pop_in(ts, cur_crop.view(), baseline_toast_score, baseline_toast_crop.view(), &rp)) {
            saw_toast_visual_pop_in = true;
        }
    };
    auto make_toast_frame = [&](const Image& frame) {
        const Rect crop = catch_toast_capture_roi(ctx.mapper->roi("catch_toast"), frame.width(), frame.height());
        return CatchToastFrame{frame.crop(crop), crop};
    };
    double last_recent_reel_t = start_s - 1.0;
    auto finalize_toasts = [&]() {
        const double end_t = ctx.clock->now_s();
        toast_buf.erase(std::remove_if(toast_buf.begin(), toast_buf.end(),
                                       [&](const ToastCand& tc) { return (end_t - tc.t_s) > rp.toast_window_s; }),
                        toast_buf.end());
        std::sort(toast_buf.begin(), toast_buf.end(),
                  [](const ToastCand& a, const ToastCand& b) { return a.score > b.score; });
        const double best_ts = toast_buf.empty() ? 0.0 : toast_buf.front().score;
        (void)best_ts;
        bool has_fresh_toast = false;
        res.catch_toast_frames.clear();
        for (auto& tc : toast_buf) {
            if ((end_t - tc.t_s) <= rp.toast_fresh_cutoff_s) has_fresh_toast = true;
            res.catch_toast_frames.push_back(std::move(tc.frame));
        }
        const bool stale_without_pop = (baseline_toast_score > 0.0) && !saw_toast_visual_pop_in;
        if (!stale_without_pop && (res.catch_toast_frames.empty() || !has_fresh_toast) && !recent_reel_frames.empty()) {
            const double target_t = end_t - 1.4;
            std::size_t best_idx = 0;
            double best_dt = 1e9;
            for (std::size_t i = 0; i < recent_reel_frames.size(); ++i) {
                const double dt = std::abs(recent_reel_frames[i].first - target_t);
                if (dt < best_dt) {
                    best_dt = dt;
                    best_idx = i;
                }
            }
            res.catch_toast_frames.push_back(std::move(recent_reel_frames[best_idx].second));
        }
        res.saw_toast_visual_pop_in = saw_toast_visual_pop_in;
        if (cfg.radiant_screenshot.enabled && !best_toast_full_frame.empty()) {
            res.best_toast_full_frame = std::move(best_toast_full_frame);
        }
        PETIT_DBG_LOG(ctx, std::string("[REEL] Done ms=") +
                               std::to_string(static_cast<int>(std::lround((ctx.clock->now_s() - start_s) * 1000.0))) +
                               " mode=" + (line_pull_confirmed ? "spool" : (logged_ordinary_mode ? "yellow" : "fast")) +
                               " taps=" + std::to_string(res.pulse_taps) +
                               " red_ev=" + std::to_string(pulser.red_event_count()) +
                               " toasts=" + std::to_string(res.catch_toast_frames.size()) +
                               " pop_in=" + (saw_toast_visual_pop_in ? "1" : "0") +
                               " best_ts=" + std::to_string(static_cast<int>(std::lround(best_ts))));
    };

    while (true) {
        const double now_s = ctx.clock->now_s();
        const double elapsed = now_s - start_s;
        if (ctx.should_stop()) {
            ensure_release();
            res.outcome = ReelOutcome::Stopped;
            res.red_events = pulser.red_event_count();
            return res;
        }
        if (elapsed >= cfg.reel_timeout_s) {
            ensure_release();
            res.outcome = ReelOutcome::Timeout;
            res.red_events = pulser.red_event_count();
            return res;
        }
        // 不变量：进入红线控线态后，每次抓帧期间全程保持松键，避免抓帧耗时导致拉断鱼线。
        if (pulser.should_be_released_for_capture()) {
            ensure_release();
        }

        const double pre_cap_s = ctx.clock->now_s();
        auto cap = ctx.frames->capture();
        if (!cap.ok()) {
            ensure_release();
            res.outcome = ReelOutcome::CaptureFailed;
            res.red_events = pulser.red_event_count();
            return res;
        }
        const ImageView fv = cap.value.view();
        const double post_cap_s = ctx.clock->now_s();
        const double raw_cap_ms = std::max(0.0, (post_cap_s - pre_cap_s) * 1000.0);
        reel_cap_ms_sum += raw_cap_ms;
        ++reel_frames;
        if (auto* f = active_fishing_funnel(); f && raw_cap_ms > 0.0) {
            f->record_stage_ms(FunnelStage::Capture, raw_cap_ms);
        }
        const double cap_cost_s = std::clamp(post_cap_s - pre_cap_s, 0.0, 0.08);
        const double post_elapsed = post_cap_s - start_s;

        if (!toast_baseline_captured && post_elapsed < 0.35) {
            const bool early_idle = (cfg.idle_confirm_min_s <= 0.01) && fishing_core::is_idle_hud(ctx, fv);
            if (!early_idle) {
                baseline_toast_score = fishing_core::score_catch_toast_frame(fv, *ctx.mapper, &rp);
                res.had_stale_baseline_toast = (baseline_toast_score > 0.0);
                const Rect r = toast_primary_roi.clamped(cap.value.width(), cap.value.height());
                if (!r.empty()) baseline_toast_crop = cap.value.crop(r);
            }
            toast_baseline_captured = true;
        }

        if (post_elapsed >= 0.35 || cfg.idle_confirm_min_s <= 0.01) {
            const double ts = fishing_core::score_catch_toast_frame(fv, *ctx.mapper, &rp);
            check_toast_visual_pop_in(cap.value, ts);
            if (track_catch_toasts) {
                if ((post_cap_s - last_recent_reel_t) >= 0.35) {
                    last_recent_reel_t = post_cap_s;
                    recent_reel_frames.emplace_back(post_cap_s, make_toast_frame(cap.value));
                    if (recent_reel_frames.size() > 6) {
                        recent_reel_frames.erase(recent_reel_frames.begin());
                    }
                }
                const bool fresh_toast_allowed = (baseline_toast_score <= 0.0) || saw_toast_visual_pop_in;
                if (ts > 0.0 && fresh_toast_allowed) {
                    toast_buf.erase(
                        std::remove_if(toast_buf.begin(), toast_buf.end(),
                                       [&](const ToastCand& tc) { return (post_cap_s - tc.t_s) > rp.toast_window_s; }),
                        toast_buf.end());
                    if (cfg.radiant_screenshot.enabled &&
                        (ts > best_toast_full_score || (post_cap_s - best_toast_full_t_s) > rp.toast_window_s)) {
                        best_toast_full_score = ts;
                        best_toast_full_t_s = post_cap_s;
                        best_toast_full_frame = cap.value.clone();
                    }
                    bool merged_recent = false;
                    for (auto& tc : toast_buf) {
                        if (std::abs(post_cap_s - tc.t_s) < 0.18) {
                            merged_recent = true;
                            if (ts > tc.score) {
                                tc.score = ts;
                                tc.t_s = post_cap_s;
                                tc.frame = make_toast_frame(cap.value);
                            }
                            break;
                        }
                    }
                    if (!merged_recent) {
                        if (toast_buf.size() < 3) {
                            toast_buf.push_back({ts, post_cap_s, make_toast_frame(cap.value)});
                        } else {
                            auto min_it = std::min_element(
                                toast_buf.begin(), toast_buf.end(),
                                [](const ToastCand& a, const ToastCand& b) { return a.score < b.score; });
                            if (min_it != toast_buf.end() && ts > min_it->score) {
                                min_it->score = ts;
                                min_it->t_s = post_cap_s;
                                min_it->frame = make_toast_frame(cap.value);
                            }
                        }
                    }
                }
            }
        }

        // 优先级 1：新图鉴/特殊渔获对话气泡（排除 DialogueKind::Choice 普通选项气泡）。
        if (fishing_core::is_non_choice_dialogue(ctx.dialogue, fv, *ctx.mapper)) {
            ensure_release();
            finalize_toasts();
            res.outcome = ReelOutcome::NewCatch;
            res.red_events = pulser.red_event_count();
            res.ended_near_red_tension = (last_red_tension_t > -1e8) && ((post_cap_s - last_red_tension_t) <= 1.2);
            res.dialogue_frame = std::move(cap.value);
            return res;
        }

        // 优先级 1.5：收线期间零 OCR 节流检测「好友互动总结」与「学会了/知道了」教学弹窗。
        if (post_elapsed >= 0.60 && (post_cap_s - last_popup_check_t) >= 1.0) {
            last_popup_check_t = post_cap_s;
            if (detect_friend_summary_popup(fv, *ctx.mapper).has_value() ||
                detail::has_center_guide_modal_cue(fv, *ctx.mapper)) {
                ensure_release();
                if (detail::dismiss_blocking_overlay_if_safe(ctx, fv)) {
                    idle_streak = 0;
                    pulser.reset();
                    line_lock.reset();
                    bg_model.reset();
                    ensure_hold();
                    continue;
                }
                last_popup_check_t = post_cap_s + 4.0;
                if (!pulser.should_be_released_for_capture()) {
                    ensure_hold();
                }
            }
        }

        // 优先级 2：起竿 0.80s 后连续 2 帧恢复空闲 HUD -> 退出收线循环。
        if (post_elapsed >= cfg.idle_confirm_min_s && fishing_core::is_idle_hud(ctx, fv)) {
            ++idle_streak;
            const double ts_idle = fishing_core::score_catch_toast_frame(fv, *ctx.mapper, &rp);
            check_toast_visual_pop_in(cap.value, ts_idle);
            if (idle_streak == 1) {
                first_idle_snap_crop = make_snap_crop(cap.value);
            } else if (idle_streak >= 2) {
                ensure_release();
                finalize_toasts();
                res.outcome = ReelOutcome::Caught;
                res.red_events = pulser.red_event_count();
                res.ended_near_red_tension =
                    (last_red_tension_t > -1e8) && ((post_cap_s - last_red_tension_t) <= 1.2);
                res.snap_check_crops.clear();
                res.snap_check_crops.reserve(3);
                if (!first_idle_snap_crop.empty()) res.snap_check_crops.push_back(std::move(first_idle_snap_crop));
                if (Image end_snap = make_snap_crop(cap.value); !end_snap.empty()) {
                    res.snap_check_crops.push_back(std::move(end_snap));
                }
                if (!last_pre_idle_snap_crop.empty()) {
                    res.snap_check_crops.push_back(std::move(last_pre_idle_snap_crop));
                }
                res.end_frame = std::move(cap.value);
                return res;
            }
        } else {
            idle_streak = 0;
            first_idle_snap_crop = Image{};
            if (post_elapsed >= std::max(0.35, cfg.idle_confirm_min_s - 0.35)) {
                last_pre_idle_snap_crop = make_snap_crop(cap.value);
            }
        }

        // 优先级 2.5：区分普通鱼黄色波动连点 vs 拉线鱼渔轮常按+红线放拉。
        const ReelButtonVisual btn_vis = inspect_reel_button_visual(fv, *ctx.mapper, calm_button_baseline);
        if (btn_vis.has_reel_spool) {
            line_pull_confirmed = true;
            ordinary_ripple_mode = false;
            if (!logged_pull_mode) {
                logged_pull_mode = true;
                detail::emit_info(ctx, "识别到拉线鱼状态（渔轮无黄色波动），启用持续拉线 + 红线延迟放拉控线");
            }
        } else if (!line_pull_confirmed && btn_vis.has_yellow_ripple) {
            ordinary_ripple_mode = true;
            last_yellow_ripple_t = post_cap_s;
            if (!logged_ordinary_mode && post_elapsed >= rp.ordinary_log_delay_s) {
                logged_ordinary_mode = true;
                detail::emit_info(ctx, "识别到普通鱼按钮黄色波动，切换高频连续点击收竿");
            }
        } else if (ordinary_ripple_mode && (post_cap_s - last_yellow_ripple_t) > rp.ordinary_ripple_lost_s) {
            ordinary_ripple_mode = false;
        }

        if (ordinary_ripple_mode) {
            if (idle_streak > 0 || saw_toast_visual_pop_in) {
                ensure_release();
                ctx.clock->sleep_s(rp.ordinary_idle_sleep_s);
                continue;
            }
            pulser.reset();
            line_lock.reset();
            bg_model.reset();
            ensure_release();
            if (ctx.touch->down(0, cast_pt.x, cast_pt.y)) holding = true;
            ctx.clock->sleep_s(rp.ordinary_tap_down_s);
            ensure_release();
            ++res.pulse_taps;
            ctx.clock->sleep_s(rp.ordinary_tap_gap_s);
            continue;
        }

        // 优先级 3：起竿保护期与红线控线。
        if (cfg.gentle_redline && post_elapsed < eff_initial_lift_hold_s) {
            if (post_elapsed >= 0.50) {
                (void)bg_model.observe_safe(post_cap_s, fv);
            }
            if (post_elapsed >= rp.bg_red_sample_min_s && post_elapsed <= std::min(0.95, eff_initial_lift_hold_s - 0.10) &&
                bg_ignore_segments.size() < 6 && (post_cap_s - last_bg_red_sample_t) >= rp.bg_red_sample_gap_s) {
                last_bg_red_sample_t = post_cap_s;
                const auto& illum = illum_cache.get(fv, post_cap_s);
                if (auto bg_hit = RedLineDetector::detect(fv, *ctx.mapper, illum, nullptr, nullptr); bg_hit.has_value()) {
                    bool already_ignored = false;
                    for (const auto& old_seg : bg_ignore_segments) {
                        if (red_lines_compatible(bg_hit->segment, old_seg, 18.0, 28.0)) {
                            already_ignored = true;
                            break;
                        }
                    }
                    if (!already_ignored) {
                        bool confirmed_pending = false;
                        for (const auto& pend : bg_pending_segments) {
                            if (red_lines_compatible(bg_hit->segment, pend, 18.0, 28.0)) {
                                confirmed_pending = true;
                                break;
                            }
                        }
                        if (confirmed_pending) {
                            bg_ignore_segments.push_back(bg_hit->segment);
                        } else if (bg_pending_segments.size() < 6) {
                            bg_pending_segments.push_back(bg_hit->segment);
                        }
                    }
                }
            }
            ensure_hold();
        } else if (cfg.gentle_redline && post_elapsed >= eff_initial_lift_hold_s) {
            if (idle_streak > 0) {
                const double interval = base_frame_interval_s(ActivityPhase::Reel);
                if (interval > 0.0) ctx.clock->sleep_s(interval);
                continue;
            }
            const auto& illum = illum_cache.get(fv, post_cap_s);
            const auto pre_lock = line_lock.region();
            auto red_hit = RedLineDetector::detect(fv, *ctx.mapper, illum, &line_lock, &bg_model);
            if (red_hit.has_value() && !bg_ignore_segments.empty()) {
                for (const auto& bg_seg : bg_ignore_segments) {
                    if (red_lines_compatible(red_hit->segment, bg_seg, 18.0, 28.0)) {
                        red_hit.reset();
                        line_lock.reset();
                        break;
                    }
                }
            }
            const bool was_in_red_mode = pulser.in_red_mode();
            const PulseAction act = pulser.update(red_hit.has_value(), post_cap_s);
            if (red_hit.has_value() || pulser.in_red_mode()) {
                last_red_tension_t = post_cap_s;
            }
            if (!red_hit.has_value() && !was_in_red_mode && !pulser.in_red_mode()) {
                (void)bg_model.observe_safe(post_cap_s, fv);
            }
            const bool emit_event = (act == PulseAction::PulseTapNow) ||
                                    (red_hit.has_value() && !pre_lock.has_value() && line_lock.region().has_value());
            if (emit_event || (post_cap_s - last_reel_metric_t) >= 2.0) {
                last_reel_metric_t = post_cap_s;
                const double fps = base_fps(ActivityPhase::Reel);
                const int active_px = pre_lock.has_value() ? pre_lock->area() : full_red_roi_px;
                fishing_core::emit_reel_metric(ctx, line_lock.region().has_value(), active_px, red_hit.has_value(), fps);
            }
            if (act == PulseAction::HoldContinuous) {
                ensure_hold();
            } else if (act == PulseAction::ReleaseAndWait) {
                ensure_release();
                if (pulser.in_red_mode() && pulser.clear_streak() == 0) {
                    const double remain_s = pulser.next_tap_at() - ctx.clock->now_s();
                    if (remain_s > 0.0) {
                        const double wait_s = std::clamp(
                            remain_s - cap_cost_s, 0.005, base_frame_interval_s(ActivityPhase::Reel));
                        ctx.clock->sleep_s(wait_s);
                        continue;
                    }
                }
            } else if (act == PulseAction::PulseTapNow) {
                const double steady_pull_s = pulser.pulse_duration_s();
                ensure_hold();
                ctx.clock->sleep_s(steady_pull_s);
                ensure_release();
                const double finish_t = ctx.clock->now_s();
                pulser.mark_pulse_finished(finish_t);
                ++res.pulse_taps;
                const double pre_release_wait_s = std::max(0.0, pulser.release_duration_s() - cap_cost_s);
                if (pre_release_wait_s > 0.0) ctx.clock->sleep_s(pre_release_wait_s);
                continue;
            }
        } else {
            ensure_hold();
        }

        const double interval = base_frame_interval_s(ActivityPhase::Reel);
        if (interval > 0.0) ctx.clock->sleep_s(interval);
    }
}

} // namespace petit
