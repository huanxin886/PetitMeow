#include "petit/tasks.hpp"
#include "../../task_internal.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <numbers>
#include <vector>

#include "petit/common/vision/color.hpp"
#include "petit/common/vision/connected_components.hpp"
#include "petit/hud_icon_tiny_classifier.hpp"
#include "petit/png_loader.hpp"
#include "petit/services/tool_service.hpp"

namespace petit {

Result<bool> TemplateHudProbe::load_from_resolver(const ResourceResolver& resolver) {
    const auto path = resolver.resolve_image("fishing/rod_action_icon.png");
    if (!path.has_value()) return Result<bool>::success(false);
    auto img = load_png_file(*path);
    if (!img.ok()) return Result<bool>::failure("加载 rod_action_icon.png 失败: " + img.error);
    set_rod_action_template(img.value);
    rod_tpl_scale_ = resolver.resolve_image_scale_factor("fishing/rod_action_icon.png");
    return Result<bool>::success(true);
}

void TemplateHudProbe::set_rod_action_template(const Image& img) {
    rod_gray_ = to_gray8(img.view());
    rod_tpl_scale_ = 1.0;
}

double TemplateHudProbe::rod_match_score(const ImageView& frame, const CoordMapper& mapper) const {
    return services::ToolService::match_rod_template_score(frame, rod_gray_.view(), rod_tpl_scale_, mapper);
}

namespace {

int hud_luma_at(const ImageView& frame, int x, int y) {
    const int cx = std::clamp(x, 0, frame.width() - 1);
    const int cy = std::clamp(y, 0, frame.height() - 1);
    const auto* p = frame.ptr(cx, cy);
    return static_cast<int>(common::luma_rec601(p[0], p[1], p[2]) + 1e-9);
}

int hud_sat_at(const ImageView& frame, int x, int y) {
    const int cx = std::clamp(x, 0, frame.width() - 1);
    const int cy = std::clamp(y, 0, frame.height() - 1);
    const auto* p = frame.ptr(cx, cy);
    return std::max({p[0], p[1], p[2]}) - std::min({p[0], p[1], p[2]});
}

// 移动端抛竿主按钮（cast_button）几何兜底：识别「斜向 / 分节弯竿 + 顶部宽幅细鱼线 + 右下角空缺」轮廓，
// 免疫钓竿皮肤/配色差异、暗绿水面/树荫背景及轻微偏移，同时严格排斥斧头（\ 方向+2连通域）与空手/弹窗。
bool has_mobile_rod_cast_glyph(const ImageView& frame, const CoordMapper& mapper) {
    const double scale = mapper.scale();
    const Point center = mapper.point("cast_button");
    const int radius = std::max(24, static_cast<int>(std::lround(58.0 * scale)));
    const Rect roi = Rect{center.x - radius, center.y - radius, 2 * radius + 1, 2 * radius + 1}
                         .clamped(frame.width(), frame.height());
    if (roi.w < 32 || roi.h < 32) return false;

    constexpr int n = 64;
    const Image small = resize(frame.subview(roi), n, n, InterpMode::Area);
    if (small.empty()) return false;

    std::array<int, n * n> lumas{};
    Image mask(n, n, PixelFormat::Gray8);
    for (int y = 0; y < n; ++y) {
        for (int x = 0; x < n; ++x) {
            const auto* p = small.ptr(x, y);
            const int luma = static_cast<int>(common::luma_rec601(p[0], p[1], p[2]) + 1e-9);
            lumas[static_cast<std::size_t>(y * n + x)] = luma;
            if (y >= 2 && y < n - 2 && x >= 2 && x < n - 2) {
                const int peak = std::max({p[0], p[1], p[2]});
                const int low = std::min({p[0], p[1], p[2]});
                if (low >= 155 && peak - low <= 55) {
                    mask.row(y)[x] = 255;
                }
            }
        }
    }
    std::nth_element(lumas.begin(), lumas.begin() + lumas.size() / 2, lumas.end());
    if (lumas[lumas.size() / 2] > 165) {
        return false;
    }

    Image fmask(n, n, PixelFormat::Gray8);
    int comp_count = 0;
    int total = 0;
    int bx0 = n, by0 = n, bx1 = 0, by1 = 0;
    std::vector<std::int32_t> labels;
    const auto comps = common::find_connected_components(
        common::GrayView{mask.data(), n, n, mask.stride()}, common::Connectivity::Four, &labels);
    std::vector<std::uint8_t> keep(comps.size() + 1u, 0);
    for (std::size_t idx = 0; idx < comps.size(); ++idx) {
        const auto& c = comps[idx];
        if (c.area < 4) continue;
        keep[idx + 1u] = 1;
        ++comp_count;
        total += c.area;
        bx0 = std::min(bx0, c.x);
        by0 = std::min(by0, c.y);
        bx1 = std::max(bx1, c.x + c.w);
        by1 = std::max(by1, c.y + c.h);
    }
    if (comp_count > 0 && static_cast<int>(labels.size()) == n * n) {
        for (int y = by0; y < by1; ++y) {
            std::uint8_t* dst = fmask.row(y);
            const std::int32_t* lrow = labels.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(n);
            for (int x = bx0; x < bx1; ++x) {
                const std::int32_t lb = lrow[x];
                if (lb > 0 && static_cast<std::size_t>(lb) < keep.size() && keep[static_cast<std::size_t>(lb)] != 0) {
                    dst[x] = 1;
                }
            }
        }
    }
    if (comp_count < 3 || total < 100 || total > 680) return false;

    const int bw = bx1 - bx0;
    const int bh = by1 - by0;
    if (bw < 22 || bh < 22 || bw > 58 || bh > 58) return false;
    const double aspect = static_cast<double>(bw) / static_cast<double>(bh);
    const double fill = static_cast<double>(total) / static_cast<double>(bw * bh);
    if (aspect < 0.65 || aspect > 1.45 || fill < 0.07 || fill > 0.30) return false;

    const int my = by0 + bh / 2;
    const int mx = bx0 + bw / 2;
    const int top_end = by0 + std::max(1, static_cast<int>(std::lround(bh * 0.42)));
    int q_tl = 0, q_tr = 0, q_bl = 0, q_br = 0;
    int top_cnt = 0, top_min_x = n, top_max_x = -1;
    double sx = 0.0, sy = 0.0;
    for (int y = by0; y < by1; ++y) {
        const auto* row = fmask.row(y);
        for (int x = bx0; x < bx1; ++x) {
            if (!row[x]) continue;
            sx += static_cast<double>(x - bx0);
            sy += static_cast<double>(y - by0);
            if (y < my) {
                if (x < mx) ++q_tl;
                else ++q_tr;
            } else {
                if (x < mx) ++q_bl;
                else ++q_br;
            }
            if (y < top_end) {
                ++top_cnt;
                top_min_x = std::min(top_min_x, x);
                top_max_x = std::max(top_max_x, x);
            }
        }
    }
    if (q_tl < total * 0.08 || q_tr < total * 0.10 || q_bl < total * 0.25 || q_br > total * 0.12) {
        return false;
    }
    if (top_cnt == 0 || top_max_x < top_min_x) return false;
    const double top_span = static_cast<double>(top_max_x - top_min_x + 1) / static_cast<double>(bw);
    const double top_fill = static_cast<double>(top_cnt) / static_cast<double>(std::max(1, (top_end - by0) * bw));
    if (top_span < 0.70 || top_fill > 0.32) return false;

    const double mean_x = sx / static_cast<double>(total);
    const double mean_y = sy / static_cast<double>(total);
    double vx = 0.0, vy = 0.0, cov = 0.0;
    for (int y = by0; y < by1; ++y) {
        const auto* row = fmask.row(y);
        for (int x = bx0; x < bx1; ++x) {
            if (!row[x]) continue;
            const double dx = static_cast<double>(x - bx0) - mean_x;
            const double dy = static_cast<double>(y - by0) - mean_y;
            vx += dx * dx;
            vy += dy * dy;
            cov += dx * dy;
        }
    }
    const double denom = std::sqrt(vx * vy);
    if (denom <= 1e-6) return false;
    const double corr = cov / denom;
    return corr <= -0.20;
}

bool has_mobile_rod_hud_fallback(const ImageView& frame, const CoordMapper& mapper) {
    if (frame.empty() || (frame.channels() != 3 && frame.channels() != 4) ||
        frame.width() < 320 || frame.height() < 240) {
        return false;
    }
    return TemplateHudProbe::has_tool_wheel_cream_badge(frame, mapper) &&
           has_mobile_rod_cast_glyph(frame, mapper);
}

bool is_hud_corner_bag_warm_bgr(int b, int g, int r) noexcept {
    return r > 165 && g > 115 && b < 120;
}

bool is_hud_corner_phone_warm_bgr(int b, int g, int r) noexcept {
    return r > 175 && g > 145 && b < 155;
}

double hud_corner_pixel_ratio(const ImageView& frame_bgr,
                              const Rect& roi,
                              bool (*pred)(int, int, int)) noexcept {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return 0.0;
    const Rect r = roi.clamped(frame_bgr.width(), frame_bgr.height());
    if (r.empty()) return 0.0;
    const int ch = frame_bgr.channels();
    int hits = 0;
    int total = 0;
    for (int y = r.y; y < r.bottom(); ++y) {
        const std::uint8_t* row = frame_bgr.row(y);
        for (int x = r.x; x < r.right(); ++x) {
            const std::uint8_t* px = row + static_cast<std::size_t>(x) * static_cast<std::size_t>(ch);
            if (pred(px[0], px[1], px[2])) ++hits;
            ++total;
        }
    }
    return (total > 0) ? (static_cast<double>(hits) / static_cast<double>(total)) : 0.0;
}

// 主世界顶角双图标（左上手机 + 右上背包）视觉判据：用于解耦 is_idle_hud 与 is_rod_equipped，
// 使主世界 HUD 可见但未装备钓竿（或钓竿被半透明遮罩遮挡）时 is_idle_hud && !is_rod_equipped 可为真。
// 统一使用 TopLeft / TopRight 锚点适配 16:9、16:10、20:9、21:9 等全分辨率比例。
bool has_main_world_corner_hud_visual(const ImageView& frame_bgr, const CoordMapper& mapper) noexcept {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return false;
    // 优先由 25 类统一 HUD 模型确认左上手机 + 右上背包（抗过白雪地、FPS/延迟字样、键位 X 与红点遮挡）；
    // 若右上角明确命中关闭 X，直接否决，防止弹窗/子页右上角穿透暖色像素回退误判为主世界顶角。
    if (frame_bgr.width() >= 320 && frame_bgr.height() >= 240) {
        const auto phone_pred = HudIconTinyClassifier::classify_slot(frame_bgr, mapper, HudIconSlot::TopPhone);
        const auto bag_pred = HudIconTinyClassifier::classify_slot(frame_bgr, mapper, HudIconSlot::TopBackpack);
        if (bag_pred.has_value() && bag_pred->is(HudIconClass::UiCloseBtn, 0.78f)) {
            return false;
        }
        if (phone_pred.has_value() && bag_pred.has_value() &&
            phone_pred->is(HudIconClass::TopPhone, 0.72f) &&
            bag_pred->is(HudIconClass::TopBackpack, 0.72f)) {
            return true;
        }
    }
    const Rect phone_roi = mapper.map_roi({Anchor::TopLeft, 42.0, 18.0, 44.0, 58.0});
    const Rect bag_roi = mapper.map_roi({Anchor::TopRight, -94.0, 22.0, 60.0, 54.0});
    const double phone_warm = hud_corner_pixel_ratio(frame_bgr, phone_roi, &is_hud_corner_phone_warm_bgr);
    const double bag_warm = hud_corner_pixel_ratio(frame_bgr, bag_roi, &is_hud_corner_bag_warm_bgr);
    return phone_warm >= 0.07 && bag_warm >= 0.16;
}

bool is_top_right_close_btn(const ImageView& frame_bgr, const CoordMapper& mapper) noexcept {
    if (frame_bgr.empty() || frame_bgr.channels() < 3 ||
        frame_bgr.width() < 320 || frame_bgr.height() < 240) {
        return false;
    }
    const auto bag_pred = HudIconTinyClassifier::classify_slot(frame_bgr, mapper, HudIconSlot::TopBackpack);
    return bag_pred.has_value() && bag_pred->is(HudIconClass::UiCloseBtn, 0.78f);
}

bool is_jump_button_empty(const ImageView& frame_bgr, const CoordMapper& mapper) noexcept {
    if (frame_bgr.empty() || frame_bgr.channels() < 3 ||
        frame_bgr.width() < 320 || frame_bgr.height() < 240) {
        return false;
    }
    const auto jump_pred = HudIconTinyClassifier::classify_slot(frame_bgr, mapper, HudIconSlot::JumpButton);
    return jump_pred.has_value() && jump_pred->is(HudIconClass::BgEmpty, 0.65f);
}

// 物理圆环 + 多槽位交叉确认「已抛竿待咬态」：
// 实机在浅色石台与木桩边界下 tool_wheel 的 BgEmpty 置信度会被背景纹理压低至 ~0.33（甚至反转成杂类），
// 但已抛竿等咬时主按钮仍显示白弯竿、无工具轮米白圆环且冲刺/跳跃辅助键均已隐藏。
// 通过传入懒求值回调共享 cream_badge / TopBackpack close 缓存，避免同帧重复扫描或推理。
template <typename HasCreamFn, typename HasCloseFn>
bool is_confirmed_active_cast_waiting(const ImageView& frame,
                                      const CoordMapper& mapper,
                                      const HudFishingSnapshot& snap,
                                      HasCreamFn&& has_cream,
                                      HasCloseFn&& has_close) noexcept {
    if (!snap.valid ||
        !snap.cast.is(HudIconClass::RodCastNormal, 0.75f) ||
        !snap.sprint.is(HudIconClass::BgEmpty, 0.65f)) {
        return false;
    }
    if (has_cream()) {
        return false;
    }
    if (has_close()) {
        return false;
    }
    if (snap.wheel.is(HudIconClass::BgEmpty, 0.65f)) {
        return true;
    }
    if (snap.wheel.is(HudIconClass::WheelRodBadge, 0.75f)) {
        return false;
    }
    return is_jump_button_empty(frame, mapper);
}

template <typename HasCreamFn, typename HasCloseFn>
bool is_positive_active_fishing_hud_from_snap(const ImageView& frame,
                                              const CoordMapper& mapper,
                                              const HudFishingSnapshot& snap,
                                              HasCreamFn&& has_cream,
                                              HasCloseFn&& has_close) noexcept {
    if (snap.is_active_bite_or_reel(0.65f)) {
        return true;
    }
    return is_confirmed_active_cast_waiting(frame, mapper, snap, has_cream, has_close);
}

} // namespace

bool TemplateHudProbe::is_tool_wheel_cream_rim_uniform(const std::array<int, 16>& rim_luma,
                                                       const std::array<int, 16>& rim_sat) noexcept {
    std::array<int, 16> sorted_luma = rim_luma;
    std::ranges::sort(sorted_luma);
    if (sorted_luma[8] < 190) {
        return false;
    }
    // 真实 UI 工具轮圆钮呈旋转对称纯米白圆环（即使上方角标遮挡 1~2 射线仍有 >=13/16 射线高亮低饱和）；
    // 自然界石边/草地仅单侧亮或饱和偏高（命中通常 1~6/16），用 >=12/16 均匀圆环不变量彻底排斥误判。
    int cream_rays = 0;
    for (std::size_t i = 0; i < 16; ++i) {
        if (rim_luma[i] >= 188 && rim_sat[i] <= 50) {
            ++cream_rays;
        }
    }
    return cream_rays >= 12;
}

bool TemplateHudProbe::has_tool_wheel_cream_badge(const ImageView& frame, const CoordMapper& mapper) {
    if (frame.empty() || frame.channels() < 3) {
        return false;
    }
    const double scale = mapper.scale();
    // 使用 bottom_anchored_point 统一适配 16:10 / 4:3 等非 16:9 竖向缩放（16:9 及超宽屏保持原值）；
    // 非 16:9 下同步补查原始 point("tool_wheel")，防止不同机型/比例锚点微小漂移导致漏检。
    const Point base = mapper.bottom_anchored_point("tool_wheel");
    const Point raw_pt = mapper.point("tool_wheel");
    const double r_in = 18.0 * scale;
    const double r_out = 54.0 * scale;
    constexpr int kRays = 16;
    const int dy_step = static_cast<int>(std::lround(16.0 * scale));
    std::array<Point, 4> candidates{
        Point{base.x, base.y},
        Point{base.x, base.y + dy_step},
        Point{base.x, base.y - dy_step},
        raw_pt,
    };
    const std::size_t cand_count =
        (std::abs(raw_pt.y - base.y) >= 4 || std::abs(raw_pt.x - base.x) >= 4) ? 4u : 3u;
    for (std::size_t ci = 0; ci < cand_count; ++ci) {
        const Point wheel = candidates[ci];
        if (wheel.x < static_cast<int>(r_out) || wheel.x >= frame.width() - static_cast<int>(r_out) ||
            wheel.y < static_cast<int>(r_out) || wheel.y >= frame.height() - static_cast<int>(r_out)) {
            continue;
        }
        std::array<int, kRays> win_vals{};
        std::array<int, kRays> wout_vals{};
        std::array<int, kRays> wsat_vals{};
        for (int i = 0; i < kRays; ++i) {
            const double ang = 2.0 * std::numbers::pi * static_cast<double>(i) / static_cast<double>(kRays);
            const double cx = std::cos(ang);
            const double cy = std::sin(ang);
            const int ix = wheel.x + static_cast<int>(std::lround(cx * r_in));
            const int iy = wheel.y + static_cast<int>(std::lround(cy * r_in));
            const int ox = wheel.x + static_cast<int>(std::lround(cx * r_out));
            const int oy = wheel.y + static_cast<int>(std::lround(cy * r_out));
            win_vals[static_cast<std::size_t>(i)] = hud_luma_at(frame, ix, iy);
            wsat_vals[static_cast<std::size_t>(i)] = hud_sat_at(frame, ix, iy);
            wout_vals[static_cast<std::size_t>(i)] = hud_luma_at(frame, ox, oy);
        }
        std::ranges::sort(win_vals);
        std::ranges::sort(wout_vals);
        std::ranges::sort(wsat_vals);
        const int win_med = win_vals[kRays / 2];
        const int wout_med = wout_vals[kRays / 2];
        const int wsat_med = wsat_vals[kRays / 2];
        // 中亮水面/雪地/亮沙滩背景亮度 > 150 时，圆钮外侧对比差可能小于 +25（填平原 151..190 空窗）：
        // 改由更严格的 14/16 低饱和奶油圆环均匀度 + 内部深色工具笔画与锐利梯度共同判定，严防纯白雪地误判。
        const bool bright_bg_candidate = (wout_med > 150 && win_med >= 198 && wsat_med <= 44);
        const bool contrast_candidate = (win_med >= 175 && win_med >= wout_med + 25 && wsat_med <= 55);
        if (!contrast_candidate && !bright_bg_candidate) {
            continue;
        }

        // 防止庭院米白波点地砖及自然界浅黄石边误判为空闲态 tool_wheel 圆钮：
        // 真实 tool_wheel 内部必有深色工具图标笔画，且外缘米白圆环（r=30）16 射线呈均匀高亮低饱和圆环。
        const double r_rim = 30.0 * scale;
        std::array<int, kRays> rim_vals{};
        std::array<int, kRays> rim_sats{};
        for (int i = 0; i < kRays; ++i) {
            const double ang = 2.0 * std::numbers::pi * static_cast<double>(i) / static_cast<double>(kRays);
            const int rx = wheel.x + static_cast<int>(std::lround(std::cos(ang) * r_rim));
            const int ry = wheel.y + static_cast<int>(std::lround(std::sin(ang) * r_rim));
            rim_vals[static_cast<std::size_t>(i)] = hud_luma_at(frame, rx, ry);
            rim_sats[static_cast<std::size_t>(i)] = hud_sat_at(frame, rx, ry);
        }
        if (!TemplateHudProbe::is_tool_wheel_cream_rim_uniform(rim_vals, rim_sats)) {
            continue;
        }
        if (!contrast_candidate) {
            std::array<int, kRays> sorted_rim = rim_vals;
            std::ranges::sort(sorted_rim);
            int strict_cream_rays = 0;
            for (int i = 0; i < kRays; ++i) {
                if (rim_vals[static_cast<std::size_t>(i)] >= 198 &&
                    rim_sats[static_cast<std::size_t>(i)] <= 42) {
                    ++strict_cream_rays;
                }
            }
            // 亮背景分支要求圆环更致密均匀（>=14/16 且亮度跨度紧凑），排斥雪地亮暗杂纹。
            if (strict_cream_rays < 14 || (sorted_rim[14] - sorted_rim[1]) > 38) {
                continue;
            }
        }

        const int core_rad = std::max(6, static_cast<int>(std::lround(18.0 * scale)));
        const int core_step = std::max(1, static_cast<int>(std::lround(2.0 * scale)));
        const int dark_drop = contrast_candidate ? 40 : 45;
        const int dark_ceil = contrast_candidate ? 175 : 170;
        int core_total = 0;
        int core_dark = 0;
        int core_edges = 0;
        for (int py = -core_rad; py <= core_rad; py += core_step) {
            for (int px = -core_rad; px <= core_rad; px += core_step) {
                if (px * px + py * py > core_rad * core_rad) continue;
                const int lv = hud_luma_at(frame, wheel.x + px, wheel.y + py);
                ++core_total;
                if (lv <= win_med - dark_drop && lv <= dark_ceil) {
                    ++core_dark;
                }
                if (!contrast_candidate) {
                    const int lv_r = hud_luma_at(frame, wheel.x + px + core_step, wheel.y + py);
                    const int lv_d = hud_luma_at(frame, wheel.x + px, wheel.y + py + core_step);
                    if (std::abs(lv - lv_r) >= 35 || std::abs(lv - lv_d) >= 35) {
                        ++core_edges;
                    }
                }
            }
        }
        if (core_total <= 0) {
            continue;
        }
        if (contrast_candidate) {
            if (core_dark * 10 >= core_total) {
                return true;
            }
        } else {
            // 亮背景分支：深色图标笔画占比在 [10%, 65%] 且存在明显笔画边界梯度（>=6%），排斥纯白雪地或渐变阴影。
            if (core_dark * 10 >= core_total && core_dark * 100 <= core_total * 65 &&
                core_edges * 100 >= core_total * 6) {
                return true;
            }
        }
    }
    return false;
}

bool TemplateHudProbe::is_positive_active_fishing_hud(const ImageView& frame,
                                                      const CoordMapper& mapper) noexcept {
    const HudFishingSnapshot snap = HudIconTinyClassifier::probe_fishing_hud(frame, mapper);
    bool cream_checked = false;
    bool cream_badge = false;
    auto has_cream = [&]() noexcept -> bool {
        if (!cream_checked) {
            cream_badge = TemplateHudProbe::has_tool_wheel_cream_badge(frame, mapper);
            cream_checked = true;
        }
        return cream_badge;
    };
    bool close_checked = false;
    bool close_btn = false;
    auto has_close = [&]() noexcept -> bool {
        if (!close_checked) {
            close_btn = is_top_right_close_btn(frame, mapper);
            close_checked = true;
        }
        return close_btn;
    };
    return is_positive_active_fishing_hud_from_snap(frame, mapper, snap, has_cream, has_close);
}

bool TemplateHudProbe::is_active_fishing_hud_signature(const ImageView& frame,
                                                       const CoordMapper& mapper) noexcept {
    // 统一 25 类极轻量模型联合判定（cast + tool_wheel + sprint，<0.45ms）：
    // - 咬钩粗黄环 / 长线收线轮盘 / 物理+多槽位交叉确认的抛竿待咬态优先正向确认；
    // - 必须在 is_idle_world_hud 之前检查，防止木桩背景把 tool_wheel 误分类成 ShovelBtn 等抢先否决；
    // - 末尾保留顶角双图标+无工具轮兼容兜底以支持遮挡守卫与合成单测。
    const HudFishingSnapshot snap = HudIconTinyClassifier::probe_fishing_hud(frame, mapper);
    bool cream_checked = false;
    bool cream_badge = false;
    auto has_cream = [&]() noexcept -> bool {
        if (!cream_checked) {
            cream_badge = TemplateHudProbe::has_tool_wheel_cream_badge(frame, mapper);
            cream_checked = true;
        }
        return cream_badge;
    };
    bool close_checked = false;
    bool close_btn = false;
    auto has_close = [&]() noexcept -> bool {
        if (!close_checked) {
            close_btn = is_top_right_close_btn(frame, mapper);
            close_checked = true;
        }
        return close_btn;
    };
    if (is_positive_active_fishing_hud_from_snap(frame, mapper, snap, has_cream, has_close)) {
        return true;
    }
    if (snap.is_idle_world_hud(0.78f)) {
        return false;
    }
    if (snap.is_active_cast_waiting(0.75f) && has_main_world_corner_hud_visual(frame, mapper)) {
        return true;
    }
    return has_main_world_corner_hud_visual(frame, mapper) && !has_cream();
}

bool TemplateHudProbe::is_idle_hud(const ImageView& frame, const CoordMapper& mapper) {
    const HudFishingSnapshot snap = HudIconTinyClassifier::probe_fishing_hud(frame, mapper);
    if (snap.is_active_bite_or_reel(0.65f)) {
        return false;
    }
    bool cream_checked = false;
    bool cream_badge = false;
    auto has_cream = [&]() noexcept -> bool {
        if (!cream_checked) {
            cream_badge = TemplateHudProbe::has_tool_wheel_cream_badge(frame, mapper);
            cream_checked = true;
        }
        return cream_badge;
    };
    bool close_checked = false;
    bool close_btn = false;
    auto has_close = [&]() noexcept -> bool {
        if (!close_checked) {
            close_btn = is_top_right_close_btn(frame, mapper);
            close_checked = true;
        }
        return close_btn;
    };
    // 右上角明确命中关闭 X 弹窗时直接判定非空闲主世界，绝不跳过负门坠落至 rod_match_score。
    if (has_close()) {
        return false;
    }
    if (is_confirmed_active_cast_waiting(frame, mapper, snap, has_cream, has_close)) {
        return false;
    }
    if (snap.is_active_cast_waiting(0.75f) && has_main_world_corner_hud_visual(frame, mapper)) {
        return false;
    }
    // 若常驻 HUD 模型观测到工具轮与冲刺键均已隐藏且无工具轮米白圆环，
    // 说明正处于抛竿挥杆/浮漂在水的活跃垂钓态（哪怕顶角被通知遮挡），
    // 严禁坠落到仅认弯竿图标的 rod_match_score 误判为空闲态。
    if (snap.valid &&
        snap.wheel.is(HudIconClass::BgEmpty, 0.55f) &&
        snap.sprint.is(HudIconClass::BgEmpty, 0.55f) &&
        !has_cream()) {
        return false;
    }
    // 当冲刺与跳跃辅助键均已隐藏且无工具轮米白圆环时，绝不允许仅靠 tool_wheel 槽位单点误判杂类放行空闲。
    const bool aux_buttons_hidden =
        snap.valid &&
        snap.sprint.is(HudIconClass::BgEmpty, 0.65f) &&
        !has_cream() &&
        is_jump_button_empty(frame, mapper);
    if (!aux_buttons_hidden && snap.is_idle_rod_equipped(0.75f)) {
        return true;
    }
    if (!aux_buttons_hidden &&
        snap.is_idle_world_hud(0.78f) && has_main_world_corner_hud_visual(frame, mapper)) {
        return true;
    }
    if (!aux_buttons_hidden && !rod_gray_.empty() && rod_match_score(frame, mapper) >= kRodCcThreshold) {
        return true;
    }
    if (has_mobile_rod_hud_fallback(frame, mapper)) {
        return true;
    }
    if (has_main_world_corner_hud_visual(frame, mapper)) {
        return has_cream();
    }
    return false;
}

bool TemplateHudProbe::is_rod_equipped(const ImageView& frame, const CoordMapper& mapper) {
    // 契约说明：is_rod_equipped 判定的是「空闲持竿态」（活跃抛竿/咬钩/收线态由 is_positive_active_fishing_hud 接管并返回 false）。
    const HudFishingSnapshot snap = HudIconTinyClassifier::probe_fishing_hud(frame, mapper);
    if (snap.is_active_bite_or_reel(0.65f) || snap.is_active_cast_waiting(0.75f)) {
        return false;
    }
    bool cream_checked = false;
    bool cream_badge = false;
    auto has_cream = [&]() noexcept -> bool {
        if (!cream_checked) {
            cream_badge = TemplateHudProbe::has_tool_wheel_cream_badge(frame, mapper);
            cream_checked = true;
        }
        return cream_badge;
    };
    bool close_checked = false;
    bool close_btn = false;
    auto has_close = [&]() noexcept -> bool {
        if (!close_checked) {
            close_btn = is_top_right_close_btn(frame, mapper);
            close_checked = true;
        }
        return close_btn;
    };
    if (has_close()) {
        return false;
    }
    if (is_confirmed_active_cast_waiting(frame, mapper, snap, has_cream, has_close)) {
        return false;
    }
    if (snap.valid &&
        snap.wheel.is(HudIconClass::BgEmpty, 0.55f) &&
        snap.sprint.is(HudIconClass::BgEmpty, 0.55f) &&
        !has_cream()) {
        return false;
    }
    const bool aux_buttons_hidden =
        snap.valid &&
        snap.sprint.is(HudIconClass::BgEmpty, 0.65f) &&
        !has_cream() &&
        is_jump_button_empty(frame, mapper);
    if (!aux_buttons_hidden && snap.is_idle_rod_equipped(0.75f)) {
        return true;
    }
    if (snap.confident_non_rod_tool(0.85f).has_value()) {
        return false;
    }
    if (aux_buttons_hidden) {
        return false;
    }
    if (rod_gray_.empty()) {
        return true;
    }
    return rod_match_score(frame, mapper) >= kRodCcThreshold ||
           has_mobile_rod_hud_fallback(frame, mapper);
}

} // namespace petit
