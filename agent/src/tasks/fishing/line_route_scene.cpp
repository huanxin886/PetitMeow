#include "line_route_internal.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <vector>

#include "petit/common/runtime/timing.hpp"
#include "petit/common/vision/connected_components.hpp"
#include "petit/common/vision/morphology.hpp"
#include "petit/fishing_tuning_profile.hpp"

namespace petit::line_route_detail {
namespace {

// 上游 #427 & #473 (tree_chopping_line.py) 实机标定常数（归一化至 1280×720 物理尺度）。
constexpr int kLineBlueSMax = 185;
constexpr int kLineDuskBlueVMin = 110;

constexpr int kSoilDarkVMax = 90;
constexpr int kSoilDarkSMax = 120;
constexpr int kSoilGreyVMax = 125;
constexpr int kSoilGreySMax = 50;
constexpr int kSoilSandHMin = 138;
constexpr int kSoilSandHMax = 160;
constexpr int kSoilSandSMin = 40;
constexpr int kSoilPurpleHMin = 112;
constexpr int kSoilPurpleHMax = 158;
constexpr int kSoilPurpleSMin = 60;
constexpr int kSoilBrownSMin = 60;
constexpr int kSoilBrownHMax = 25;
constexpr int kSoilRedHMin = 165;
constexpr int kSoilSunlitHMin = 12;
constexpr int kSoilSunlitHMax = 20;
constexpr int kSoilSunlitSMin = 150;
constexpr int kLineFlankPx = 24;

constexpr int kTaskTwilightVMin = 100;
constexpr int kTaskLowSunSRise = 27;

constexpr double kDefaultSunriseH = 7.0;
constexpr double kDefaultSunsetH = 16.0;
constexpr double kMinDayPartH = 6.0;
constexpr double kEveningSpanH = 6.0;
constexpr double kSunriseH = 6.0;
constexpr double kSunsetH = 17.0;
constexpr double kSunFull = 0.75;
constexpr double kDuskStartH = 16.5;
constexpr double kDuskEndH = 19.0;

struct AfternoonSandRow {
    double hour;
    int h_lo;
    int h_hi;
    int s_max;
    int v_min;
};

// PR #473 (b4c0a892): 增补 16.55 实测峰值行（S<=192, V>=100），修复 16:32 夕阳高饱和沙土砖漏检。
constexpr std::array<AfternoonSandRow, 3> kSandAfternoon{{
    {16.10, 7, 25, 173, 119},
    {16.55, 6, 19, 192, 100},
    {16.95, 6, 13, 160, 122},
}};

int current_minute_utc8() {
    using namespace std::chrono;
    const auto secs = duration_cast<seconds>(system_clock::now().time_since_epoch()).count();
    return common::utc8_minute_of_day(secs);
}

double fmod_pos(double x, double m) {
    const double r = std::fmod(x, m);
    return r < 0.0 ? r + m : r;
}

bool sun_hours_valid(double sunrise_h, double sunset_h) {
    const double day = sunset_h - sunrise_h;
    return sunrise_h >= 0.0 && sunrise_h < sunset_h && sunset_h < 24.0 &&
           day >= kMinDayPartH && day <= 24.0 - kMinDayPartH;
}

double model_hour(double hour, double sunrise_h, double sunset_h) {
    const double h = fmod_pos(hour, 24.0);
    if (!sun_hours_valid(sunrise_h, sunset_h)) return h;
    if (h >= sunrise_h && h <= sunset_h) {
        const double span = (kDefaultSunsetH - kDefaultSunriseH) / (sunset_h - sunrise_h);
        return kDefaultSunriseH + (h - sunrise_h) * span;
    }
    const double since_set = fmod_pos(h - sunset_h, 24.0);
    if (since_set <= kEveningSpanH) {
        return fmod_pos(kDefaultSunsetH + since_set, 24.0);
    }
    return fmod_pos(kDefaultSunriseH - fmod_pos(sunrise_h - h, 24.0), 24.0);
}

double sun_level(double h) {
    const double mh = fmod_pos(h, 24.0);
    if (!(mh > kSunriseH && mh < kSunsetH)) return 0.0;
    return std::sin(kPi * (mh - kSunriseH) / (kSunsetH - kSunriseH));
}

std::vector<std::uint8_t> compute_white_tophat(const std::vector<std::uint8_t>& val, int w, int h, int ksize) {
    if (w <= 0 || h <= 0 || val.size() < static_cast<std::size_t>(w) * static_cast<std::size_t>(h)) {
        return {};
    }
    const int radius = std::max(1, ksize / 2);
    const common::GrayBuffer opened = common::open_rect(common::GrayView{val.data(), w, h, w}, radius);
    std::vector<std::uint8_t> out(val.size(), 0);
    for (std::size_t i = 0; i < opened.data.size(); ++i) {
        out[i] = val[i] > opened.data[i] ? static_cast<std::uint8_t>(val[i] - opened.data[i]) : 0;
    }
    return out;
}

} // namespace

LineLight LineLight::from_clock(int server_minute, int sunrise_min, int sunset_min) {
    const int minute = server_minute < 0 ? current_minute_utc8() : (server_minute % 1440 + 1440) % 1440;
    const double hour = static_cast<double>(minute) / 60.0;
    const double rise_h = static_cast<double>(sunrise_min) / 60.0;
    const double set_h = static_cast<double>(sunset_min) / 60.0;
    const double h = model_hour(hour, rise_h, set_h);
    LineLight out{};
    out.dusk = (h >= kDuskStartH && h < kDuskEndH);
    out.sun = sun_level(h);
    if (out.sun <= 0.0) {
        return out;
    }
    out.soil_brown_v_max = std::min(255, std::max(kSoilBrownVMax, px(128.0 + 74.0 * out.sun)));
    const double dim = std::max(0.0, (kSunFull - out.sun) / kSunFull);
    out.task_day_v_min = px(kTaskDayVMin - (kTaskDayVMin - kTaskTwilightVMin) * dim);
    out.task_day_s_max = std::min(255, px(kTaskDaySMax + kTaskLowSunSRise * dim));
    if (h >= kSandAfternoon.front().hour) {
        bool interpolated = false;
        for (std::size_t i = 0; i + 1 < kSandAfternoon.size(); ++i) {
            const auto& a = kSandAfternoon[i];
            const auto& b = kSandAfternoon[i + 1];
            if (h >= a.hour && h <= b.hour) {
                const double t = (h - a.hour) / (b.hour - a.hour);
                out.task_day_h_lo = px(a.h_lo + (b.h_lo - a.h_lo) * t);
                out.task_day_h_hi = px(a.h_hi + (b.h_hi - a.h_hi) * t);
                out.task_day_s_max = std::min(255, px(a.s_max + (b.s_max - a.s_max) * t));
                out.task_day_v_min = px(a.v_min + (b.v_min - a.v_min) * t);
                interpolated = true;
                break;
            }
        }
        if (!interpolated) {
            const auto& last = kSandAfternoon.back();
            out.task_day_h_lo = last.h_lo;
            out.task_day_h_hi = last.h_hi;
            out.task_day_s_max = last.s_max;
            out.task_day_v_min = last.v_min;
        }
    }
    return out;
}

WhiteLineScene extract_white_line_scene(const ImageView& frame, Rect roi, const LineLight& light, double scale) {
    WhiteLineScene scene{};
    scene.line_full = Image(frame.width(), frame.height(), PixelFormat::Gray8, 0);
    scene.road_full = Image(frame.width(), frame.height(), PixelFormat::Gray8, 0);
    scene.roi = roi;

    const double norm_scale = std::max(0.25, scale);
    const int w720 = std::max(16, px(roi.w / norm_scale));
    const int h720 = std::max(16, px(roi.h / norm_scale));
    scene.sx = static_cast<double>(roi.w) / static_cast<double>(w720);
    scene.sy = static_cast<double>(roi.h) / static_cast<double>(h720);

    const ImageView crop = frame.subview(roi);
    const Image bgr720 = (roi.w == w720 && roi.h == h720 && frame.channels() == 3)
                             ? Image::from_view(crop)
                             : resize(to_bgr24(crop).view(), w720, h720, InterpMode::Bilinear);
    if (bgr720.empty()) return scene;

    const std::size_t n = static_cast<std::size_t>(w720) * static_cast<std::size_t>(h720);
    scene.roi_hsv_720 = Image(w720, h720, PixelFormat::BGR24, 0);
    std::vector<std::uint8_t> val_plane(n, 0);
    std::vector<std::uint8_t> soil(n, 0);

    for (int y = 0; y < h720; ++y) {
        const auto* src_row = bgr720.row(y);
        auto* hsv_row = scene.roi_hsv_720.row(y);
        for (int x = 0; x < w720; ++x) {
            const std::uint8_t b = src_row[x * 3 + 0];
            const std::uint8_t g = src_row[x * 3 + 1];
            const std::uint8_t r = src_row[x * 3 + 2];
            std::uint8_t hh = 0, ss = 0, vv = 0;
            bgr_to_hsv_pixel(b, g, r, hh, ss, vv);
            hsv_row[x * 3 + 0] = hh;
            hsv_row[x * 3 + 1] = ss;
            hsv_row[x * 3 + 2] = vv;
            const std::size_t idx = static_cast<std::size_t>(y) * static_cast<std::size_t>(w720) + static_cast<std::size_t>(x);
            val_plane[idx] = vv;

            const bool purple = (hh >= kSoilPurpleHMin && hh <= kSoilPurpleHMax && ss >= kSoilPurpleSMin);
            const bool sand_beach = (hh >= kSoilSandHMin && hh <= kSoilSandHMax && ss >= kSoilSandSMin);
            const bool grey_soil = (vv <= kSoilGreyVMax && ss <= kSoilGreySMax && !sand_beach);
            const bool dark_soil = (((vv <= kSoilDarkVMax && ss <= kSoilDarkSMax) || grey_soil) && !purple);
            bool brown_soil = (vv <= kSoilBrownVMax && ss >= kSoilBrownSMin &&
                               (hh <= kSoilBrownHMax || hh >= kSoilRedHMin));
            if (light.soil_brown_v_max > kSoilBrownVMax) {
                brown_soil = brown_soil ||
                             (vv > kSoilBrownVMax && vv <= light.soil_brown_v_max &&
                              ss >= kSoilSunlitSMin && hh >= kSoilSunlitHMin && hh <= kSoilSunlitHMax);
            }
            soil[idx] = (dark_soil || brown_soil) ? 1 : 0;
        }
    }

    const LineRouteProfile& lr = active_line_route_profile();
    const auto tophat = compute_white_tophat(val_plane, w720, h720, lr.line_tophat_kernel_px);
    const int blue_v_min = (light.dusk || light.sun == 0.0) ? kLineDuskBlueVMin : lr.line_v_min;
    std::vector<std::uint8_t> cand(n, 0);
    for (int y = 0; y < h720; ++y) {
        const auto* hsv_row = scene.roi_hsv_720.row(y);
        for (int x = 0; x < w720; ++x) {
            const std::size_t idx = static_cast<std::size_t>(y) * static_cast<std::size_t>(w720) + static_cast<std::size_t>(x);
            if (tophat[idx] < lr.line_tophat_min) continue;
            const int hh = hsv_row[x * 3 + 0];
            const int ss = hsv_row[x * 3 + 1];
            const int vv = hsv_row[x * 3 + 2];
            const bool whiteish = (ss <= lr.line_white_s_max) &&
                                  (vv >= lr.line_v_min || (vv >= lr.line_shade_v_min && hh < kLineBlueHMin));
            const bool blueish = (hh >= kLineBlueHMin && hh <= kLineBlueHMax &&
                                  ss <= kLineBlueSMax && vv >= blue_v_min);
            if (whiteish || blueish) cand[idx] = 1;
        }
    }

    // 两侧 kLineFlankPx=24 像素土路夹道判定（使用前缀和实现 O(W*H) 水平/垂直双向查询，外加斜向检查）。
    std::vector<int> row_prefix(static_cast<std::size_t>(h720) * static_cast<std::size_t>(w720 + 1), 0);
    for (int y = 0; y < h720; ++y) {
        const std::size_t s_off = static_cast<std::size_t>(y) * static_cast<std::size_t>(w720);
        const std::size_t p_off = static_cast<std::size_t>(y) * static_cast<std::size_t>(w720 + 1);
        for (int x = 0; x < w720; ++x) {
            row_prefix[p_off + x + 1] = row_prefix[p_off + x] + soil[s_off + x];
        }
    }
    std::vector<int> col_prefix(static_cast<std::size_t>(w720) * static_cast<std::size_t>(h720 + 1), 0);
    for (int x = 0; x < w720; ++x) {
        const std::size_t p_off = static_cast<std::size_t>(x) * static_cast<std::size_t>(h720 + 1);
        for (int y = 0; y < h720; ++y) {
            col_prefix[p_off + y + 1] =
                col_prefix[p_off + y] + soil[static_cast<std::size_t>(y) * static_cast<std::size_t>(w720) + x];
        }
    }

    Image seed(w720, h720, PixelFormat::Gray8, 0);
    for (int y = 0; y < h720; ++y) {
        const std::size_t rp = static_cast<std::size_t>(y) * static_cast<std::size_t>(w720 + 1);
        const int y_up0 = std::max(0, y - kLineFlankPx + 1);
        const int y_dn1 = std::min(h720, y + kLineFlankPx);
        for (int x = 0; x < w720; ++x) {
            const std::size_t idx = static_cast<std::size_t>(y) * static_cast<std::size_t>(w720) + static_cast<std::size_t>(x);
            if (!cand[idx]) continue;
            const int x_l0 = std::max(0, x - kLineFlankPx + 1);
            const int x_r1 = std::min(w720, x + kLineFlankPx);
            const bool has_left = (row_prefix[rp + x + 1] - row_prefix[rp + x_l0]) > 0;
            const bool has_right = (row_prefix[rp + x_r1] - row_prefix[rp + x]) > 0;
            const std::size_t cp = static_cast<std::size_t>(x) * static_cast<std::size_t>(h720 + 1);
            const bool has_up = (col_prefix[cp + y + 1] - col_prefix[cp + y_up0]) > 0;
            const bool has_down = (col_prefix[cp + y_dn1] - col_prefix[cp + y]) > 0;
            if ((has_left && has_right) || (has_up && has_down)) {
                seed.row(y)[x] = 255;
            }
        }
    }

    // 拐角连接补全（对齐 tree_chopping_line.py:532-538）：5×5 核在 cand 内生长 4 轮。
    const Image grow_kernel = make_rect_kernel(5, 5);
    for (int iter = 0; iter < 4; ++iter) {
        Image dilated = dilate_binary(seed.view(), grow_kernel.view());
        bool changed = false;
        for (int y = 0; y < h720; ++y) {
            auto* s_row = seed.row(y);
            const auto* d_row = dilated.row(y);
            const std::size_t off = static_cast<std::size_t>(y) * static_cast<std::size_t>(w720);
            for (int x = 0; x < w720; ++x) {
                const std::uint8_t next = (d_row[x] && cand[off + x]) ? 255 : 0;
                if (next != s_row[x]) {
                    s_row[x] = next;
                    changed = true;
                }
            }
        }
        if (!changed) break;
    }

    // 过滤极小孤立噪点，保留连续白线（兼容短合成白线与真机树冠间可见片段），复用 L0 8-连通 BFS。
    scene.line_720 = Image(w720, h720, PixelFormat::Gray8, 0);
    scene.soil_720 = Image(w720, h720, PixelFormat::Gray8, 0);
    for (int y = 0; y < h720; ++y) {
        std::uint8_t* srow = scene.soil_720.row(y);
        const std::size_t off = static_cast<std::size_t>(y) * static_cast<std::size_t>(w720);
        for (int x = 0; x < w720; ++x) {
            if (soil[off + static_cast<std::size_t>(x)]) srow[x] = 255;
        }
    }
    {
        std::vector<std::int32_t> labels;
        const auto comps = common::find_connected_components(
            common::GrayView{seed.data(), w720, h720, seed.stride()}, common::Connectivity::Eight, &labels);
        std::vector<std::uint8_t> keep(comps.size() + 1u, 0);
        bool any_keep = false;
        for (std::size_t i = 0; i < comps.size(); ++i) {
            const auto& c = comps[i];
            if (std::max(c.w, c.h) >= 24 && c.area >= 48) {
                keep[i + 1u] = 1;
                any_keep = true;
            }
        }
        if (any_keep && static_cast<int>(labels.size()) == w720 * h720) {
            for (int y = 0; y < h720; ++y) {
                std::uint8_t* lrow = scene.line_720.row(y);
                const std::int32_t* lb_row =
                    labels.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w720);
                for (int x = 0; x < w720; ++x) {
                    const std::int32_t lb = lb_row[x];
                    if (lb > 0 && static_cast<std::size_t>(lb) < keep.size() &&
                        keep[static_cast<std::size_t>(lb)] != 0) {
                        lrow[x] = 255;
                    }
                }
            }
        }
    }

    // 将 720P 规范 ROI 掩膜映回输入帧坐标。
    for (int y = 0; y < h720; ++y) {
        const int dy0 = std::clamp(roi.y + static_cast<int>(std::floor(y * scene.sy)), 0, frame.height());
        const int dy1 = std::clamp(roi.y + static_cast<int>(std::ceil((y + 1) * scene.sy)), dy0, frame.height());
        if (dy1 <= dy0) continue;
        const auto* lrow = scene.line_720.row(y);
        const auto* srow = scene.soil_720.row(y);
        for (int x = 0; x < w720; ++x) {
            if (!lrow[x] && !srow[x]) continue;
            const int dx0 = std::clamp(roi.x + static_cast<int>(std::floor(x * scene.sx)), 0, frame.width());
            const int dx1 = std::clamp(roi.x + static_cast<int>(std::ceil((x + 1) * scene.sx)), dx0, frame.width());
            if (dx1 <= dx0) continue;
            if (lrow[x]) {
                for (int yy = dy0; yy < dy1; ++yy) {
                    std::fill_n(scene.line_full.row(yy) + dx0, dx1 - dx0, static_cast<std::uint8_t>(255));
                }
            }
            for (int yy = dy0; yy < dy1; ++yy) {
                std::fill_n(scene.road_full.row(yy) + dx0, dx1 - dx0, static_cast<std::uint8_t>(255));
            }
        }
    }

    return scene;
}

// PR #517 雪原/浅色石板路淡蓝白线兜底提取（仅在主白线检测像素不足时触发）。
Image extract_snow_slate_white_line(const ImageView& frame, Rect roi, double scale) {
    Image out(frame.width(), frame.height(), PixelFormat::Gray8, 0);
    if (frame.empty() || frame.channels() < 3 || roi.w < 32 || roi.h < 32) {
        return out;
    }
    const double work_scale = std::min(1.0, 640.0 / static_cast<double>(std::max(1, frame.width())));
    const int ww = std::max(16, px(static_cast<double>(roi.w) * work_scale));
    const int wh = std::max(16, px(static_cast<double>(roi.h) * work_scale));
    const Image bgr_w = (roi.w == ww && roi.h == wh && frame.channels() == 3)
                            ? Image::from_view(frame.subview(roi))
                            : resize(to_bgr24(frame.subview(roi)).view(), ww, wh, InterpMode::Area);
    if (bgr_w.empty()) return out;

    Image road(ww, wh, PixelFormat::Gray8, 0);
    Image pale(ww, wh, PixelFormat::Gray8, 0);
    for (int y = 0; y < wh; ++y) {
        const auto* src = bgr_w.row(y);
        auto* rrow = road.row(y);
        auto* prow = pale.row(y);
        for (int x = 0; x < ww; ++x) {
            const int b = src[x * 3 + 0];
            const int g = src[x * 3 + 1];
            const int r = src[x * 3 + 2];
            std::uint8_t hh = 0, ss = 0, vv = 0;
            bgr_to_hsv_pixel(static_cast<std::uint8_t>(b), static_cast<std::uint8_t>(g),
                             static_cast<std::uint8_t>(r), hh, ss, vv);
            const int bd = b - r;
            if (bd <= 45 && vv >= 95 && vv <= 228 && ss <= 135 && g >= r - 8) {
                rrow[x] = 255;
            }
            if (vv >= 226 && bd >= 15) {
                prow[x] = 255;
            }
        }
    }
    road = morph_close_binary(road.view(), 5);
    if (count_nonzero(road.view()) < 400) {
        return out;
    }

    const int close_k = std::max(15, px(static_cast<double>(ww) * 0.03) | 1);
    const Image filled = morph_close_binary(road.view(), close_k);
    Image hole(ww, wh, PixelFormat::Gray8, 0);
    for (int y = 0; y < wh; ++y) {
        const auto* fr = filled.row(y);
        const auto* rr = road.row(y);
        const auto* pr = pale.row(y);
        auto* hr = hole.row(y);
        for (int x = 0; x < ww; ++x) {
            if (fr[x] && !rr[x] && pr[x]) {
                hr[x] = 255;
            }
        }
    }
    hole = morph_close_binary(hole.view(), 5);
    hole = morph_open_binary(hole.view(), 3);

    // 包围度检验：仅保留两侧被路面包裹 (>=55%) 且具线状跨度的连通域，排除雪地边缘反光。
    const std::size_t n = static_cast<std::size_t>(ww) * static_cast<std::size_t>(wh);
    std::vector<std::uint8_t> visited(n, 0);
    std::vector<Point> comp;
    Image keep(ww, wh, PixelFormat::Gray8, 0);
    for (int y = 0; y < wh; ++y) {
        for (int x = 0; x < ww; ++x) {
            const std::size_t idx = static_cast<std::size_t>(y) * static_cast<std::size_t>(ww) + x;
            if (!hole.row(y)[x] || visited[idx]) continue;
            comp.clear();
            comp.push_back({x, y});
            visited[idx] = 1;
            int x0 = x, x1 = x, y0 = y, y1 = y;
            for (std::size_t qi = 0; qi < comp.size(); ++qi) {
                const Point q = comp[qi];
                for (int dy = -1; dy <= 1; ++dy) {
                    for (int dx = -1; dx <= 1; ++dx) {
                        if (dx == 0 && dy == 0) continue;
                        const int nx = q.x + dx;
                        const int ny = q.y + dy;
                        if (nx < 0 || nx >= ww || ny < 0 || ny >= wh) continue;
                        const std::size_t ni = static_cast<std::size_t>(ny) * static_cast<std::size_t>(ww) + nx;
                        if (!hole.row(ny)[nx] || visited[ni]) continue;
                        visited[ni] = 1;
                        comp.push_back({nx, ny});
                        x0 = std::min(x0, nx);
                        x1 = std::max(x1, nx);
                        y0 = std::min(y0, ny);
                        y1 = std::max(y1, ny);
                    }
                }
            }
            const int area = static_cast<int>(comp.size());
            const int bw = x1 - x0 + 1;
            const int bh = y1 - y0 + 1;
            if (area < 45 || std::max(bw, bh) < std::max(14, px(0.05 * ww))) {
                continue;
            }
            // 局部外圈（±5px 十字/对角采样）路面包围度检验
            int ring_total = 0;
            int ring_road = 0;
            static constexpr std::array<Point, 8> kRingDirs{{
                {5, 0}, {-5, 0}, {0, 5}, {0, -5}, {4, 4}, {4, -4}, {-4, 4}, {-4, -4}
            }};
            for (const Point& pt : comp) {
                for (const Point& d : kRingDirs) {
                    const int rx = pt.x + d.x;
                    const int ry = pt.y + d.y;
                    if (rx < 0 || rx >= ww || ry < 0 || ry >= wh) continue;
                    if (hole.row(ry)[rx]) continue;
                    ++ring_total;
                    if (road.row(ry)[rx]) ++ring_road;
                }
            }
            if (ring_total == 0 || static_cast<double>(ring_road) / static_cast<double>(ring_total) < 0.55) {
                continue;
            }
            for (const Point& pt : comp) {
                keep.row(pt.y)[pt.x] = 255;
            }
        }
    }
    if (count_nonzero(keep.view()) == 0) {
        return out;
    }

    const double sx = static_cast<double>(roi.w) / static_cast<double>(ww);
    const double sy = static_cast<double>(roi.h) / static_cast<double>(wh);
    (void)scale;
    for (int y = 0; y < wh; ++y) {
        const auto* krow = keep.row(y);
        const int dy0 = std::clamp(roi.y + static_cast<int>(std::floor(y * sy)), 0, frame.height());
        const int dy1 = std::clamp(roi.y + static_cast<int>(std::ceil((y + 1) * sy)), dy0, frame.height());
        for (int x = 0; x < ww; ++x) {
            if (!krow[x]) continue;
            const int dx0 = std::clamp(roi.x + static_cast<int>(std::floor(x * sx)), 0, frame.width());
            const int dx1 = std::clamp(roi.x + static_cast<int>(std::ceil((x + 1) * sx)), dx0, frame.width());
            for (int yy = dy0; yy < dy1; ++yy) {
                std::fill_n(out.row(yy) + dx0, dx1 - dx0, static_cast<std::uint8_t>(255));
            }
        }
    }
    return out;
}

} // namespace petit::line_route_detail
