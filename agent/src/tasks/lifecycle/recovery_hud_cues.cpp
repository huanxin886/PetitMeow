#include "recovery_hud_cues.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <string>

#include "petit/task_recovery.hpp"
#include "petit/virtual_joystick.hpp"
#include "../task_internal.hpp"

namespace petit {

namespace {

double region_pixel_ratio(const ImageView& frame_bgr,
                          const Rect& roi,
                          bool (*pred)(int b, int g, int r) noexcept) noexcept {
    if (frame_bgr.empty() || frame_bgr.channels() < 3 || roi.empty()) return 0.0;
    const Rect r = roi.clamped(frame_bgr.width(), frame_bgr.height());
    if (r.empty()) return 0.0;
    const int ch = frame_bgr.channels();
    int total = 0;
    int hits = 0;
    for (int y = r.y; y < r.bottom(); ++y) {
        const std::uint8_t* row = frame_bgr.ptr(0, y);
        for (int x = r.x; x < r.right(); ++x) {
            const std::uint8_t* p = row + static_cast<std::size_t>(x) * static_cast<std::size_t>(ch);
            if (pred(p[0], p[1], p[2])) ++hits;
            ++total;
        }
    }
    return (total > 0) ? (static_cast<double>(hits) / static_cast<double>(total)) : 0.0;
}

bool is_home_door_warm_bgr(int b, int g, int r) noexcept {
    return r > 150 && g > 95 && (r - b) > 35;
}

bool is_home_door_gold_bgr(int b, int g, int r) noexcept {
    return r > 180 && g > 140 && b < 140;
}

bool is_bright_label_bgr(int b, int g, int r) noexcept {
    return r > 200 && g > 200 && b > 200;
}

bool is_top_bag_warm_bgr(int b, int g, int r) noexcept {
    return r > 165 && g > 115 && b < 120;
}

bool is_top_phone_warm_bgr(int b, int g, int r) noexcept {
    return r > 175 && g > 145 && b < 155;
}

bool is_youhu_active_tab_yellow_bgr(int b, int g, int r) noexcept {
    return r > 210 && g > 165 && b < 120;
}

} // namespace

namespace detail::recovery {

double warm_white_ratio(const ImageView& frame_bgr, const Rect& roi) {
    const Rect r = roi.clamped(frame_bgr.width(), frame_bgr.height());
    if (r.empty() || frame_bgr.channels() < 3) {
        return 0.0;
    }
    int total = 0;
    int warm_white = 0;
    for (int y = r.y; y < r.bottom(); y += 2) {
        for (int x = r.x; x < r.right(); x += 2) {
            const std::uint8_t* p = frame_bgr.ptr(x, y);
            const int b = p[0];
            const int g = p[1];
            const int rv = p[2];
            ++total;
            if (rv >= 220 && g >= 210 && b >= 175 && rv >= b) {
                ++warm_white;
            }
        }
    }
    return (total > 0) ? (static_cast<double>(warm_white) / static_cast<double>(total)) : 0.0;
}

bool has_phone_menu_visual_cue(const ImageView& frame_bgr, const CoordMapper& mapper) noexcept {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) {
        return false;
    }
    const int sc = frame_bgr.channels();

    // 线索 1：左侧手机亮/米白卡片面板（步长 4 采样，要求上下半区同时满足卡片占比，排除左侧半屏白浪/天空反光）。
    const Rect panel = detail::map_720(mapper, 126.0, 135.0, 455.0, 440.0)
                           .clamped(frame_bgr.width(), frame_bgr.height());
    if (!panel.empty()) {
        const int mid_y = panel.y + panel.h / 2;
        int total = 0;
        int card_px = 0;
        int top_tot = 0, top_card = 0;
        int bot_tot = 0, bot_card = 0;
        for (int y = panel.y; y < panel.bottom(); y += 4) {
            const std::uint8_t* row = frame_bgr.row(y);
            const bool is_top = (y < mid_y);
            for (int x = panel.x; x < panel.right(); x += 4) {
                const std::uint8_t* p = row + x * sc;
                const int b = p[0];
                const int g = p[1];
                const int r = p[2];
                const int mx = std::max({b, g, r});
                const int mn = std::min({b, g, r});
                const int luma = (29 * b + 150 * g + 77 * r) >> 8;
                ++total;
                if (is_top) ++top_tot; else ++bot_tot;
                if (luma >= 195 && mn >= 165 && (mx - mn) <= 55) {
                    ++card_px;
                    if (is_top) ++top_card; else ++bot_card;
                }
            }
        }
        const bool both_halves_card =
            (top_tot > 0 && static_cast<double>(top_card) / static_cast<double>(top_tot) >= 0.30) &&
            (bot_tot > 0 && static_cast<double>(bot_card) / static_cast<double>(bot_tot) >= 0.30);
        if (total > 0 && both_halves_card &&
            static_cast<double>(card_px) / static_cast<double>(total) >= 0.42) {
            // 排除全屏纯白过场（手机菜单右侧为主世界暗化背景，不会整片纯白）。
            const Rect right_bg = detail::map_720(mapper, 840.0, 135.0, 320.0, 320.0)
                                      .clamped(frame_bgr.width(), frame_bgr.height());
            int r_tot = 0;
            int r_white = 0;
            for (int y = right_bg.y; y < right_bg.bottom(); y += 8) {
                const std::uint8_t* row = frame_bgr.row(y);
                for (int x = right_bg.x; x < right_bg.right(); x += 8) {
                    const std::uint8_t* p = row + x * sc;
                    const int mn = std::min({static_cast<int>(p[0]), static_cast<int>(p[1]), static_cast<int>(p[2])});
                    ++r_tot;
                    if (mn >= 225) {
                        ++r_white;
                    }
                }
            }
            if (r_tot <= 0 || static_cast<double>(r_white) / static_cast<double>(r_tot) < 0.85) {
                return true;
            }
        }
    }

    // 线索 2：左上外侧无彩深黑圆底关闭钮 (83,71) -> 框 (65,53,36,36) 内检出纯中性暗黑底 + 中心高对比亮白 ×。
    const Rect close_roi = detail::map_720(mapper, 65.0, 53.0, 36.0, 36.0)
                               .clamped(frame_bgr.width(), frame_bgr.height());
    if (close_roi.w >= 8 && close_roi.h >= 8) {
        const double cx = static_cast<double>(close_roi.x) + static_cast<double>(close_roi.w) * 0.5;
        const double cy = static_cast<double>(close_roi.y) + static_cast<double>(close_roi.h) * 0.5;
        const double r_outer = static_cast<double>(std::min(close_roi.w, close_roi.h)) * 0.48;
        const double r_inner = static_cast<double>(std::min(close_roi.w, close_roi.h)) * 0.30;
        const double r_outer2 = r_outer * r_outer;
        const double r_inner2 = r_inner * r_inner;
        int disc_total = 0;
        int dark_disc = 0;
        int center_total = 0;
        int white_x = 0;
        for (int y = close_roi.y; y < close_roi.bottom(); y += 2) {
            const std::uint8_t* row = frame_bgr.row(y);
            const double dy = static_cast<double>(y) + 0.5 - cy;
            for (int x = close_roi.x; x < close_roi.right(); x += 2) {
                const double dx = static_cast<double>(x) + 0.5 - cx;
                const double d2 = dx * dx + dy * dy;
                if (d2 > r_outer2) continue;
                const std::uint8_t* p = row + x * sc;
                const int b = p[0];
                const int g = p[1];
                const int r = p[2];
                const int mx = std::max({b, g, r});
                const int mn = std::min({b, g, r});
                const int luma = (29 * b + 150 * g + 77 * r) >> 8;
                ++disc_total;
                if (mx <= 75 && (mx - mn) <= 24) {
                    ++dark_disc;
                }
                if (d2 <= r_inner2) {
                    ++center_total;
                    if (luma >= 200 && mn >= 175 && (mx - mn) <= 50) {
                        ++white_x;
                    }
                }
            }
        }
        if (disc_total >= 12 && center_total >= 6) {
            const double dark_ratio = static_cast<double>(dark_disc) / static_cast<double>(disc_total);
            const double white_ratio = static_cast<double>(white_x) / static_cast<double>(center_total);
            if (dark_ratio >= 0.35 && white_ratio >= 0.08 && white_ratio <= 0.65) {
                return true;
            }
        }
    }

    return false;
}

bool has_circular_close_x_cue(const ImageView& frame_bgr, const Rect& close_roi) noexcept {
    if (frame_bgr.empty() || frame_bgr.channels() < 3 || close_roi.w < 8 || close_roi.h < 8) {
        return false;
    }
    const int sc = frame_bgr.channels();
    const double cx = static_cast<double>(close_roi.x) + static_cast<double>(close_roi.w) * 0.5;
    const double cy = static_cast<double>(close_roi.y) + static_cast<double>(close_roi.h) * 0.5;
    const double r_outer = static_cast<double>(std::min(close_roi.w, close_roi.h)) * 0.48;
    const double r_inner = static_cast<double>(std::min(close_roi.w, close_roi.h)) * 0.30;
    const double r_outer2 = r_outer * r_outer;
    const double r_inner2 = r_inner * r_inner;
    int disc_total = 0;
    int dark_disc = 0;
    int light_disc = 0;
    int center_total = 0;
    int white_x = 0;
    int dark_x = 0;
    for (int y = close_roi.y; y < close_roi.bottom(); y += 2) {
        const std::uint8_t* row = frame_bgr.row(y);
        const double dy = static_cast<double>(y) + 0.5 - cy;
        for (int x = close_roi.x; x < close_roi.right(); x += 2) {
            const double dx = static_cast<double>(x) + 0.5 - cx;
            const double d2 = dx * dx + dy * dy;
            if (d2 > r_outer2) continue;
            const std::uint8_t* p = row + x * sc;
            const int b = p[0];
            const int g = p[1];
            const int r = p[2];
            const int mx = std::max({b, g, r});
            const int mn = std::min({b, g, r});
            const int sat = mx - mn;
            const int luma = (29 * b + 150 * g + 77 * r) >> 8;
            ++disc_total;
            if (mx <= 95 && sat <= 45) {
                ++dark_disc;
            }
            if (luma >= 195 && mn >= 165 && sat <= 55) {
                ++light_disc;
            }
            if (d2 <= r_inner2) {
                ++center_total;
                if (luma >= 200 && mn >= 175 && sat <= 50) {
                    ++white_x;
                }
                if (luma <= 110 && mx <= 135 && sat <= 60) {
                    ++dark_x;
                }
            }
        }
    }
    if (disc_total < 12 || center_total < 6) {
        return false;
    }
    const double dark_ratio = static_cast<double>(dark_disc) / static_cast<double>(disc_total);
    const double light_ratio = static_cast<double>(light_disc) / static_cast<double>(disc_total);
    const double white_x_ratio = static_cast<double>(white_x) / static_cast<double>(center_total);
    const double dark_x_ratio = static_cast<double>(dark_x) / static_cast<double>(center_total);
    const bool dark_disc_white_x = (dark_ratio >= 0.35 && white_x_ratio >= 0.08 && white_x_ratio <= 0.65);
    const bool light_disc_dark_x = (light_ratio >= 0.40 && dark_x_ratio >= 0.08 && dark_x_ratio <= 0.55);
    return dark_disc_white_x || light_disc_dark_x;
}

std::optional<Point> locate_top_right_close_x(const ImageView& frame_bgr,
                                              const CoordMapper& mapper) noexcept {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) {
        return std::nullopt;
    }
    const Rect roi = detail::map_720(mapper, 1180.0, 6.0, 88.0, 80.0)
                         .clamped(frame_bgr.width(), frame_bgr.height());
    if (roi.w < 12 || roi.h < 12) {
        return std::nullopt;
    }
    const int sc = frame_bgr.channels();
    int dark = 0;
    int min_x = roi.right();
    int max_x = -1;
    int min_y = roi.bottom();
    int max_y = -1;
    for (int y = roi.y; y < roi.bottom(); y += 2) {
        const std::uint8_t* row = frame_bgr.row(y);
        for (int x = roi.x; x < roi.right(); x += 2) {
            const std::uint8_t* p = row + x * sc;
            if (((29 * p[0] + 150 * p[1] + 77 * p[2]) >> 8) > 100) {
                continue;
            }
            ++dark;
            min_x = std::min(min_x, x);
            max_x = std::max(max_x, x);
            min_y = std::min(min_y, y);
            max_y = std::max(max_y, y);
        }
    }
    const int w = max_x - min_x + 1;
    const int h = max_y - min_y + 1;
    const double s = std::max(0.25, mapper.scale());
    const int min_side = std::max(8, static_cast<int>(std::lround(10.0 * s)));
    const int max_side = std::max(min_side + 2, static_cast<int>(std::lround(34.0 * s)));
    if (dark < 20 || w < min_side || h < min_side || w > max_side || h > max_side ||
        std::abs(w - h) > std::max(6, static_cast<int>(std::lround(10.0 * s)))) {
        return std::nullopt;
    }
    const double fill = static_cast<double>(dark) * 4.0 / static_cast<double>(w * h);
    if (fill < 0.12) {
        return std::nullopt;
    }
    const int pad = std::max(3, static_cast<int>(std::lround(4.0 * s)));
    const std::array<Point, 4> around = {
        Point{min_x - pad, min_y - pad}, Point{max_x + pad, min_y - pad},
        Point{min_x - pad, max_y + pad}, Point{max_x + pad, max_y + pad},
    };
    for (const Point& pt : around) {
        if (pt.x < 0 || pt.y < 0 || pt.x >= frame_bgr.width() || pt.y >= frame_bgr.height()) {
            return std::nullopt;
        }
        const std::uint8_t* p = frame_bgr.ptr(pt.x, pt.y);
        if (((29 * p[0] + 150 * p[1] + 77 * p[2]) >> 8) < 180) {
            return std::nullopt;
        }
    }
    return Point{(min_x + max_x) / 2, (min_y + max_y) / 2};
}

RightPanelCue scan_right_panel_cue(const ImageView& frame_bgr, const CoordMapper& mapper) noexcept {
    RightPanelCue cue{};
    if (frame_bgr.empty() || frame_bgr.channels() < 3) {
        return cue;
    }
    const Rect close_roi_54 = detail::map_720(mapper, 1192.0, 34.0, 40.0, 40.0)
                                  .clamped(frame_bgr.width(), frame_bgr.height());
    const Rect close_roi_46 = detail::map_720(mapper, 1192.0, 26.0, 40.0, 40.0)
                                  .clamped(frame_bgr.width(), frame_bgr.height());
    cue.modal_x = has_circular_close_x_cue(frame_bgr, close_roi_54) ||
                  has_circular_close_x_cue(frame_bgr, close_roi_46);

    const int sc = frame_bgr.channels();
    const Rect right_panel = detail::map_720(mapper, 700.0, 110.0, 520.0, 510.0)
                                 .clamped(frame_bgr.width(), frame_bgr.height());
    if (!right_panel.empty()) {
        int total = 0;
        int card_px = 0;
        for (int y = right_panel.y; y < right_panel.bottom(); y += 4) {
            const std::uint8_t* row = frame_bgr.row(y);
            for (int x = right_panel.x; x < right_panel.right(); x += 4) {
                const std::uint8_t* p = row + x * sc;
                const int b = p[0];
                const int g = p[1];
                const int r = p[2];
                const int mx = std::max({b, g, r});
                const int mn = std::min({b, g, r});
                const int luma = (29 * b + 150 * g + 77 * r) >> 8;
                ++total;
                if (luma >= 195 && mn >= 165 && (mx - mn) <= 55) {
                    ++card_px;
                }
            }
        }
        if (total > 0 && static_cast<double>(card_px) / static_cast<double>(total) >= 0.42) {
            const Rect left_bg = detail::map_720(mapper, 60.0, 135.0, 260.0, 320.0)
                                     .clamped(frame_bgr.width(), frame_bgr.height());
            int l_tot = 0;
            int l_white = 0;
            for (int y = left_bg.y; y < left_bg.bottom(); y += 8) {
                const std::uint8_t* row = frame_bgr.row(y);
                for (int x = left_bg.x; x < left_bg.right(); x += 8) {
                    const std::uint8_t* p = row + x * sc;
                    const int mn = std::min({static_cast<int>(p[0]), static_cast<int>(p[1]), static_cast<int>(p[2])});
                    ++l_tot;
                    if (mn >= 225) ++l_white;
                }
            }
            if (l_tot <= 0 || static_cast<double>(l_white) / static_cast<double>(l_tot) < 0.85) {
                cue.big_panel = true;
            }
        }
    }

    if (cue.big_panel || cue.modal_x) {
        cue.close_pt = locate_top_right_close_x(frame_bgr, mapper);
    }
    return cue;
}

bool has_main_world_corner_icons_visual(const ImageView& frame_bgr, const CoordMapper& mapper) noexcept {
    const Rect phone_roi = detail::map_720(mapper, 42.0, 18.0, 44.0, 58.0);
    const Rect bag_roi = detail::map_720(mapper, 1186.0, 22.0, 60.0, 54.0);
    const double phone_warm = region_pixel_ratio(frame_bgr, phone_roi, &is_top_phone_warm_bgr);
    const double bag_warm = region_pixel_ratio(frame_bgr, bag_roi, &is_top_bag_warm_bgr);
    return phone_warm >= 0.07 && bag_warm >= 0.16;
}

bool has_youhu_tab_visual_cue(const ImageView& frame_bgr, const CoordMapper& mapper) noexcept {
    const Rect left_tab = detail::map_720(mapper, 60.0, 24.0, 180.0, 48.0);
    const Rect right_tab = detail::map_720(mapper, 285.0, 24.0, 200.0, 48.0);
    return region_pixel_ratio(frame_bgr, left_tab, &is_youhu_active_tab_yellow_bgr) >= 0.28 ||
           region_pixel_ratio(frame_bgr, right_tab, &is_youhu_active_tab_yellow_bgr) >= 0.28;
}

double compute_center_world_mad_gray(const ImageView& a, const ImageView& b) noexcept {
    if (a.empty() || b.empty() || a.channels() < 3 || b.channels() < 3) return -1.0;
    if (a.width() != b.width() || a.height() != b.height()) return 255.0;
    const int w = a.width();
    const int h = a.height();
    const int x0 = (w * 20) / 100;
    const int x1 = std::max(x0 + 1, (w * 80) / 100);
    const int y0 = (h * 18) / 100;
    const int y1 = std::max(y0 + 1, (h * 78) / 100);
    const int step = std::max(1, std::min(w, h) / 90);
    const int cha = a.channels();
    const int chb = b.channels();
    double sum = 0.0;
    int cnt = 0;
    for (int y = y0; y < y1; y += step) {
        const std::uint8_t* ra = a.ptr(0, y);
        const std::uint8_t* rb = b.ptr(0, y);
        for (int x = x0; x < x1; x += step) {
            const std::uint8_t* pa = ra + static_cast<std::size_t>(x) * static_cast<std::size_t>(cha);
            const std::uint8_t* pb = rb + static_cast<std::size_t>(x) * static_cast<std::size_t>(chb);
            const double la = 0.114 * pa[0] + 0.587 * pa[1] + 0.299 * pa[2];
            const double lb = 0.114 * pb[0] + 0.587 * pb[1] + 0.299 * pb[2];
            sum += std::abs(la - lb);
            ++cnt;
        }
    }
    return (cnt > 0) ? (sum / static_cast<double>(cnt)) : -1.0;
}

} // namespace detail::recovery

bool is_photo_mode_open(const ImageView& frame_bgr, const CoordMapper& mapper) noexcept {
    if (frame_bgr.empty() || frame_bgr.channels() < 3 ||
        frame_bgr.width() < 320 || frame_bgr.height() < 240) {
        return false;
    }
    const int sc = frame_bgr.channels();
    const Rect upper_bar = detail::map_720(mapper, 1198.0, 92.0, 76.0, 200.0)
                               .clamped(frame_bgr.width(), frame_bgr.height());
    const Rect lower_bar = detail::map_720(mapper, 1198.0, 428.0, 76.0, 200.0)
                               .clamped(frame_bgr.width(), frame_bgr.height());
    if (upper_bar.w < 12 || upper_bar.h < 24 || lower_bar.w < 12 || lower_bar.h < 24) {
        return false;
    }
    auto check_dark_slate_bar = [&](const Rect& r, double& out_mean_v) -> bool {
        int tot = 0, hit = 0;
        long long sum_v = 0;
        for (int y = r.y; y < r.bottom(); y += 4) {
            const std::uint8_t* row = frame_bgr.row(y);
            for (int x = r.x; x < r.right(); x += 4) {
                const std::uint8_t* p = row + static_cast<std::size_t>(x) * static_cast<std::size_t>(sc);
                const int b = p[0], g = p[1], rv = p[2];
                const int mx = std::max({b, g, rv});
                const int mn = std::min({b, g, rv});
                ++tot;
                sum_v += mx;
                if (mx >= 28 && mx <= 112 && (mx - mn) <= 38) {
                    ++hit;
                }
            }
        }
        out_mean_v = (tot > 0) ? (static_cast<double>(sum_v) / static_cast<double>(tot)) : 0.0;
        return tot >= 12 && (static_cast<double>(hit) / static_cast<double>(tot)) >= 0.82;
    };
    double up_v = 0.0, lo_v = 0.0;
    if (!check_dark_slate_bar(upper_bar, up_v) || !check_dark_slate_bar(lower_bar, lo_v) ||
        std::abs(up_v - lo_v) > 22.0) {
        return false;
    }

    const Point shutter_c = detail::map_pt_720(mapper, 1222.0, 360.0);
    const double s = std::max(0.25, mapper.scale());
    const int rad = std::max(4, static_cast<int>(std::lround(17.0 * s)));
    const int rad2 = rad * rad;
    if (shutter_c.x - rad < 0 || shutter_c.x + rad >= frame_bgr.width() ||
        shutter_c.y - rad < 0 || shutter_c.y + rad >= frame_bgr.height()) {
        return false;
    }
    int c_tot = 0, c_white = 0;
    long long sum_white_v = 0;
    for (int dy = -rad; dy <= rad; dy += 2) {
        const std::uint8_t* row = frame_bgr.row(shutter_c.y + dy);
        for (int dx = -rad; dx <= rad; dx += 2) {
            if (dx * dx + dy * dy > rad2) continue;
            const std::uint8_t* p =
                row + static_cast<std::size_t>(shutter_c.x + dx) * static_cast<std::size_t>(sc);
            const int b = p[0], g = p[1], rv = p[2];
            const int mx = std::max({b, g, rv});
            const int mn = std::min({b, g, rv});
            ++c_tot;
            sum_white_v += mx;
            if (mx >= 195 && (mx - mn) <= 40) {
                ++c_white;
            }
        }
    }
    if (c_tot < 8 || (static_cast<double>(c_white) / static_cast<double>(c_tot)) < 0.68) {
        return false;
    }
    const double mean_shutter_v = static_cast<double>(sum_white_v) / static_cast<double>(c_tot);
    if ((mean_shutter_v - 0.5 * (up_v + lo_v)) < 95.0) {
        return false;
    }

    const Rect view_roi = detail::map_720(mapper, 160.0, 120.0, 860.0, 480.0)
                              .clamped(frame_bgr.width(), frame_bgr.height());
    int v_tot = 0;
    long long v_sum = 0;
    for (int y = view_roi.y; y < view_roi.bottom(); y += 16) {
        const std::uint8_t* row = frame_bgr.row(y);
        for (int x = view_roi.x; x < view_roi.right(); x += 16) {
            const std::uint8_t* p = row + static_cast<std::size_t>(x) * static_cast<std::size_t>(sc);
            ++v_tot;
            v_sum += std::max({p[0], p[1], p[2]});
        }
    }
    return v_tot > 0 && (static_cast<double>(v_sum) / static_cast<double>(v_tot)) >= 18.0;
}

bool dismiss_photo_mode_if_open(TaskContext& ctx,
                                const ImageView& frame_bgr,
                                VirtualJoystick* stick) {
    if (!ctx.mapper || !ctx.touch || !ctx.clock || frame_bgr.empty() || ctx.should_stop()) {
        return false;
    }
    if (!is_photo_mode_open(frame_bgr, *ctx.mapper)) {
        return false;
    }
    if (stick != nullptr) {
        stick->release_move();
    }
    const Point exit_pt = detail::map_pt_720(*ctx.mapper, 1228.0, 38.0);
    detail::emit_warn(ctx, "检测到误入拍照模式界面，立即点击右上角退出门钮 (" +
                               std::to_string(exit_pt.x) + "," + std::to_string(exit_pt.y) + ") 返回主世界");
    (void)ctx.touch->click(exit_pt.x, exit_pt.y);
    ctx.clock->sleep_s(0.50);
    if (ctx.frames && !ctx.should_stop()) {
        if (auto c2 = ctx.frames->capture(); c2.ok() && !c2.value.empty() &&
            is_photo_mode_open(c2.value.view(), *ctx.mapper)) {
            (void)ctx.touch->click(exit_pt.x, exit_pt.y);
            ctx.clock->sleep_s(0.50);
        }
    }
    return true;
}

bool is_text_input_modal_open(const ImageView& frame_bgr, const CoordMapper& mapper) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) {
        return false;
    }
    const double center_ratio = detail::recovery::warm_white_ratio(
        frame_bgr, mapper.map_roi({Anchor::Center, -230.0, -140.0, 460.0, 210.0}));
    if (center_ratio < 0.55) {
        return false;
    }
    const double tl_ratio = detail::recovery::warm_white_ratio(
        frame_bgr, mapper.map_roi({Anchor::TopLeft, 20.0, 20.0, 100.0, 100.0}));
    const double tr_ratio = detail::recovery::warm_white_ratio(
        frame_bgr, mapper.map_roi({Anchor::TopRight, -120.0, 20.0, 100.0, 100.0}));
    if (tl_ratio >= 0.85 && tr_ratio >= 0.85) {
        return false;
    }
    return true;
}

bool has_top_home_return_visual_cue(const ImageView& frame_bgr, const CoordMapper& mapper) noexcept {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return false;
    if (!detail::recovery::has_main_world_corner_icons_visual(frame_bgr, mapper)) return false;
    const Rect door_roi = detail::map_720(mapper, 700.0, 18.0, 56.0, 54.0);
    const Rect txt_roi = detail::map_720(mapper, 705.0, 72.0, 45.0, 20.0);
    const double door_warm = region_pixel_ratio(frame_bgr, door_roi, &is_home_door_warm_bgr);
    const double door_gold = region_pixel_ratio(frame_bgr, door_roi, &is_home_door_gold_bgr);
    const double txt_white = region_pixel_ratio(frame_bgr, txt_roi, &is_bright_label_bgr);
    return door_warm >= 0.25 && door_gold >= 0.10 && txt_white >= 0.06;
}

} // namespace petit
