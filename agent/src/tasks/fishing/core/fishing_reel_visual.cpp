#include "fishing_core.hpp"
#include "petit/hud_icon_tiny_classifier.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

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
    // 优先使用 25 类极轻量 HUD 分类器（<0.31ms，零堆分配）直接识别长线渔轮 vs 普通鱼黄环：
    // - 对齐实机校准（a1cd57c2）：长线轮盘在按压变暗/旋转/亮海浪底置信度常落 0.62..0.79，
    //   单帧 >=0.62 且领先黄环 >=0.18 直接锁拉线；中等置信 0.48..0.62 且领先 >=0.15 标为 soft_reel_spool（连 2 帧锁拉线）；
    // - 当模型明确判出持竿常态/轮盘迹象时直接否决旧像素黄波误判，避免海面夕阳/暖反光误锁普通鱼连点。
    if (fv.width() >= 640 && fv.height() >= 360) {
        if (const auto cast_pred = HudIconTinyClassifier::classify_slot(fv, mapper, HudIconSlot::CastButton);
            cast_pred.has_value()) {
            out.ml_wheel_prob = cast_pred->prob(HudIconClass::RodReelWheel);
            out.ml_yellow_prob = cast_pred->prob(HudIconClass::RodBiteYellow);
            const float wheel_margin = out.ml_wheel_prob - out.ml_yellow_prob;
            if (cast_pred->is(HudIconClass::RodReelWheel, 0.62f) && wheel_margin >= 0.18f) {
                out.has_reel_spool = true;
                out.has_yellow_ripple = false;
                out.white_ratio = 0.08;
                out.spool_core_fill = 0.50;
                return out;
            }
            if (cast_pred->is(HudIconClass::RodReelWheel, 0.42f) && wheel_margin >= 0.14f) {
                out.soft_reel_spool = true;
                out.ml_veto_yellow_ripple = true;
            }
            if (cast_pred->is(HudIconClass::RodBiteYellow, 0.80f) && out.ml_wheel_prob < 0.18f) {
                out.has_reel_spool = false;
                out.has_yellow_ripple = true;
                out.bright_yellow_ratio = 0.08;
                return out;
            }
            if (cast_pred->is(HudIconClass::RodCastNormal, 0.75f) || out.ml_wheel_prob >= 0.45f) {
                out.ml_veto_yellow_ripple = true;
            }
        }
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
    // 渔轮白像素仅采 cast_button 内圈（r <= 70*s），屏蔽按钮外白色海浪泡沫拽偏中位数中心导致漏检。
    const Point cast_pt = mapper.point("cast_button");
    const double spool_inner_r2 = (70.0 * s) * (70.0 * s);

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
                const double ddx = static_cast<double>(x - cast_pt.x);
                const double ddy = static_cast<double>(y - cast_pt.y);
                if (ddx * ddx + ddy * ddy <= spool_inner_r2) {
                    wx.push_back(x);
                    wy.push_back(y);
                }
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
        !out.has_reel_spool && !out.ml_veto_yellow_ripple &&
        (out.bright_yellow_ratio >= 0.025) && (yellow_quads >= 3);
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
    if (is_radiant_catch_text(texts)) return true;
    for (const auto& t : texts) {
        if (t.find("钓到") != std::string::npos || t.find("钓上") != std::string::npos ||
            t.find("捕获") != std::string::npos || t.find("新图鉴") != std::string::npos ||
            t.find("图鉴") != std::string::npos || t.find("新纪录") != std::string::npos ||
            t.find("新记录") != std::string::npos || t.find("焕彩") != std::string::npos ||
            t.find("少见的") != std::string::npos || t.find("难得一见") != std::string::npos ||
            t.find("第一次") != std::string::npos) {
            return true;
        }
    }
    return false;
}

} // namespace fishing_core

} // namespace petit
