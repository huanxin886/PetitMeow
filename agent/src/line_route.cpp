#include "petit/line_route.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <deque>
#include <limits>
#include <numbers>
#include <optional>
#include <utility>
#include <vector>

#include "petit/coastal_contour.hpp"
#include "petit/nav/pose_estimator.hpp"
#include "petit/nav/white_line_navigator.hpp"
#include "petit/paving.hpp"
#include "petit/task_recovery.hpp"
#include "petit/water_vision.hpp"
#include "water_mask_common.hpp"

namespace petit {
namespace {

constexpr double kPi = std::numbers::pi;
constexpr int kBins = 48;

// 上游 #427 & #473 (tree_chopping_line.py) 实机标定常数（归一化至 1280×720 物理尺度）。
constexpr int kLineVMin = 160;
constexpr int kLineShadeVMin = 125;
constexpr int kLineWhiteSMax = 70;
constexpr int kLineBlueHMin = 96;
constexpr int kLineBlueHMax = 116;
constexpr int kLineBlueSMax = 185;
constexpr int kLineDuskBlueVMin = 110;
constexpr int kLineTophatKernelPx = 41;
constexpr int kLineTophatMin = 60;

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
constexpr int kSoilBrownVMax = 170;
constexpr int kSoilBrownSMin = 60;
constexpr int kSoilBrownHMax = 25;
constexpr int kSoilRedHMin = 165;
constexpr int kSoilSunlitHMin = 12;
constexpr int kSoilSunlitHMax = 20;
constexpr int kSoilSunlitSMin = 150;
constexpr int kLineFlankPx = 24;

constexpr int kTaskDayHMin = 7;
constexpr int kTaskDayHMax = 25;
constexpr int kTaskDaySMin = 70;
constexpr int kTaskDaySMax = 155;
constexpr int kTaskDayVMin = 130;
constexpr int kTaskTwilightVMin = 100;
constexpr int kTaskLowSunSRise = 27;

constexpr int kTaskNightSMax = 40;
constexpr int kTaskNightVMin = 96;
constexpr int kTaskNightVMax = 175;
constexpr int kTaskNightWarmHMax = 30;
constexpr int kTaskNightWarmSMax = 70;
constexpr int kTaskNightShadeHMin = 75;
constexpr int kTaskNightShadeHMax = 104;
constexpr int kTaskNightShadeSMax = 55;
constexpr int kTaskNightShadeVMin = 42;
constexpr int kTaskNightShadeVMax = 96;
constexpr int kTaskNightCoolHMin = 106;
constexpr int kTaskNightCoolHMax = 160;
constexpr int kTaskNightHueSMin = 20;

// PR #473 (b4c0a892) 黄昏石板路暗条形态抑制参数。
constexpr double kTaskDuskStripMaxW = 40.0;
constexpr double kTaskDuskStripRatio = 1.75;
constexpr int kTaskMinAreaPx720 = 900;
constexpr int kTaskMaxBoxW720 = 135;
constexpr int kTaskMaxBoxH720 = 115;

constexpr double kDefaultSunriseH = 7.0;
constexpr double kDefaultSunsetH = 16.0;
constexpr double kMinDayPartH = 6.0;
constexpr double kEveningSpanH = 6.0;
constexpr double kSunriseH = 6.0;
constexpr double kSunsetH = 17.0;
constexpr double kSunFull = 0.75;
constexpr double kDuskStartH = 16.5;
constexpr double kDuskEndH = 19.0;

constexpr double kSandDuskSoilSRatio = 0.72;
constexpr double kSandDuskSoilVRatio = 1.6;
constexpr int kSandDuskGreyHLow = 14;
constexpr int kSandDuskGreyHHigh = 165;
constexpr int kSandDuskGreySAnyH = 35;
constexpr int kSandDuskGreyVMin = 60;
constexpr int kSandDuskGreyVMax = 130;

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

struct DuskSandWindow {
    int h_lo;
    int h_hi;
    int s_lo;
    int s_hi;
    int v_min;
};

constexpr std::array<DuskSandWindow, 3> kSandDusk{{
    {6, 12, 118, 160, 125},
    {2, 12, 80, 118, 80},
    {10, 16, 65, 118, 105},
}};

int current_minute_utc8() {
    using namespace std::chrono;
    const auto mins = duration_cast<minutes>(system_clock::now().time_since_epoch()).count();
    return static_cast<int>(((mins + 480) % 1440 + 1440) % 1440);
}

int px(double v) { return static_cast<int>(std::lround(v)); }
double distance(Point a, Point b) { return std::hypot(b.x - a.x, b.y - a.y); }
double angle(Point a, Point b) { return std::atan2(b.y - a.y, b.x - a.x); }
double diff(double a, double b) { return std::abs(std::remainder(a - b, 2.0 * kPi)); }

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

struct LineLight {
    int soil_brown_v_max = kSoilBrownVMax;
    int task_day_v_min = kTaskDayVMin;
    int task_day_s_max = kTaskDaySMax;
    int task_day_h_lo = kTaskDayHMin;
    int task_day_h_hi = kTaskDayHMax;
    double sun = -1.0; // <0 表示未知时段；0.0 表示夜间
    bool dusk = false;

    static LineLight from_clock(int server_minute, int sunrise_min, int sunset_min) {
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
};

// O(W*H) 可分离矩形灰度形态学（单调队列），与 cv2.morphologyEx(val, MORPH_TOPHAT, rect(41, 41)) 逐像素等价。
template <bool IsMax>
void morph_1d_rect(const std::uint8_t* src,
                   std::uint8_t* dst,
                   int len,
                   int stride,
                   int radius,
                   std::deque<int>& dq) {
    dq.clear();
    const auto better = [](std::uint8_t candidate, std::uint8_t back_val) {
        return IsMax ? (candidate >= back_val) : (candidate <= back_val);
    };
    int next_push = 0;
    for (int i = 0; i < len; ++i) {
        const int hi = std::min(len - 1, i + radius);
        while (next_push <= hi) {
            const std::uint8_t v = src[static_cast<std::size_t>(next_push) * static_cast<std::size_t>(stride)];
            while (!dq.empty() &&
                   better(v, src[static_cast<std::size_t>(dq.back()) * static_cast<std::size_t>(stride)])) {
                dq.pop_back();
            }
            dq.push_back(next_push);
            ++next_push;
        }
        const int lo = i - radius;
        while (!dq.empty() && dq.front() < lo) {
            dq.pop_front();
        }
        dst[static_cast<std::size_t>(i) * static_cast<std::size_t>(stride)] =
            src[static_cast<std::size_t>(dq.front()) * static_cast<std::size_t>(stride)];
    }
}

template <bool IsMax>
void morph_2d_rect(const std::vector<std::uint8_t>& src,
                   std::vector<std::uint8_t>& tmp,
                   std::vector<std::uint8_t>& dst,
                   int w,
                   int h,
                   int radius) {
    tmp.resize(src.size());
    dst.resize(src.size());
    std::deque<int> dq;
    for (int y = 0; y < h; ++y) {
        const std::size_t off = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        morph_1d_rect<IsMax>(src.data() + off, tmp.data() + off, w, 1, radius, dq);
    }
    for (int x = 0; x < w; ++x) {
        morph_1d_rect<IsMax>(tmp.data() + x, dst.data() + x, h, w, radius, dq);
    }
}

std::vector<std::uint8_t> compute_white_tophat(const std::vector<std::uint8_t>& val, int w, int h, int ksize) {
    const int radius = std::max(1, ksize / 2);
    std::vector<std::uint8_t> tmp;
    std::vector<std::uint8_t> eroded;
    std::vector<std::uint8_t> opened;
    morph_2d_rect<false>(val, tmp, eroded, w, h, radius);
    morph_2d_rect<true>(eroded, tmp, opened, w, h, radius);
    std::vector<std::uint8_t> out(val.size(), 0);
    for (std::size_t i = 0; i < val.size(); ++i) {
        out[i] = val[i] > opened[i] ? static_cast<std::uint8_t>(val[i] - opened[i]) : 0;
    }
    return out;
}

int median_int(std::vector<int>& values) {
    const std::size_t mid = values.size() / 2;
    std::nth_element(values.begin(), values.begin() + static_cast<std::ptrdiff_t>(mid), values.end());
    return values[mid];
}

struct WhiteLineScene {
    Image line_full;
    Image road_full;
    Image roi_hsv_720; // 720P 等效尺度 ROI 的 HSV (3通道 H/S/V)
    Image line_720;    // 720P 等效尺度 ROI 的白线掩膜
    Image soil_720;    // 720P 等效尺度 ROI 的土路掩膜
    Rect roi{};
    double sx = 1.0;   // roi.w / w720
    double sy = 1.0;   // roi.h / h720
};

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

    const auto tophat = compute_white_tophat(val_plane, w720, h720, kLineTophatKernelPx);
    const int blue_v_min = (light.dusk || light.sun == 0.0) ? kLineDuskBlueVMin : kLineVMin;
    std::vector<std::uint8_t> cand(n, 0);
    for (int y = 0; y < h720; ++y) {
        const auto* hsv_row = scene.roi_hsv_720.row(y);
        for (int x = 0; x < w720; ++x) {
            const std::size_t idx = static_cast<std::size_t>(y) * static_cast<std::size_t>(w720) + static_cast<std::size_t>(x);
            if (tophat[idx] < kLineTophatMin) continue;
            const int hh = hsv_row[x * 3 + 0];
            const int ss = hsv_row[x * 3 + 1];
            const int vv = hsv_row[x * 3 + 2];
            const bool whiteish = (ss <= kLineWhiteSMax) &&
                                  (vv >= kLineVMin || (vv >= kLineShadeVMin && hh < kLineBlueHMin));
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

    // 过滤极小孤立噪点，保留连续白线（兼容短合成白线与真机树冠间可见片段）。
    scene.line_720 = Image(w720, h720, PixelFormat::Gray8, 0);
    scene.soil_720 = Image(w720, h720, PixelFormat::Gray8, 0);
    {
        std::vector<std::uint8_t> visited(n, 0);
        std::vector<Point> comp;
        for (int y = 0; y < h720; ++y) {
            for (int x = 0; x < w720; ++x) {
                const std::size_t idx = static_cast<std::size_t>(y) * static_cast<std::size_t>(w720) + x;
                if (soil[idx]) scene.soil_720.row(y)[x] = 255;
                if (!seed.row(y)[x] || visited[idx]) continue;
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
                            if (nx < 0 || nx >= w720 || ny < 0 || ny >= h720) continue;
                            const std::size_t ni = static_cast<std::size_t>(ny) * static_cast<std::size_t>(w720) + nx;
                            if (!seed.row(ny)[nx] || visited[ni]) continue;
                            visited[ni] = 1;
                            comp.push_back({nx, ny});
                            x0 = std::min(x0, nx);
                            x1 = std::max(x1, nx);
                            y0 = std::min(y0, ny);
                            y1 = std::max(y1, ny);
                        }
                    }
                }
                const int extent = std::max(x1 - x0 + 1, y1 - y0 + 1);
                if (extent >= 24 && static_cast<int>(comp.size()) >= 48) {
                    for (Point pt : comp) {
                        scene.line_720.row(pt.y)[pt.x] = 255;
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

// 量化占用格而非 RGB 像素，确保细骨架在各分辨率下可稳定连通；仅采用脚下连通分量。
struct ArmRing {
    std::vector<Point> points;
    bool saturated = false;
};

struct Track {
    Point nearest{};
    std::vector<Point> points;
    std::vector<int> exterior;
    Rect cells_roi{};
    int cell_size = 1;
    int cols = 0;

    explicit Track(const ImageView& line,
                   Rect roi,
                   Point feet,
                   double scale,
                   double heading,
                   bool returning) {
        const int cell = std::max(1, px(4.0 * scale));
        const int w = (roi.w + cell - 1) / cell;
        const int h = (roi.h + cell - 1) / cell;
        std::vector<std::uint8_t> map(static_cast<std::size_t>(w) * static_cast<std::size_t>(h), 0);
        cells_roi = roi;
        cell_size = cell;
        cols = w;
        int start = -1;
        double min_score = 1e9;
        auto point = [&](int k) {
            return Point{roi.x + (k % w) * cell + cell / 2, roi.y + (k / w) * cell + cell / 2};
        };
        for (int y = roi.y; y < roi.bottom(); ++y) {
            for (int x = roi.x; x < roi.right(); ++x) {
                if (!line.row(y)[x]) continue;
                const int k = ((y - roi.y) / cell) * w + (x - roi.x) / cell;
                if (map[k]) continue;
                map[k] = 1;
                const Point p = point(k);
                const double d = distance(feet, p) / scale;
                const double score = d + (diff(angle(feet, p), heading) > 2.5 && d > 14.0 ? 8.0 : 0.0);
                if (d <= (returning ? 104.0 : 58.0) && score < min_score) {
                    min_score = score;
                    nearest = p;
                    start = k;
                }
            }
        }
        if (start < 0) return;

        std::vector<int> queue{start};
        map[start] = 2;
        for (std::size_t i = 0; i < queue.size(); ++i) {
            const int k = queue[i];
            points.push_back(point(k));
            for (int y = std::max(0, k / w - 2); y <= std::min(h - 1, k / w + 2); ++y) {
                for (int x = std::max(0, k % w - 2); x <= std::min(w - 1, k % w + 2); ++x) {
                    const int next = y * w + x;
                    if (map[next] == 1) {
                        map[next] = 2;
                        queue.push_back(next);
                    }
                }
            }
        }

        exterior.assign(static_cast<std::size_t>(w) * static_cast<std::size_t>(h), 0);
        int component = 0;
        for (const int seed : queue) {
            if (exterior[seed] || distance(point(seed), nearest) < 35.0 * scale) continue;
            ++component;
            std::vector<int> work{seed};
            exterior[seed] = component;
            for (std::size_t i = 0; i < work.size(); ++i) {
                const int k = work[i];
                for (int y = std::max(0, k / w - 2); y <= std::min(h - 1, k / w + 2); ++y) {
                    for (int x = std::max(0, k % w - 2); x <= std::min(w - 1, k % w + 2); ++x) {
                        const int next = y * w + x;
                        if (map[next] != 2 || exterior[next] ||
                            distance(point(next), nearest) < 35.0 * scale) continue;
                        exterior[next] = component;
                        work.push_back(next);
                    }
                }
            }
        }
    }

    // 修复 [H-03]：48 扇区满载（gap == kBins）时显式标记 saturated = true，严禁用 {nearest, nearest} 占位。
    ArmRing arms(double radius, double scale) const {
        struct Sample {
            int x = 0;
            int y = 0;
            int n = 0;
        };
        std::array<Sample, kBins> sectors{};
        for (Point p : points) {
            if (std::abs(distance(p, nearest) / scale - radius) > 10.0) continue;
            auto& a = sectors[(px(angle(nearest, p) * kBins / (2.0 * kPi)) + kBins) % kBins];
            a.x += p.x;
            a.y += p.y;
            ++a.n;
        }
        int gap = 0;
        while (gap < kBins && (sectors[gap].n || sectors[(gap + 1) % kBins].n)) {
            ++gap;
        }
        if (gap == kBins) {
            return ArmRing{{}, true};
        }
        ArmRing out{};
        Sample accumulated{};
        for (int i = 1; i <= kBins; ++i) {
            const int k = (i + gap) % kBins;
            accumulated.x += sectors[k].x;
            accumulated.y += sectors[k].y;
            accumulated.n += sectors[k].n;
            if (sectors[k].n || sectors[(k + 1) % kBins].n || !accumulated.n) continue;
            if (accumulated.n >= 2) {
                out.points.push_back({accumulated.x / accumulated.n, accumulated.y / accumulated.n});
            }
            accumulated = {};
        }
        return out;
    }

    int arm_component(Point arm) const {
        double best = 1e9;
        int label = 0;
        for (const Point p : points) {
            const int k = ((p.y - cells_roi.y) / cell_size) * cols + (p.x - cells_roi.x) / cell_size;
            const double d = distance(arm, p);
            if (exterior[k] && d < best) {
                best = d;
                label = exterior[k];
            }
        }
        return label;
    }
};

enum class StationLighting {
    Day,
    Dusk,
    Night,
};

StationLighting classify_station_lighting(const WhiteLineScene& scene, const LineLight& light) {
    if (light.dusk) return StationLighting::Dusk;
    std::vector<int> sats;
    std::vector<int> hues;
    const int w = scene.line_720.width();
    const int h = scene.line_720.height();
    for (int y = 0; y < h; ++y) {
        const auto* lrow = scene.line_720.row(y);
        const auto* hsv_row = scene.roi_hsv_720.row(y);
        for (int x = 0; x < w; ++x) {
            if (!lrow[x]) continue;
            hues.push_back(hsv_row[x * 3 + 0]);
            sats.push_back(hsv_row[x * 3 + 1]);
        }
    }
    if (sats.size() >= 80) {
        const int med_s = median_int(sats);
        const int med_h = median_int(hues);
        if (med_s > kLineWhiteSMax && med_h >= kLineBlueHMin && med_h <= kLineBlueHMax) {
            return StationLighting::Night;
        }
    }
    if (light.sun == 0.0) {
        return StationLighting::Night;
    }
    return StationLighting::Day;
}

bool match_night_sand(int hh, int ss, int vv, bool warm) {
    const bool lit = (vv >= kTaskNightVMin && vv <= kTaskNightVMax);
    bool pale = (ss <= kTaskNightSMax);
    if (warm) {
        pale = pale || (ss <= kTaskNightWarmSMax && hh <= kTaskNightWarmHMax);
    }
    if (lit && pale) return true;
    return (hh >= kTaskNightShadeHMin && hh <= kTaskNightShadeHMax &&
            ss <= kTaskNightShadeSMax &&
            vv >= kTaskNightShadeVMin && vv < kTaskNightShadeVMax);
}

std::optional<std::pair<double, double>> measure_dusk_soil_sv(const WhiteLineScene& scene,
                                                              Point feet_720,
                                                              double ux,
                                                              double uy) {
    const int w = scene.soil_720.width();
    const int h = scene.soil_720.height();
    std::vector<int> sats;
    std::vector<int> vals;
    for (int y = 0; y < h; ++y) {
        const auto* srow = scene.soil_720.row(y);
        const auto* lrow = scene.line_720.row(y);
        const auto* hsv_row = scene.roi_hsv_720.row(y);
        for (int x = 0; x < w; ++x) {
            if (!srow[x] || lrow[x]) continue;
            const double dx = static_cast<double>(x - feet_720.x);
            const double dy = static_cast<double>(y - feet_720.y);
            const double across = std::abs(-uy * dx + ux * dy);
            const double along = ux * dx + uy * dy;
            if (across < 6.0 || across > 40.0 || std::abs(along) > 190.0) continue;
            sats.push_back(hsv_row[x * 3 + 1]);
            vals.push_back(hsv_row[x * 3 + 2]);
        }
    }
    if (sats.size() < 200) return std::nullopt;
    return std::make_pair(static_cast<double>(median_int(sats)),
                          static_cast<double>(median_int(vals)));
}

// 对齐上游 #427 + #473 (b4c0a892) 原始沙土砖识别：
// 支持白昼/16:32 夕阳峰值/黄昏红粉与灰粉比率/夜间淡灰与树荫青灰、冷灰石砖排斥与黄昏石板路暗条形态抑制。
void find_station(LineObservation& out,
                  const WhiteLineScene& scene,
                  double tangent,
                  const LineLight& light) {
    if (scene.roi_hsv_720.empty()) return;
    const int w = scene.roi_hsv_720.width();
    const int h = scene.roi_hsv_720.height();
    const double ux = std::cos(tangent);
    const double uy = std::sin(tangent);
    const Point feet_720{
        px((out.feet.x - scene.roi.x) / scene.sx),
        px((out.feet.y - scene.roi.y) / scene.sy),
    };

    const StationLighting lighting = classify_station_lighting(scene, light);
    const auto soil_sv = (lighting == StationLighting::Dusk)
                             ? measure_dusk_soil_sv(scene, feet_720, ux, uy)
                             : std::nullopt;

    Image sand_mask(w, h, PixelFormat::Gray8, 0);
    Image windowed_mask(w, h, PixelFormat::Gray8, 0);

    for (int y = 0; y < h; ++y) {
        const auto* hsv_row = scene.roi_hsv_720.row(y);
        auto* m_row = sand_mask.row(y);
        auto* w_row = windowed_mask.row(y);
        for (int x = 0; x < w; ++x) {
            // 脚下耕种土路中心带（|across| < 38px）永不作为路旁站点，防止 16:32 夕阳高饱和区间土路与旁侧沙土砖粘连。
            const double dx_f = static_cast<double>(x - feet_720.x);
            const double dy_f = static_cast<double>(y - feet_720.y);
            const double across_f = std::abs(-uy * dx_f + ux * dy_f);
            if (across_f < 38.0 || scene.line_720.row(y)[x]) continue;

            const int hh = hsv_row[x * 3 + 0];
            const int ss = hsv_row[x * 3 + 1];
            const int vv = hsv_row[x * 3 + 2];
            bool hit = false;
            bool in_window = false;
            if (lighting == StationLighting::Night) {
                hit = match_night_sand(hh, ss, vv, true);
                in_window = hit;
            } else {
                const bool match_day =
                    (hh >= light.task_day_h_lo && hh <= light.task_day_h_hi &&
                     ss >= kTaskDaySMin && ss <= light.task_day_s_max &&
                     vv >= light.task_day_v_min);
                if (lighting == StationLighting::Dusk) {
                    for (const auto& win : kSandDusk) {
                        if (hh >= win.h_lo && hh <= win.h_hi &&
                            ss >= win.s_lo && ss <= win.s_hi &&
                            vv >= win.v_min) {
                            hit = true;
                            break;
                        }
                    }
                    if (light.sun > 0.0 && match_day) hit = true;
                    if (match_night_sand(hh, ss, vv, false)) hit = true;
                    in_window = hit;
                    if (!hit && soil_sv.has_value()) {
                        const double soil_s = soil_sv->first;
                        const double soil_v = soil_sv->second;
                        const bool reddish = (hh <= kSandDuskGreyHLow || hh >= kSandDuskGreyHHigh ||
                                              ss <= kSandDuskGreySAnyH);
                        const bool paler = (static_cast<double>(ss) <= kSandDuskSoilSRatio * soil_s) ||
                                           (static_cast<double>(ss) <= soil_s &&
                                            static_cast<double>(vv) >= kSandDuskSoilVRatio * soil_v);
                        if (reddish && paler && vv >= kSandDuskGreyVMin && vv <= kSandDuskGreyVMax) {
                            hit = true;
                        }
                    }
                } else {
                    hit = match_day;
                    in_window = hit;
                }
            }
            if (hit) m_row[x] = 255;
            if (in_window) w_row[x] = 255;
        }
    }

    sand_mask = morph_open_binary(sand_mask.view(), 5);
    const std::size_t n = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    std::vector<std::uint8_t> visited(n, 0);
    std::vector<Point> comp;

    struct SideHit {
        bool found = false;
        double best_abs_along = 1e9;
        Point station_full{};
    };
    SideHit left_hit{};
    SideHit right_hit{};

    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const std::size_t idx = static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + x;
            if (!sand_mask.row(y)[x] || visited[idx]) continue;
            comp.clear();
            comp.push_back({x, y});
            visited[idx] = 1;
            int bx0 = x, bx1 = x, by0 = y, by1 = y;
            double sum_x = 0.0, sum_y = 0.0;
            double min_across = 1e9, max_across = -1e9;
            double min_along = 1e9, max_along = -1e9;
            int windowed_px = 0;
            std::vector<int> tinted_hues;

            for (std::size_t qi = 0; qi < comp.size(); ++qi) {
                const Point q = comp[qi];
                sum_x += q.x;
                sum_y += q.y;
                bx0 = std::min(bx0, q.x);
                bx1 = std::max(bx1, q.x);
                by0 = std::min(by0, q.y);
                by1 = std::max(by1, q.y);

                const double dx = static_cast<double>(q.x - feet_720.x);
                const double dy = static_cast<double>(q.y - feet_720.y);
                const double along = ux * dx + uy * dy;
                const double across = -uy * dx + ux * dy;
                min_along = std::min(min_along, along);
                max_along = std::max(max_along, along);
                min_across = std::min(min_across, across);
                max_across = std::max(max_across, across);

                if (windowed_mask.row(q.y)[q.x]) ++windowed_px;
                const auto* hsv_p = scene.roi_hsv_720.ptr(q.x, q.y);
                if (hsv_p[1] >= kTaskNightHueSMin) tinted_hues.push_back(hsv_p[0]);

                for (int dy8 = -1; dy8 <= 1; ++dy8) {
                    for (int dx8 = -1; dx8 <= 1; ++dx8) {
                        if (dx8 == 0 && dy8 == 0) continue;
                        const int nx = q.x + dx8;
                        const int ny = q.y + dy8;
                        if (nx < 0 || nx >= w || ny < 0 || ny >= h) continue;
                        const std::size_t ni = static_cast<std::size_t>(ny) * static_cast<std::size_t>(w) + nx;
                        if (!sand_mask.row(ny)[nx] || visited[ni]) continue;
                        visited[ni] = 1;
                        comp.push_back({nx, ny});
                    }
                }
            }

            const int area = static_cast<int>(comp.size());
            const int bw = bx1 - bx0 + 1;
            const int bh = by1 - by0 + 1;
            const double span_across = max_across - min_across + 1.0;
            const double span_along = max_along - min_along + 1.0;
            if (area < kTaskMinAreaPx720) continue;
            // 排斥大片沙滩或相邻拼接的长条沙土块，以及路旁松散杂色碎片（填充率过低）。
            if (bw > kTaskMaxBoxW720 || bh > kTaskMaxBoxH720 ||
                span_across > 135.0 || span_along > 115.0) {
                continue;
            }
            const double box_area = static_cast<double>(std::max(1, bw * bh));
            const double route_box_area = std::max(1.0, span_across * span_along);
            if (static_cast<double>(area) / box_area < 0.30 &&
                static_cast<double>(area) / route_box_area < 0.30) {
                continue;
            }

            // 夜间与黄昏冷灰广场/石砖排斥（对齐 tree_chopping_line.py:955-961）。
            if (lighting == StationLighting::Night || lighting == StationLighting::Dusk) {
                if (static_cast<int>(tinted_hues.size()) * 2 >= area) {
                    const int med_h = median_int(tinted_hues);
                    if (med_h >= kTaskNightCoolHMin && med_h <= kTaskNightCoolHMax) {
                        continue;
                    }
                }
                // PR #473 (b4c0a892) 黄昏石板路暗条窄条过滤（屏幕轴向与切线轴向双检）。
                if (lighting == StationLighting::Dusk) {
                    const bool screen_strip =
                        (static_cast<double>(bw) <= kTaskDuskStripMaxW &&
                         static_cast<double>(bh) >= kTaskDuskStripRatio * static_cast<double>(bw));
                    const bool route_strip =
                        (span_across <= kTaskDuskStripMaxW &&
                         span_along >= kTaskDuskStripRatio * span_across);
                    if ((screen_strip || route_strip) && windowed_px * 2 < area) {
                        continue;
                    }
                }
            }

            const double cx = sum_x / static_cast<double>(area);
            const double cy = sum_y / static_cast<double>(area);
            const double dx = cx - feet_720.x;
            const double dy = cy - feet_720.y;
            const double along = ux * dx + uy * dy;
            const double across = -uy * dx + ux * dy;
            // 站点须在脚下前后 42px、侧向 45..135px 区间内（约一格砖旁）。
            if (std::abs(along) > 42.0 || std::abs(across) < 45.0 || std::abs(across) > 135.0) {
                continue;
            }
            const Point station_full{
                scene.roi.x + px(cx * scene.sx),
                scene.roi.y + px(cy * scene.sy),
            };
            SideHit& bucket = (across < 0.0) ? left_hit : right_hit;
            if (!bucket.found || std::abs(along) < bucket.best_abs_along) {
                bucket.found = true;
                bucket.best_abs_along = std::abs(along);
                bucket.station_full = station_full;
            }
        }
    }

    if (left_hit.found && right_hit.found) {
        out.status = RouteStatus::Ambiguous;
        out.station_side = 0;
        out.station = {};
        return;
    }
    if (left_hit.found) {
        out.station_side = -1;
        out.station = left_hit.station_full;
    } else if (right_hit.found) {
        out.station_side = 1;
        out.station = right_hit.station_full;
    }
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

// 256-bin 直方图精确百分位（O(256)，避免对 13 万像素排序）。
double histogram_percentile_u8(const std::array<int, 256>& hist, int total, double pct) {
    if (total <= 0) {
        return 0.0;
    }
    const double clamped = std::clamp(pct, 0.0, 100.0);
    const double target = (clamped / 100.0) * static_cast<double>(total - 1);
    const int lo_idx = static_cast<int>(std::floor(target));
    const int hi_idx = static_cast<int>(std::ceil(target));
    const double frac = target - static_cast<double>(lo_idx);

    int acc = 0;
    int lo_val = 0;
    int hi_val = 0;
    bool got_lo = false;
    for (int v = 0; v < 256; ++v) {
        acc += hist[static_cast<std::size_t>(v)];
        if (!got_lo && acc > lo_idx) {
            lo_val = v;
            got_lo = true;
        }
        if (acc > hi_idx) {
            hi_val = v;
            break;
        }
    }
    return static_cast<double>(lo_val) + frac * static_cast<double>(hi_val - lo_val);
}

// 1D 单调双端队列滑动极值（replicate 边界，精确等价 OpenCV BORDER_REPLICATE 矩形形态学滤波）。
void sliding_extrema_1d(const std::uint8_t* src,
                        std::uint8_t* dst,
                        int n,
                        int radius,
                        bool take_max,
                        std::deque<int>& dq) {
    dq.clear();
    const auto better = [&](std::uint8_t a, std::uint8_t b) {
        return take_max ? (a >= b) : (a <= b);
    };
    const auto sample = [&](int idx) -> std::uint8_t {
        return src[std::clamp(idx, 0, n - 1)];
    };
    // 预填充窗口 [-radius .. radius-1]
    for (int i = -radius; i < radius; ++i) {
        const std::uint8_t v = sample(i);
        while (!dq.empty() && better(v, sample(dq.back()))) {
            dq.pop_back();
        }
        dq.push_back(i);
    }
    for (int x = 0; x < n; ++x) {
        const int r_idx = x + radius;
        const std::uint8_t v = sample(r_idx);
        while (!dq.empty() && better(v, sample(dq.back()))) {
            dq.pop_back();
        }
        dq.push_back(r_idx);
        while (!dq.empty() && dq.front() < x - radius) {
            dq.pop_front();
        }
        dst[x] = sample(dq.front());
    }
}

// 可分离 KxK 矩形灰度开运算（erode -> dilate），用于 15x15 L 通道白顶帽。
std::vector<std::uint8_t> morph_open_gray_rect(const std::vector<std::uint8_t>& src,
                                               int w,
                                               int h,
                                               int ksize) {
    const int radius = std::max(1, ksize / 2);
    const std::size_t n = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    std::vector<std::uint8_t> tmp(n, 0);
    std::vector<std::uint8_t> cur(n, 0);
    std::vector<std::uint8_t> col_in(static_cast<std::size_t>(h), 0);
    std::vector<std::uint8_t> col_out(static_cast<std::size_t>(h), 0);
    std::deque<int> dq;

    auto pass = [&](const std::vector<std::uint8_t>& in, std::vector<std::uint8_t>& out, bool take_max) {
        // 水平方向
        for (int y = 0; y < h; ++y) {
            const std::size_t off = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
            sliding_extrema_1d(in.data() + off, tmp.data() + off, w, radius, take_max, dq);
        }
        // 垂直方向
        for (int x = 0; x < w; ++x) {
            for (int y = 0; y < h; ++y) {
                col_in[static_cast<std::size_t>(y)] =
                    tmp[static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(x)];
            }
            sliding_extrema_1d(col_in.data(), col_out.data(), h, radius, take_max, dq);
            for (int y = 0; y < h; ++y) {
                out[static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(x)] =
                    col_out[static_cast<std::size_t>(y)];
            }
        }
    };

    pass(src, cur, /*take_max=*/false); // 灰度腐蚀
    std::vector<std::uint8_t> opened(n, 0);
    pass(cur, opened, /*take_max=*/true); // 灰度膨胀
    return opened;
}

Image morph_open_ellipse_binary(const ImageView& mask, int ksize) {
    const Image k = make_ellipse_kernel(ksize, ksize);
    const Image er = erode_binary(mask, k.view());
    return dilate_binary(er.view(), k.view());
}

Image morph_close_ellipse_binary(const ImageView& mask, int ksize) {
    const Image k = make_ellipse_kernel(ksize, ksize);
    const Image dl = dilate_binary(mask, k.view());
    return erode_binary(dl.view(), k.view());
}

Image align_binary_mask_nearest(const ImageView& mask, int dst_w, int dst_h) {
    if (mask.empty() || mask.channels() != 1 || dst_w <= 0 || dst_h <= 0) {
        return {};
    }
    Image out = (mask.width() == dst_w && mask.height() == dst_h)
                    ? Image::from_view(mask)
                    : resize(mask, dst_w, dst_h, InterpMode::Nearest);
    for (int y = 0; y < out.height(); ++y) {
        std::uint8_t* row = out.row(y);
        for (int x = 0; x < out.width(); ++x) {
            row[x] = (row[x] != 0) ? 255 : 0;
        }
    }
    return out;
}

void or_binary_mask_inplace(Image& dst, const ImageView& src) {
    if (dst.empty() || src.empty() || dst.channels() != 1 || src.channels() != 1 ||
        dst.width() != src.width() || dst.height() != src.height()) {
        return;
    }
    for (int y = 0; y < dst.height(); ++y) {
        std::uint8_t* drow = dst.row(y);
        const std::uint8_t* srow = src.row(y);
        for (int x = 0; x < dst.width(); ++x) {
            if (srow[x] != 0) {
                drow[x] = 255;
            }
        }
    }
}

void subtract_binary_mask_inplace(Image& dst, const ImageView& excl) {
    if (dst.empty() || excl.empty() || dst.channels() != 1 || excl.channels() != 1 ||
        dst.width() != excl.width() || dst.height() != excl.height()) {
        return;
    }
    for (int y = 0; y < dst.height(); ++y) {
        std::uint8_t* drow = dst.row(y);
        const std::uint8_t* erow = excl.row(y);
        for (int x = 0; x < dst.width(); ++x) {
            if (erow[x] != 0) {
                drow[x] = 0;
            }
        }
    }
}

constexpr int kSoilCvW = 480;
constexpr int kSoilCvH = 270;

struct CorridorRibbonParams {
    int sat_max = 124;
    int tophat_ksize = 19;
    int tophat_min = 15;
    double lum_delta = 18.0;
    double lum_floor = 78.0;
    int min_area = 50;
    int min_span = 15;
    double min_halo_soil_ratio = 0.26;
};

// 将 1280x720 基准像素面积阈值按当前掩膜总面积等比归一化（下限 1px），
// 确保 720P / 1080P (2.25x) / 1440P (4x) 与 480x288 (0.15x) 小图掩膜门控严格尺度一致。
int scale_mask_px_threshold_720(const ImageView& mask, int threshold_720) noexcept {
    if (mask.empty() || threshold_720 <= 0) {
        return std::max(1, threshold_720);
    }
    const double ratio =
        (static_cast<double>(mask.width()) * static_cast<double>(mask.height())) / (1280.0 * 720.0);
    return std::max(1, static_cast<int>(std::lround(static_cast<double>(threshold_720) * ratio)));
}

Image build_inland_valid_land_mask(int kW,
                                   int kH,
                                   int src_w,
                                   int src_h,
                                   const ImageView& water_mask,
                                   const CoordMapper* mapper,
                                   bool exclude_north_cliff,
                                   const ImageView& protected_soil = {}) {
    Image valid_land = build_hud_valid_mask_small(kW, kH, /*bazaar_layout=*/false, mapper);
    const double fx = static_cast<double>(kW) / static_cast<double>(std::max(1, src_w));
    const double fy = static_cast<double>(kH) / static_cast<double>(std::max(1, src_h));
    const Rect safe = mapper ? mapper->safe_rect().clamped(src_w, src_h) : Rect{0, 0, src_w, src_h};
    const double s = mapper ? std::max(0.25, mapper->scale()) : std::max(0.25, static_cast<double>(src_h) / 720.0);

    const int tr_x = std::clamp(static_cast<int>(std::lround((safe.right() - 180.0 * s) * fx)), 0, kW);
    const int tr_y = std::clamp(static_cast<int>(std::lround((safe.y + 150.0 * s) * fy)), 0, kH);
    const int edge_l = std::clamp(static_cast<int>(std::lround((safe.x + 12.0 * s) * fx)), 0, kW);
    const int edge_r = std::clamp(static_cast<int>(std::lround((safe.right() - 12.0 * s) * fx)), 0, kW);

    const Point feet_src = mapper ? route_feet(*mapper)
                                  : Point{src_w / 2, static_cast<int>(std::lround(420.0 * s))};
    const int pfx = static_cast<int>(std::lround(static_cast<double>(feet_src.x) * fx));
    const int pfy = static_cast<int>(std::lround(static_cast<double>(feet_src.y) * fy));
    const int px0 = std::clamp(pfx - static_cast<int>(std::lround(32.0 * s * fx)), 0, kW - 1);
    const int px1 = std::clamp(pfx + static_cast<int>(std::lround(32.0 * s * fx)), 0, kW - 1);
    const int py0 = std::clamp(pfy - static_cast<int>(std::lround(88.0 * s * fy)), 0, kH - 1);
    const int py1 = std::clamp(pfy + static_cast<int>(std::lround(14.0 * s * fy)), 0, kH - 1);

    for (int y = 0; y < kH; ++y) {
        std::uint8_t* vrow = valid_land.row(y);
        for (int x = 0; x < kW; ++x) {
            if (x < edge_l || x >= edge_r || (x >= tr_x && y < tr_y) ||
                (x >= px0 && x <= px1 && y >= py0 && y <= py1)) {
                vrow[x] = 0;
            }
        }
    }

    if (!water_mask.empty() && water_mask.channels() == 1) {
        const Image wm_b = build_soil_protected_water_mask(water_mask, protected_soil, kW, kH);
        const Image wm_dil = dilate_binary(wm_b.view(), make_ellipse_kernel(9, 9).view());
        const bool has_prot = !protected_soil.empty() && protected_soil.channels() == 1;
        const Image prot_s = has_prot ? align_binary_mask_nearest(protected_soil, kW, kH) : Image{};
        for (int y = 0; y < kH; ++y) {
            std::uint8_t* vrow = valid_land.row(y);
            const std::uint8_t* brow = wm_b.row(y);
            const std::uint8_t* drow = wm_dil.row(y);
            const std::uint8_t* prow = has_prot ? prot_s.row(y) : nullptr;
            const std::uint8_t* r6 = (exclude_north_cliff && y + 6 < kH) ? wm_b.row(y + 6) : nullptr;
            const std::uint8_t* r12 = (exclude_north_cliff && y + 12 < kH) ? wm_b.row(y + 12) : nullptr;
            const std::uint8_t* r16 = (exclude_north_cliff && y + 16 < kH) ? wm_b.row(y + 16) : nullptr;
            for (int x = 0; x < kW; ++x) {
                const bool cliff_n = (r6 != nullptr && r6[x] != 0) ||
                                     (r12 != nullptr && r12[x] != 0) ||
                                     (r16 != nullptr && r16[x] != 0);
                // 避免紧邻树冠误水区的 9x9 膨胀啃噬已确认耕土路面，直接开放水体仍严格屏蔽。
                const bool soil_shield = (prow != nullptr && prow[x] != 0 && brow[x] == 0);
                if (brow[x] != 0 || (drow[x] != 0 && !soil_shield) || cliff_n) {
                    vrow[x] = 0;
                }
            }
        }
    }
    return valid_land;
}

Image extract_thin_ribbons_in_corridor(const std::vector<std::uint8_t>& lab_l,
                                       const std::vector<std::uint8_t>& hsv_s,
                                       const ImageView& corridor,
                                       const ImageView& valid_land,
                                       const ImageView& soil_b,
                                       int kW,
                                       int kH,
                                       const CorridorRibbonParams& p) {
    const std::size_t n_pix = static_cast<std::size_t>(kW) * static_cast<std::size_t>(kH);
    Image empty_small(kW, kH, 1, 0);

    std::array<int, 256> hist_soil_l{};
    int soil_px = 0;
    for (int y = 0; y < kH; ++y) {
        const std::uint8_t* sb = soil_b.row(y);
        const std::size_t roff = static_cast<std::size_t>(y) * static_cast<std::size_t>(kW);
        for (int x = 0; x < kW; ++x) {
            if (sb[x] != 0) {
                ++hist_soil_l[lab_l[roff + static_cast<std::size_t>(x)]];
                ++soil_px;
            }
        }
    }
    if (soil_px < 120) {
        return empty_small;
    }
    // 45 百分位作为耕土亮度基线，防止嵌入白线像素抬高基线（对齐 #578）。
    const double soil_l_ref = histogram_percentile_u8(hist_soil_l, soil_px, 45.0);
    const std::vector<std::uint8_t> l_opened = morph_open_gray_rect(lab_l, kW, kH, p.tophat_ksize);
    const double l_floor = std::max(p.lum_floor, soil_l_ref + p.lum_delta);

    Image cand(kW, kH, 1, 0);
    for (int y = 0; y < kH; ++y) {
        const std::uint8_t* crow = corridor.row(y);
        const std::uint8_t* vrow = valid_land.row(y);
        std::uint8_t* out_r = cand.row(y);
        const std::size_t roff = static_cast<std::size_t>(y) * static_cast<std::size_t>(kW);
        for (int x = 0; x < kW; ++x) {
            if (crow[x] == 0 || vrow[x] == 0) continue;
            const std::size_t idx = roff + static_cast<std::size_t>(x);
            const int tophat = static_cast<int>(lab_l[idx]) - static_cast<int>(l_opened[idx]);
            if (tophat >= p.tophat_min &&
                static_cast<double>(lab_l[idx]) >= l_floor &&
                static_cast<int>(hsv_s[idx]) <= p.sat_max) {
                out_r[x] = 255;
            }
        }
    }

    cand = morph_open_ellipse_binary(cand.view(), 3);
    cand = morph_close_ellipse_binary(cand.view(), 3);

    Image inv_cand(kW, kH, 1, 0);
    for (int y = 0; y < kH; ++y) {
        const std::uint8_t* cr = cand.row(y);
        std::uint8_t* ir = inv_cand.row(y);
        for (int x = 0; x < kW; ++x) {
            ir[x] = (cr[x] == 0) ? 255 : 0;
        }
    }
    const std::vector<float> dist_l2 = compute_edt_l2(inv_cand.view());
    Image too_wide(kW, kH, 1, 0);
    bool has_too_wide = false;
    for (int y = 0; y < kH; ++y) {
        std::uint8_t* tw = too_wide.row(y);
        const std::size_t roff = static_cast<std::size_t>(y) * static_cast<std::size_t>(kW);
        for (int x = 0; x < kW; ++x) {
            if (cand.row(y)[x] != 0 && dist_l2[roff + static_cast<std::size_t>(x)] > 6.5f) {
                tw[x] = 255;
                has_too_wide = true;
            }
        }
    }
    if (has_too_wide) {
        const Image too_wide_dil = dilate_binary(too_wide.view(), make_ellipse_kernel(13, 13).view());
        subtract_binary_mask_inplace(cand, too_wide_dil.view());
    }

    std::vector<std::uint8_t> visited(n_pix, 0);
    std::vector<Point> comp;
    Image keep(kW, kH, 1, 0);
    const Image halo_kernel = make_ellipse_kernel(15, 15);

    for (int y = 0; y < kH; ++y) {
        for (int x = 0; x < kW; ++x) {
            const std::size_t start_idx =
                static_cast<std::size_t>(y) * static_cast<std::size_t>(kW) + static_cast<std::size_t>(x);
            if (cand.row(y)[x] == 0 || visited[start_idx] != 0) continue;
            comp.clear();
            comp.push_back({x, y});
            visited[start_idx] = 1;
            int x0 = x, x1 = x, y0 = y, y1 = y;
            for (std::size_t qi = 0; qi < comp.size(); ++qi) {
                const Point q = comp[qi];
                for (int dy = -1; dy <= 1; ++dy) {
                    const int ny = q.y + dy;
                    if (ny < 0 || ny >= kH) continue;
                    const std::uint8_t* cr = cand.row(ny);
                    for (int dx = -1; dx <= 1; ++dx) {
                        if (dx == 0 && dy == 0) continue;
                        const int nx = q.x + dx;
                        if (nx < 0 || nx >= kW) continue;
                        const std::size_t ni =
                            static_cast<std::size_t>(ny) * static_cast<std::size_t>(kW) + static_cast<std::size_t>(nx);
                        if (cr[nx] == 0 || visited[ni] != 0) continue;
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
            if (area < p.min_area || std::max(bw, bh) < p.min_span) continue;
            const double fill_ratio = static_cast<double>(area) / static_cast<double>(std::max(1, bw * bh));
            if (fill_ratio > 0.68 && std::min(bw, bh) > 14) continue;

            const int lx0 = std::max(0, x0 - 7);
            const int ly0 = std::max(0, y0 - 7);
            const int lx1 = std::min(kW - 1, x1 + 7);
            const int ly1 = std::min(kH - 1, y1 + 7);
            const int lw = lx1 - lx0 + 1;
            const int lh = ly1 - ly0 + 1;
            Image local_comp(lw, lh, 1, 0);
            for (const Point& pt : comp) {
                local_comp.row(pt.y - ly0)[pt.x - lx0] = 255;
            }
            const Image local_dil = dilate_binary(local_comp.view(), halo_kernel.view());
            int halo_total = 0;
            int halo_soil = 0;
            for (int yy = 0; yy < lh; ++yy) {
                const std::uint8_t* dr = local_dil.row(yy);
                const std::uint8_t* lr = local_comp.row(yy);
                const std::uint8_t* sbr = soil_b.row(ly0 + yy);
                for (int xx = 0; xx < lw; ++xx) {
                    if (dr[xx] != 0 && lr[xx] == 0) {
                        ++halo_total;
                        if (sbr[lx0 + xx] != 0) {
                            ++halo_soil;
                        }
                    }
                }
            }
            if (halo_total > 0 &&
                static_cast<double>(halo_soil) / static_cast<double>(halo_total) < p.min_halo_soil_ratio) {
                continue;
            }
            for (const Point& pt : comp) {
                keep.row(pt.y)[pt.x] = 255;
            }
        }
    }
    return keep;
}

} // namespace

Point route_feet(const CoordMapper& mapper) {
    return mapper.has_point("route_feet") ? mapper.point("route_feet")
                                          : mapper.map_point({Anchor::Center, 0, 60});
}

Image extract_soil_guided_white_line(const ImageView& bgr_frame,
                                     const ImageView& soil_mask,
                                     const ImageView& water_mask,
                                     const ImageView& seed_line_mask,
                                     const CoordMapper* mapper) {
    if (bgr_frame.empty() || bgr_frame.channels() < 3 || soil_mask.empty() || soil_mask.channels() != 1) {
        return {};
    }
    const int src_w = bgr_frame.width();
    const int src_h = bgr_frame.height();
    Image empty_out(src_w, src_h, 1, 0);

    const Image bgr24 = to_bgr24(bgr_frame);
    const Image small = (src_w == kSoilCvW && src_h == kSoilCvH)
                            ? bgr24.clone()
                            : resize(bgr24.view(), kSoilCvW, kSoilCvH, InterpMode::Area);
    if (small.empty()) {
        return empty_out;
    }

    const Image valid_land = build_inland_valid_land_mask(
        kSoilCvW, kSoilCvH, src_w, src_h, water_mask, mapper, /*exclude_north_cliff=*/false, soil_mask);
    const Image sm = align_binary_mask_nearest(soil_mask, kSoilCvW, kSoilCvH);

    Image soil_u8(kSoilCvW, kSoilCvH, 1, 0);
    int soil_valid_px = 0;
    for (int y = 0; y < kSoilCvH; ++y) {
        const std::uint8_t* sr = sm.row(y);
        const std::uint8_t* vr = valid_land.row(y);
        std::uint8_t* dr = soil_u8.row(y);
        for (int x = 0; x < kSoilCvW; ++x) {
            if (sr[x] != 0 && vr[x] != 0) {
                dr[x] = 255;
                ++soil_valid_px;
            }
        }
    }
    if (soil_valid_px < 260) {
        return empty_out;
    }

    Image road_seed = soil_u8.clone();
    if (!seed_line_mask.empty() && seed_line_mask.channels() == 1) {
        const Image lm = align_binary_mask_nearest(seed_line_mask, kSoilCvW, kSoilCvH);
        for (int y = 0; y < kSoilCvH; ++y) {
            const std::uint8_t* lr = lm.row(y);
            const std::uint8_t* vr = valid_land.row(y);
            std::uint8_t* rr = road_seed.row(y);
            for (int x = 0; x < kSoilCvW; ++x) {
                if (lr[x] != 0 && vr[x] != 0) {
                    rr[x] = 255;
                }
            }
        }
    }
    const Image soil_closed = morph_close_ellipse_binary(road_seed.view(), 23);
    Image corridor(kSoilCvW, kSoilCvH, 1, 0);
    for (int y = 0; y < kSoilCvH; ++y) {
        const std::uint8_t* sc = soil_closed.row(y);
        const std::uint8_t* vr = valid_land.row(y);
        std::uint8_t* cr = corridor.row(y);
        for (int x = 0; x < kSoilCvW; ++x) {
            if (sc[x] != 0 && vr[x] != 0) {
                cr[x] = 255;
            }
        }
    }

    const std::size_t n_pix = static_cast<std::size_t>(kSoilCvW) * static_cast<std::size_t>(kSoilCvH);
    std::vector<std::uint8_t> lab_l(n_pix, 0);
    std::vector<std::uint8_t> hsv_s(n_pix, 0);
    for (int y = 0; y < kSoilCvH; ++y) {
        const std::uint8_t* brow = small.row(y);
        const std::size_t roff = static_cast<std::size_t>(y) * static_cast<std::size_t>(kSoilCvW);
        for (int x = 0; x < kSoilCvW; ++x) {
            const std::uint8_t b = brow[x * 3 + 0];
            const std::uint8_t g = brow[x * 3 + 1];
            const std::uint8_t r = brow[x * 3 + 2];
            double lc = 0.0, ac = 0.0, bc = 0.0;
            bgr_to_lab_pixel(b, g, r, lc, ac, bc);
            std::uint8_t hh = 0, ss = 0, vv = 0;
            bgr_to_hsv_pixel(b, g, r, hh, ss, vv);
            const std::size_t idx = roff + static_cast<std::size_t>(x);
            lab_l[idx] = static_cast<std::uint8_t>(std::clamp(static_cast<int>(std::lround(lc * 2.55)), 0, 255));
            hsv_s[idx] = ss;
        }
    }

    CorridorRibbonParams params{};
    params.sat_max = 134;
    params.tophat_ksize = 19;
    params.tophat_min = 22;
    params.lum_delta = 24.0;
    params.lum_floor = 80.0;
    params.min_area = 42;
    params.min_span = 15;
    params.min_halo_soil_ratio = 0.30;

    const Image keep = extract_thin_ribbons_in_corridor(
        lab_l, hsv_s, corridor.view(), valid_land.view(), soil_u8.view(), kSoilCvW, kSoilCvH, params);
    if (count_nonzero(keep.view()) == 0) {
        return empty_out;
    }
    return (src_w == kSoilCvW && src_h == kSoilCvH)
               ? keep
               : resize(keep.view(), src_w, src_h, InterpMode::Nearest);
}

Image extract_soil_sandwich_white_line(const ImageView& bgr_frame,
                                       const ImageView& water_mask,
                                       const CoordMapper* mapper,
                                       const ImageView& soil_mask) {
    if (bgr_frame.empty() || bgr_frame.channels() < 3) {
        return {};
    }
    if (!soil_mask.empty() && soil_mask.channels() == 1 &&
        count_nonzero(soil_mask) >= scale_mask_px_threshold_720(soil_mask, 1200)) {
        return extract_soil_guided_white_line(bgr_frame, soil_mask, water_mask, {}, mapper);
    }

    const int src_w = bgr_frame.width();
    const int src_h = bgr_frame.height();
    Image empty_out(src_w, src_h, 1, 0);

    const Image bgr24 = to_bgr24(bgr_frame);
    const Image small = resize(bgr24.view(), kSoilCvW, kSoilCvH, InterpMode::Area);
    if (small.empty()) {
        return empty_out;
    }

    const Image valid_land = build_inland_valid_land_mask(
        kSoilCvW, kSoilCvH, src_w, src_h, water_mask, mapper, /*exclude_north_cliff=*/true);
    const int valid_count = count_nonzero(valid_land.view());
    if (valid_count < 3800) {
        return empty_out;
    }

    const std::size_t n_pix = static_cast<std::size_t>(kSoilCvW) * static_cast<std::size_t>(kSoilCvH);
    std::vector<std::uint8_t> lab_l(n_pix, 0);
    std::vector<std::uint8_t> lab_a(n_pix, 128);
    std::vector<std::uint8_t> hsv_s(n_pix, 0);
    std::array<int, 256> hist_l{};
    std::array<int, 256> hist_a{};

    for (int y = 0; y < kSoilCvH; ++y) {
        const std::uint8_t* brow = small.row(y);
        const std::uint8_t* vrow = valid_land.row(y);
        const std::size_t roff = static_cast<std::size_t>(y) * static_cast<std::size_t>(kSoilCvW);
        for (int x = 0; x < kSoilCvW; ++x) {
            const std::uint8_t b = brow[x * 3 + 0];
            const std::uint8_t g = brow[x * 3 + 1];
            const std::uint8_t r = brow[x * 3 + 2];
            double lc = 0.0, ac = 0.0, bc = 0.0;
            bgr_to_lab_pixel(b, g, r, lc, ac, bc);
            const auto lu = static_cast<std::uint8_t>(std::clamp(static_cast<int>(std::lround(lc * 2.55)), 0, 255));
            const auto au = static_cast<std::uint8_t>(std::clamp(static_cast<int>(std::lround(ac + 128.0)), 0, 255));
            std::uint8_t hh = 0, ss = 0, vv = 0;
            bgr_to_hsv_pixel(b, g, r, hh, ss, vv);
            const std::size_t idx = roff + static_cast<std::size_t>(x);
            lab_l[idx] = lu;
            lab_a[idx] = au;
            hsv_s[idx] = ss;
            if (vrow[x] != 0) {
                ++hist_l[lu];
                ++hist_a[au];
            }
        }
    }

    // 对齐 #578：改用 22 百分位（而非 42 百分位），避免大水面帧中耕土占比高而拉偏草地基线。
    const double grass_a = histogram_percentile_u8(hist_a, valid_count, 22.0);
    const double l_p88 = histogram_percentile_u8(hist_l, valid_count, 88.0);
    if (l_p88 < 20.0) {
        return empty_out;
    }
    const double soil_a_margin = (l_p88 < 145.0) ? 9.0 : 11.5;
    const double soil_a_thr = grass_a + soil_a_margin;

    Image soil_raw(kSoilCvW, kSoilCvH, 1, 0);
    for (int y = 0; y < kSoilCvH; ++y) {
        const std::uint8_t* vrow = valid_land.row(y);
        std::uint8_t* srow = soil_raw.row(y);
        const std::size_t roff = static_cast<std::size_t>(y) * static_cast<std::size_t>(kSoilCvW);
        for (int x = 0; x < kSoilCvW; ++x) {
            if (vrow[x] == 0) continue;
            const std::size_t idx = roff + static_cast<std::size_t>(x);
            if (static_cast<double>(lab_a[idx]) >= soil_a_thr && static_cast<double>(lab_l[idx]) <= l_p88) {
                srow[x] = 255;
            }
        }
    }

    const Image soil_opened = morph_open_ellipse_binary(soil_raw.view(), 3);
    const Image soil_closed = morph_close_ellipse_binary(soil_opened.view(), 7);
    const Image soil_b = filter_components_by_area(soil_closed.view(), 200);
    if (count_nonzero(soil_b.view()) < 350) {
        return empty_out;
    }

    Image sandwich(kSoilCvW, kSoilCvH, 1, 0);
    static constexpr int kSteps[3] = {6, 9, 12};
    static constexpr int kDiagSteps[3] = {4, 6, 9};
    for (int y = 0; y < kSoilCvH; ++y) {
        std::uint8_t* sw_row = sandwich.row(y);
        for (int x = 0; x < kSoilCvW; ++x) {
            bool hit = false;
            for (int s_idx = 0; s_idx < 3 && !hit; ++s_idx) {
                const int d = kSteps[s_idx];
                const int dd = kDiagSteps[s_idx];
                if (x >= d && x + d < kSoilCvW &&
                    soil_b.row(y)[x - d] != 0 && soil_b.row(y)[x + d] != 0) {
                    hit = true;
                } else if (y >= d && y + d < kSoilCvH &&
                           soil_b.row(y - d)[x] != 0 && soil_b.row(y + d)[x] != 0) {
                    hit = true;
                } else if (x >= dd && x + dd < kSoilCvW && y >= dd && y + dd < kSoilCvH) {
                    if ((soil_b.row(y - dd)[x - dd] != 0 && soil_b.row(y + dd)[x + dd] != 0) ||
                        (soil_b.row(y - dd)[x + dd] != 0 && soil_b.row(y + dd)[x - dd] != 0)) {
                        hit = true;
                    }
                }
            }
            if (hit) {
                sw_row[x] = 255;
            }
        }
    }

    const Image soil_dil = dilate_binary(soil_b.view(), make_ellipse_kernel(9, 9).view());
    for (int y = 0; y < kSoilCvH; ++y) {
        if (y >= 14 && y < kSoilCvH - 14) continue;
        std::uint8_t* sw_row = sandwich.row(y);
        const std::uint8_t* sd_row = soil_dil.row(y);
        for (int x = 0; x < kSoilCvW; ++x) {
            if (sd_row[x] != 0) {
                sw_row[x] = 255;
            }
        }
    }
    const Image corridor = dilate_binary(sandwich.view(), make_ellipse_kernel(3, 3).view());

    CorridorRibbonParams params{};
    params.sat_max = 124;
    params.tophat_ksize = 19;
    params.tophat_min = 15;
    params.lum_delta = 18.0;
    params.lum_floor = 78.0;
    params.min_area = 50;
    params.min_span = 15;
    params.min_halo_soil_ratio = 0.26;

    const Image keep = extract_thin_ribbons_in_corridor(
        lab_l, hsv_s, corridor.view(), valid_land.view(), soil_b.view(), kSoilCvW, kSoilCvH, params);
    if (count_nonzero(keep.view()) == 0) {
        return empty_out;
    }
    return resize(keep.view(), src_w, src_h, InterpMode::Nearest);
}

Image gate_cv_components_by_neural_seed(const ImageView& wl_cv,
                                        const ImageView& wl_nn) {
    if (wl_cv.empty() || wl_cv.channels() != 1) {
        return {};
    }
    if (count_nonzero(wl_cv) == 0 || wl_nn.empty() || wl_nn.channels() != 1 ||
        count_nonzero(wl_nn) < scale_mask_px_threshold_720(wl_nn, 200)) {
        return Image::from_view(wl_cv);
    }

    const int src_w = wl_cv.width();
    const int src_h = wl_cv.height();
    const Image cv_s = align_binary_mask_nearest(wl_cv, kSoilCvW, kSoilCvH);
    const Image nn_s = align_binary_mask_nearest(wl_nn, kSoilCvW, kSoilCvH);
    const Image halo = dilate_binary(nn_s.view(), make_ellipse_kernel(33, 33).view());

    const std::size_t n_pix = static_cast<std::size_t>(kSoilCvW) * static_cast<std::size_t>(kSoilCvH);
    std::vector<std::uint8_t> visited(n_pix, 0);
    std::vector<Point> comp;
    Image kept(kSoilCvW, kSoilCvH, 1, 0);

    for (int y = 0; y < kSoilCvH; ++y) {
        for (int x = 0; x < kSoilCvW; ++x) {
            const std::size_t idx =
                static_cast<std::size_t>(y) * static_cast<std::size_t>(kSoilCvW) + static_cast<std::size_t>(x);
            if (cv_s.row(y)[x] == 0 || visited[idx] != 0) continue;
            comp.clear();
            comp.push_back({x, y});
            visited[idx] = 1;
            bool touches_halo = (halo.row(y)[x] != 0);
            for (std::size_t qi = 0; qi < comp.size(); ++qi) {
                const Point q = comp[qi];
                for (int dy = -1; dy <= 1; ++dy) {
                    const int ny = q.y + dy;
                    if (ny < 0 || ny >= kSoilCvH) continue;
                    const std::uint8_t* cr = cv_s.row(ny);
                    const std::uint8_t* hr = halo.row(ny);
                    for (int dx = -1; dx <= 1; ++dx) {
                        if (dx == 0 && dy == 0) continue;
                        const int nx = q.x + dx;
                        if (nx < 0 || nx >= kSoilCvW) continue;
                        const std::size_t ni =
                            static_cast<std::size_t>(ny) * static_cast<std::size_t>(kSoilCvW) + static_cast<std::size_t>(nx);
                        if (cr[nx] == 0 || visited[ni] != 0) continue;
                        visited[ni] = 1;
                        if (hr[nx] != 0) touches_halo = true;
                        comp.push_back({nx, ny});
                    }
                }
            }
            if (touches_halo) {
                for (const Point& pt : comp) {
                    kept.row(pt.y)[pt.x] = 255;
                }
            }
        }
    }
    return (src_w == kSoilCvW && src_h == kSoilCvH)
               ? kept
               : resize(kept.view(), src_w, src_h, InterpMode::Nearest);
}

Image fuse_inland_white_line_mask(const ImageView& bgr_frame,
                                  const ImageView& neural_white_line_mask,
                                  const ImageView& water_mask,
                                  const CoordMapper* mapper,
                                  bool include_soil_sandwich,
                                  const ImageView& neural_soil_mask) {
    if (bgr_frame.empty() || bgr_frame.channels() < 3) {
        return {};
    }
    const int w = bgr_frame.width();
    const int h = bgr_frame.height();
    Image wl_full(w, h, 1, 0);

    const bool has_nn_wl_plane = (!neural_white_line_mask.empty() && neural_white_line_mask.channels() == 1);
    const bool has_nn_soil_plane = (!neural_soil_mask.empty() && neural_soil_mask.channels() == 1);
    // 高耕土置信走廊免受深色树冠误水擦除，无耕土支撑的开放水域反光与白波仍 100% 擦除。
    const Image effective_wa = (!water_mask.empty() && water_mask.channels() == 1)
                                   ? build_soil_protected_water_mask(water_mask, neural_soil_mask, w, h)
                                   : Image{};
    Image aligned_nn;
    int nn_wl_px = 0;
    if (has_nn_wl_plane) {
        aligned_nn = align_binary_mask_nearest(neural_white_line_mask, w, h);
        if (!effective_wa.empty()) {
            subtract_binary_mask_inplace(aligned_nn, effective_wa.view());
        }
        nn_wl_px = count_nonzero(aligned_nn.view());
        or_binary_mask_inplace(wl_full, aligned_nn.view());
    }

    if (include_soil_sandwich) {
        const int min_nn_seed = scale_mask_px_threshold_720(wl_full.view(), 200);
        Image wl_cv;
        if (has_nn_soil_plane) {
            const int soil_px = count_nonzero(neural_soil_mask);
            // 神经白线零响应时要求更强耕土面积 (>=3500@720p) 才启动亮脊提取，按掩膜总面积归一化防跨分辨率漂移。
            const int min_soil_720 = (nn_wl_px >= min_nn_seed) ? 1200 : 3500;
            const int min_soil = scale_mask_px_threshold_720(neural_soil_mask, min_soil_720);
            if (soil_px >= min_soil) {
                wl_cv = extract_soil_guided_white_line(
                    bgr_frame, neural_soil_mask, effective_wa.view(), aligned_nn.view(), mapper);
            }
        } else if (!has_nn_wl_plane || nn_wl_px >= min_nn_seed) {
            wl_cv = extract_soil_sandwich_white_line(bgr_frame, effective_wa.view(), mapper);
        }
        if (!wl_cv.empty() && count_nonzero(wl_cv.view()) > 0) {
            if (has_nn_wl_plane && nn_wl_px >= min_nn_seed) {
                wl_cv = gate_cv_components_by_neural_seed(wl_cv.view(), aligned_nn.view());
            }
            if (!wl_cv.empty() && count_nonzero(wl_cv.view()) > 0) {
                or_binary_mask_inplace(wl_full, wl_cv.view());
            }
        }
    }
    if (!effective_wa.empty()) {
        // 擦除无耕土支撑水域内的水面亮波、反光与白色瞄准圈，保护高耕土置信路面上的白线。
        subtract_binary_mask_inplace(wl_full, effective_wa.view());
    }
    return wl_full;
}

std::optional<OfftrackReacquirePlan> check_offtrack_reacquire(const ImageView& line_mask,
                                                              Point feet,
                                                              double scale,
                                                              double heading,
                                                              int preferred_side_sign,
                                                              const CoordMapper* mapper) {
    if (line_mask.empty() || line_mask.channels() != 1 || !std::isfinite(scale) || scale <= 0.0 ||
        !std::isfinite(heading)) {
        return std::nullopt;
    }
    const int src_w = line_mask.width();
    const int src_h = line_mask.height();
    const int grid_step = std::max(1, static_cast<int>(std::lround(4.0 * scale)));
    const int sw = std::max(16, src_w / grid_step);
    const int sh = std::max(16, src_h / grid_step);
    const double cell_to_720 = static_cast<double>(grid_step) / scale;

    Image ribbon = align_binary_mask_nearest(line_mask, sw, sh);
    // 屏蔽 HUD 四周边缘与角色躯干，防止人物白衣/UI 干扰脱线重获。
    const Rect safe = mapper ? mapper->safe_rect().clamped(src_w, src_h) : Rect{0, 0, src_w, src_h};
    const int hl = std::clamp((safe.x + px(safe.w * 0.05)) / grid_step, 0, sw);
    const int hr = std::clamp((safe.right() - px(safe.w * 0.06)) / grid_step, hl, sw);
    const int ht = std::clamp((safe.y + px(safe.h * 0.06)) / grid_step, 0, sh);
    const int hb = std::clamp((safe.bottom() - px(safe.h * 0.04)) / grid_step, ht, sh);
    const int px_s = std::clamp(feet.x / grid_step, 0, sw - 1);
    const int py_s = std::clamp(feet.y / grid_step, 0, sh - 1);
    const int bx0 = std::clamp(px_s - std::max(2, static_cast<int>(std::lround(28.0 / cell_to_720))), 0, sw - 1);
    const int bx1 = std::clamp(px_s + std::max(2, static_cast<int>(std::lround(28.0 / cell_to_720))), 0, sw - 1);
    const int by0 = std::clamp(py_s - std::max(4, static_cast<int>(std::lround(72.0 / cell_to_720))), 0, sh - 1);
    const int by1 = std::clamp(py_s + std::max(1, static_cast<int>(std::lround(12.0 / cell_to_720))), 0, sh - 1);
    for (int y = 0; y < sh; ++y) {
        std::uint8_t* row = ribbon.row(y);
        if (y < ht || y >= hb) {
            std::fill_n(row, sw, std::uint8_t{0});
            continue;
        }
        for (int x = 0; x < sw; ++x) {
            if (x < hl || x >= hr || (x >= bx0 && x <= bx1 && y >= by0 && y <= by1)) {
                row[x] = 0;
            }
        }
    }

    const std::size_t n_cells = static_cast<std::size_t>(sw) * static_cast<std::size_t>(sh);
    std::vector<std::uint8_t> visited(n_cells, 0);
    std::vector<Point> comp;

    bool found_best = false;
    double best_dmin_720 = std::numeric_limits<double>::infinity();
    OfftrackReacquirePlan best_plan{};

    for (int y = ht; y < hb; ++y) {
        for (int x = hl; x < hr; ++x) {
            const std::size_t idx = static_cast<std::size_t>(y) * static_cast<std::size_t>(sw) + static_cast<std::size_t>(x);
            if (ribbon.row(y)[x] == 0 || visited[idx] != 0) continue;
            comp.clear();
            comp.push_back({x, y});
            visited[idx] = 1;
            int x0 = x, x1 = x, y0 = y, y1 = y;
            for (std::size_t qi = 0; qi < comp.size(); ++qi) {
                const Point q = comp[qi];
                for (int dy = -1; dy <= 1; ++dy) {
                    const int ny = q.y + dy;
                    if (ny < ht || ny >= hb) continue;
                    const std::uint8_t* rr = ribbon.row(ny);
                    for (int dx = -1; dx <= 1; ++dx) {
                        if (dx == 0 && dy == 0) continue;
                        const int nx = q.x + dx;
                        if (nx < hl || nx >= hr) continue;
                        const std::size_t ni =
                            static_cast<std::size_t>(ny) * static_cast<std::size_t>(sw) + static_cast<std::size_t>(nx);
                        if (rr[nx] == 0 || visited[ni] != 0) continue;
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
            const double bw_720 = static_cast<double>(x1 - x0 + 1) * cell_to_720;
            const double bh_720 = static_cast<double>(y1 - y0 + 1) * cell_to_720;
            const double span_720 = std::hypot(bw_720, bh_720);
            if (area < 18 || span_720 < 100.0) {
                continue;
            }
            double dmin_720 = std::numeric_limits<double>::infinity();
            Point nearest_cell{};
            int left_count = 0;
            int right_count = 0;
            for (const Point& pt : comp) {
                const double d = std::hypot(static_cast<double>(pt.x - px_s) * cell_to_720,
                                            static_cast<double>(pt.y - py_s) * cell_to_720);
                if (d < dmin_720) {
                    dmin_720 = d;
                    nearest_cell = pt;
                }
                if (pt.x < px_s - 4) ++left_count;
                if (pt.x > px_s + 4) ++right_count;
            }
            if (dmin_720 > 280.0) {
                continue;
            }
            // 对齐 #578：严格拒收脚下窄直尾（dmin < 85px 或横向宽度 < 180px），仅在真正拐弯冲出草地时重获。
            if (dmin_720 < 85.0 || bw_720 < 180.0) {
                continue;
            }
            int sign = 1;
            const int sx_px = nearest_cell.x * grid_step;
            const int sy_px = nearest_cell.y * grid_step;
            if (preferred_side_sign < 0 && left_count >= 6) {
                sign = -1;
            } else if (preferred_side_sign > 0 && right_count >= 6) {
                sign = 1;
            } else if (std::abs(right_count - left_count) >= 4) {
                sign = (right_count > left_count) ? 1 : -1;
            } else {
                sign = (sx_px >= feet.x) ? 1 : -1;
            }
            if (!found_best || dmin_720 < best_dmin_720) {
                found_best = true;
                best_dmin_720 = dmin_720;
                best_plan.found = true;
                best_plan.at_dead_end = false;
                best_plan.side_sign = sign;
                best_plan.bearing_deg = static_cast<double>(sign) * 95.0;
                best_plan.dist_to_line_px = dmin_720 * scale;
                best_plan.reach_px = std::min(span_720, 200.0) * scale;
                best_plan.seed_xy = {sx_px, sy_px};
                best_plan.target_xy = {
                    std::clamp(feet.x + static_cast<int>(std::lround(sign * 180.0 * scale)), 0, src_w - 1),
                    sy_px,
                };
                // 屏幕坐标系 +Y 向下：朝目标弯臂种子点行进以便重回白线。
                best_plan.angle = angle(feet, best_plan.seed_xy);
            }
        }
    }
    if (!found_best) {
        return std::nullopt;
    }
    return best_plan;
}

LineObservation observe_route(const ImageView& frame,
                              const CoordMapper& mapper,
                              double heading,
                              std::string_view material,
                              std::string_view custom_hsv,
                              int server_minute,
                              int sunrise,
                              int sunset,
                              bool wood_stations,
                              bool returning,
                              const ImageView& neural_white_line_mask,
                              const ImageView& water_mask,
                              const ImageView& neural_soil_mask,
                              bool prefer_neural_white_line) {
    LineObservation out{};
    if (frame.empty() || frame.channels() < 3 || frame.width() != mapper.frame_width() ||
        frame.height() != mapper.frame_height() || !std::isfinite(heading)) {
        return out;
    }
    out.feet = route_feet(mapper);
    const double scale = mapper.safe_rect().h / 720.0;
    const Rect safe = mapper.safe_rect();
    const int r = px(205.0 * scale);
    const int x0 = std::max(safe.x, out.feet.x - r);
    const int y0 = std::max(safe.y, out.feet.y - r);
    const Rect roi{x0,
                   y0,
                   std::min(safe.right(), out.feet.x + r) - x0,
                   std::min(safe.bottom(), out.feet.y + r) - y0};
    if (r < 40 || roi.empty() || roi.clamped(frame.width(), frame.height()) != roi) {
        return out;
    }

    const LineLight light = LineLight::from_clock(server_minute, sunrise, sunset);
    const bool painted = (material == "white_line");
    WhiteLineScene painted_scene{};
    Image line;
    if (painted) {
        const bool has_neural_wl = !neural_white_line_mask.empty() && neural_white_line_mask.channels() == 1;
        const bool has_neural_soil = !neural_soil_mask.empty() && neural_soil_mask.channels() == 1;
        if (prefer_neural_white_line && (has_neural_wl || has_neural_soil)) {
            // 统一接入全时段白线感知（White-Patch 归一化 + 局部 Z-score 亮脊 + AI 语义与耕土种子门控），
            // 让白线鱼塘 / 白线砍树 / 白线采花全部共享同一套早晨/白天/黄昏/夜晚全时段自适应掩膜，彻底摆脱时钟阈值。
            line = nav::fuse_all_day_white_line_mask(
                frame, neural_white_line_mask, water_mask, &mapper, neural_soil_mask);
            // 4 类模型与耕土引导掩膜均会将角色身体判为 background，从而在脚下沿 heading 方向切出约 60–110px 断口；
            // 仅当脚下被遮挡且前/后两侧沿航向走廊内均存在可靠白线端点（排除真死路与脱线）时，按无水线段桥接该人体遮挡断口。
            if (!line.empty()) {
                const int lw = line.width();
                const int lh = line.height();
                const int foot_r = std::max(4, px(16.0 * scale));
                int foot_px = 0;
                for (int y = std::max(roi.y, out.feet.y - foot_r);
                     y < std::min(roi.bottom(), out.feet.y + foot_r + 1); ++y) {
                    const std::uint8_t* lrow = line.row(y);
                    for (int x = std::max(roi.x, out.feet.x - foot_r);
                         x < std::min(roi.right(), out.feet.x + foot_r + 1); ++x) {
                        if (lrow[x] != 0) ++foot_px;
                    }
                }
                // 宽帽/披风/长裙经常在脚底仍露出一截白线 (foot_px >= 6) 时，把脚前 18..64px 的躯干/帽檐段彻底遮断，
                // 导致前后两段白线断开、Track 只能连到脚后段而误报 Lost；同步检测脚前躯干走廊断口。
                const double ux = std::cos(heading);
                const double uy = std::sin(heading);
                int torso_px = 0;
                if (foot_px >= 6) {
                    const double torso_along_min = 18.0 * scale;
                    const double torso_along_max = 64.0 * scale;
                    const double torso_across_max = 28.0 * scale;
                    const int scan_r = px(72.0 * scale);
                    for (int y = std::max(roi.y, out.feet.y - scan_r);
                         y < std::min(roi.bottom(), out.feet.y + scan_r + 1); ++y) {
                        const std::uint8_t* lrow = line.row(y);
                        const double dy = static_cast<double>(y - out.feet.y);
                        for (int x = std::max(roi.x, out.feet.x - scan_r);
                             x < std::min(roi.right(), out.feet.x + scan_r + 1); ++x) {
                            if (lrow[x] == 0) continue;
                            const double dx = static_cast<double>(x - out.feet.x);
                            const double along = ux * dx + uy * dy;
                            if (along < torso_along_min || along > torso_along_max) continue;
                            const double across = std::abs(-uy * dx + ux * dy);
                            if (across <= torso_across_max) {
                                ++torso_px;
                            }
                        }
                    }
                }
                if (foot_px < 6 || torso_px < 6) {
                    // 适配宽帽/披风/长裙等长服饰遮挡（实机可达 ~180px）：放宽前后搜索与桥接总跨距，
                    // 同时严格施加 across <= 68px、foot_to_bridge <= 36px 与共线航向角 <= 0.58 rad，
                    // 并禁止跨开放水域桥接，绝不误桥到对面平行白线或真死路。
                    const double max_across = 68.0 * scale;
                    const double min_ahead = (foot_px < 6) ? (16.0 * scale) : (64.0 * scale);
                    const double max_ahead = 140.0 * scale;
                    const double min_behind = (foot_px < 6) ? (8.0 * scale) : (-12.0 * scale);
                    const double max_behind = 100.0 * scale;
                    const double max_bridge_span = 210.0 * scale;
                    const double max_foot_to_bridge = 36.0 * scale;
                    constexpr double kMaxBridgeAngleDiffRad = 0.58;
                    bool has_ahead = false;
                    bool has_behind = false;
                    double best_ahead_score = 1e9;
                    double best_behind_score = 1e9;
                    Point ahead_pt{};
                    Point behind_pt{};
                    for (int y = roi.y; y < roi.bottom(); ++y) {
                        const std::uint8_t* lrow = line.row(y);
                        const double dy = static_cast<double>(y - out.feet.y);
                        for (int x = roi.x; x < roi.right(); ++x) {
                            if (lrow[x] == 0) continue;
                            const double dx = static_cast<double>(x - out.feet.x);
                            const double signed_across = -uy * dx + ux * dy;
                            const double across = std::abs(signed_across);
                            if (across > max_across) continue;
                            const double along = ux * dx + uy * dy;
                            const double d = std::hypot(dx, dy);
                            const double score = d + 1.5 * across;
                            if (along >= min_ahead && along <= max_ahead && score < best_ahead_score) {
                                best_ahead_score = score;
                                ahead_pt = {x, y};
                                has_ahead = true;
                            } else if (along <= -min_behind && along >= -max_behind && score < best_behind_score) {
                                best_behind_score = score;
                                behind_pt = {x, y};
                                has_behind = true;
                            }
                        }
                    }
                    // 用端点邻域质心计算真实中心线横向偏移，防止白线半宽缩减相邻平行线的真实间距。
                    auto local_center = [&](Point seed) -> Point {
                        const int cr = std::max(3, px(8.0 * scale));
                        double sx = 0.0;
                        double sy = 0.0;
                        int cnt = 0;
                        for (int yy = std::max(roi.y, seed.y - cr); yy <= std::min(roi.bottom() - 1, seed.y + cr); ++yy) {
                            const std::uint8_t* lrow = line.row(yy);
                            for (int xx = std::max(roi.x, seed.x - cr); xx <= std::min(roi.right() - 1, seed.x + cr); ++xx) {
                                if (lrow[xx] != 0) {
                                    sx += static_cast<double>(xx);
                                    sy += static_cast<double>(yy);
                                    ++cnt;
                                }
                            }
                        }
                        if (cnt <= 0) return seed;
                        return {static_cast<int>(std::lround(sx / cnt)), static_cast<int>(std::lround(sy / cnt))};
                    };
                    const Point ahead_ctr = has_ahead ? local_center(ahead_pt) : ahead_pt;
                    const Point behind_ctr = has_behind ? local_center(behind_pt) : behind_pt;
                    const double ahead_ctr_across =
                        -uy * static_cast<double>(ahead_ctr.x - out.feet.x) +
                        ux * static_cast<double>(ahead_ctr.y - out.feet.y);
                    const double behind_ctr_across =
                        -uy * static_cast<double>(behind_ctr.x - out.feet.x) +
                        ux * static_cast<double>(behind_ctr.y - out.feet.y);
                    const double span = (has_ahead && has_behind) ? distance(ahead_ctr, behind_ctr) : 1e9;
                    const double foot_to_bridge =
                        (has_ahead && has_behind && span > 1e-3)
                            ? std::abs(static_cast<double>(ahead_ctr.x - behind_ctr.x) *
                                           static_cast<double>(out.feet.y - behind_ctr.y) -
                                       static_cast<double>(ahead_ctr.y - behind_ctr.y) *
                                           static_cast<double>(out.feet.x - behind_ctr.x)) /
                                  span
                            : 1e9;
                    const bool collinear = has_ahead && has_behind &&
                                           std::abs(ahead_ctr_across) <= max_across &&
                                           std::abs(behind_ctr_across) <= max_across &&
                                           span <= max_bridge_span &&
                                           foot_to_bridge <= max_foot_to_bridge &&
                                           diff(angle(behind_ctr, ahead_ctr), heading) <= kMaxBridgeAngleDiffRad;
                    if (collinear) {
                        const Image wa_full = (!water_mask.empty() && water_mask.channels() == 1)
                                                  ? build_soil_protected_water_mask(water_mask, neural_soil_mask, lw, lh)
                                                  : Image{};
                        const int steps = std::max(8, static_cast<int>(std::ceil(span)));
                        int wet_samples = 0;
                        if (!wa_full.empty()) {
                            for (int s_i = 0; s_i <= steps; ++s_i) {
                                const double t = static_cast<double>(s_i) / static_cast<double>(steps);
                                const int cx = std::clamp(
                                    static_cast<int>(std::lround(behind_pt.x + t * (ahead_pt.x - behind_pt.x))),
                                    0, lw - 1);
                                const int cy = std::clamp(
                                    static_cast<int>(std::lround(behind_pt.y + t * (ahead_pt.y - behind_pt.y))),
                                    0, lh - 1);
                                if (wa_full.row(cy)[cx] != 0) {
                                    ++wet_samples;
                                }
                            }
                        }
                        if (wet_samples * 100 <= (steps + 1) * 35) {
                            const int half_w = std::max(2, px(3.0 * scale));
                            for (int s_i = 0; s_i <= steps; ++s_i) {
                                const double t = static_cast<double>(s_i) / static_cast<double>(steps);
                                const int cx = static_cast<int>(std::lround(behind_pt.x + t * (ahead_pt.x - behind_pt.x)));
                                const int cy = static_cast<int>(std::lround(behind_pt.y + t * (ahead_pt.y - behind_pt.y)));
                                for (int dy = -half_w; dy <= half_w; ++dy) {
                                    const int py = cy + dy;
                                    if (py < roi.y || py >= roi.bottom()) continue;
                                    std::uint8_t* lrow = line.row(py);
                                    const std::uint8_t* wrow = wa_full.empty() ? nullptr : wa_full.row(py);
                                    for (int dx = -half_w; dx <= half_w; ++dx) {
                                        const int px_i = cx + dx;
                                        if (px_i < roi.x || px_i >= roi.right()) continue;
                                        if (wrow != nullptr && wrow[px_i] != 0) continue;
                                        lrow[px_i] = 255;
                                    }
                                }
                            }
                        }
                    }
                }
            }
            if (has_neural_soil) {
                out.mask = align_binary_mask_nearest(neural_soil_mask, frame.width(), frame.height());
                if (!water_mask.empty() && water_mask.channels() == 1) {
                    const Image wa_full = align_binary_mask_nearest(water_mask, frame.width(), frame.height());
                    subtract_binary_mask_inplace(out.mask, wa_full.view());
                }
            }
            if (wood_stations) {
                // 砍树 AI 白线模式仍需要 roi_hsv_720 与土路掩膜供路旁沙土砖站点检测。
                painted_scene = extract_white_line_scene(frame, roi, light, scale);
                if (has_neural_soil &&
                    count_nonzero(neural_soil_mask) >= scale_mask_px_threshold_720(neural_soil_mask, 600) &&
                    !painted_scene.soil_720.empty()) {
                    const Image full_soil = align_binary_mask_nearest(neural_soil_mask, frame.width(), frame.height());
                    const ImageView soil_roi = full_soil.view().subview(roi);
                    painted_scene.soil_720 = resize(
                        soil_roi, painted_scene.soil_720.width(), painted_scene.soil_720.height(), InterpMode::Nearest);
                }
                if (!line.empty() && !painted_scene.line_720.empty()) {
                    const ImageView ai_line_roi = line.view().subview(roi);
                    const Image ai_line_720 = align_binary_mask_nearest(
                        ai_line_roi, painted_scene.line_720.width(), painted_scene.line_720.height());
                    or_binary_mask_inplace(painted_scene.line_720, ai_line_720.view());
                }
                if (out.mask.empty()) {
                    out.mask = painted_scene.road_full;
                }
            }
        } else {
            painted_scene = extract_white_line_scene(frame, roi, light, scale);
            line = painted_scene.line_full;
            out.mask = painted_scene.road_full;
            const bool has_inland_aux = has_neural_wl || !water_mask.empty() || has_neural_soil;
            if (has_inland_aux) {
                if (line.empty()) {
                    line = Image(frame.width(), frame.height(), 1, 0);
                }
                const Image fused = fuse_inland_white_line_mask(
                    frame, neural_white_line_mask, water_mask, &mapper, /*include_soil_sandwich=*/true, neural_soil_mask);
                or_binary_mask_inplace(line, fused.view());
                // 若融合后 ROI 内仍过稀少，保留雪原石板路白线并集兜底。
                if (count_nonzero(line.view(), roi) < 60) {
                    const Image slate = extract_snow_slate_white_line(frame, roi, scale);
                    or_binary_mask_inplace(line, slate.view());
                }
                if (!water_mask.empty() && water_mask.channels() == 1) {
                    const Image wa_line = build_soil_protected_water_mask(
                        water_mask, neural_soil_mask, frame.width(), frame.height());
                    if (!wa_line.empty()) {
                        subtract_binary_mask_inplace(line, wa_line.view());
                    }
                    if (!out.mask.empty()) {
                        const Image wa_full = align_binary_mask_nearest(water_mask, frame.width(), frame.height());
                        subtract_binary_mask_inplace(out.mask, wa_full.view());
                    }
                }
            }
        }
    } else {
        line = detect_paving(frame, out.feet, material, custom_hsv, &out.mask);
    }
    if (line.empty()) return out;

    // #646 角色装扮/翅膀/手持物排除区（66x168px 720p 归一化）：仅保留跨出侧边 >=16px、
    // 跨出顶端 >=52px（受 ROI 上界截断时适配顶边）或跨出脚底 >=16px 的真实路线连通分量。
    if (material == "white_line" && !roi.empty()) {
        const int half_w = std::max(12, px(66.0 * scale));
        const int top_h = std::max(24, px(168.0 * scale));
        const int bot_h = std::max(4, px(12.0 * scale));
        const int ex0 = std::clamp(out.feet.x - half_w, roi.x, roi.right() - 1);
        const int ex1 = std::clamp(out.feet.x + half_w, ex0, roi.right() - 1);
        const int ey0 = std::clamp(out.feet.y - top_h, roi.y, roi.bottom() - 1);
        const int ey1 = std::clamp(out.feet.y + bot_h, ey0, roi.bottom() - 1);
        const int lat_ext = std::max(4, px(16.0 * scale));
        const int top_room = std::max(0, (ey0 - roi.y) - px(4.0 * scale));
        // 移动端 ROI 半径 205px（ey0 距顶边仅 37px），顶端跨出阈值适配为 min(24px, top_room)，
        // 避免将未触及 ROI 顶边 4px 内的真实前方窄路/虚线段误当装扮清除。
        const int top_ext = (top_room > 0) ? std::min(px(24.0 * scale), top_room) : 0;
        const int bot_ext = std::max(4, px(16.0 * scale));

        std::vector<std::uint8_t> visited(static_cast<std::size_t>(roi.w) * static_cast<std::size_t>(roi.h), 0);
        std::vector<Point> queue;
        std::vector<Point> comp;
        queue.reserve(512);
        comp.reserve(512);
        for (int sy = ey0; sy <= ey1; ++sy) {
            const std::uint8_t* row = line.row(sy);
            for (int sx = ex0; sx <= ex1; ++sx) {
                if (row[sx] == 0) continue;
                const std::size_t seed_idx =
                    static_cast<std::size_t>(sy - roi.y) * static_cast<std::size_t>(roi.w) +
                    static_cast<std::size_t>(sx - roi.x);
                if (visited[seed_idx] != 0) continue;

                visited[seed_idx] = 1;
                queue.clear();
                comp.clear();
                queue.push_back(Point{sx, sy});
                int min_x = sx, max_x = sx, min_y = sy, max_y = sy;
                for (std::size_t qi = 0; qi < queue.size(); ++qi) {
                    const Point cur = queue[qi];
                    comp.push_back(cur);
                    min_x = std::min(min_x, cur.x);
                    max_x = std::max(max_x, cur.x);
                    min_y = std::min(min_y, cur.y);
                    max_y = std::max(max_y, cur.y);
                    for (int dy = -1; dy <= 1; ++dy) {
                        const int ny = cur.y + dy;
                        if (ny < roi.y || ny >= roi.bottom()) continue;
                        const std::uint8_t* nrow = line.row(ny);
                        for (int dx = -1; dx <= 1; ++dx) {
                            if (dx == 0 && dy == 0) continue;
                            const int nx = cur.x + dx;
                            if (nx < roi.x || nx >= roi.right()) continue;
                            if (nrow[nx] == 0) continue;
                            const std::size_t nidx =
                                static_cast<std::size_t>(ny - roi.y) * static_cast<std::size_t>(roi.w) +
                                static_cast<std::size_t>(nx - roi.x);
                            if (visited[nidx] != 0) continue;
                            visited[nidx] = 1;
                            queue.push_back(Point{nx, ny});
                        }
                    }
                }

                const bool extends_side = (min_x <= ex0 - lat_ext) || (max_x >= ex1 + lat_ext);
                const bool extends_top = (top_ext > 0) && (min_y <= ey0 - top_ext);
                const bool extends_bot = (max_y >= out.feet.y + bot_ext);
                const int comp_w = max_x - min_x + 1;
                const int comp_h = max_y - min_y + 1;
                // 窄单宽纵向白线若在上方 170..200px 处被树冠遮断，仍明显跨出角色头顶且呈细长条带，避免误裁。
                const int slender_top_ext = (top_room > 0) ? std::min(px(20.0 * scale), top_room) : 0;
                const bool slender_vertical_line =
                    (slender_top_ext > 0) && (min_y <= ey0 - slender_top_ext) &&
                    (comp_w <= std::max(10, px(28.0 * scale))) &&
                    (comp_h >= std::max(36, px(96.0 * scale)));
                if (!extends_side && !extends_top && !extends_bot && !slender_vertical_line) {
                    for (const Point& pt : comp) {
                        line.row(pt.y)[pt.x] = 0;
                    }
                }
            }
        }
    }

    const Track track(line.view(), roi, out.feet, scale, heading, returning);
    if (track.points.size() < 8) return out;

    out.nearest = track.nearest;
    out.heading = heading;
    ArmRing near_ring = track.arms(49.0, scale);
    ArmRing far_ring = track.arms(103.0, scale);
    // 修复 [H-03]：任一检测环 48 扇区满载（saturated）立即返回 Ambiguous，彻底消灭反转航向缺陷。
    if (near_ring.saturated || far_ring.saturated) {
        out.status = RouteStatus::Ambiguous;
        return out;
    }

    auto& near = near_ring.points;
    auto& far = far_ring.points;
    const auto is_incoming = [&](Point p) { return diff(angle(out.nearest, p), heading) > 1.92; };
    const auto incoming = std::max_element(near.begin(), near.end(), [&](Point a, Point b) {
        return diff(angle(out.nearest, a), heading) < diff(angle(out.nearest, b), heading);
    });
    const bool separates_at_corner =
        near.size() == 2 &&
        diff(angle(out.nearest, *incoming), heading) > 1.35 &&
        diff(angle(out.nearest, *incoming), heading) -
            diff(angle(out.nearest, incoming == near.begin() ? near.back() : near.front()), heading) > 0.65;
    if (incoming != near.end() && (is_incoming(*incoming) || separates_at_corner)) {
        const int back = track.arm_component(*incoming);
        if (back != 0 && std::none_of(near.begin(), near.end(), [&](const Point& p) {
                return &p != &*incoming && track.arm_component(p) == back;
            })) {
            far.erase(std::remove_if(far.begin(), far.end(), [&](Point p) {
                          return track.arm_component(p) == back;
                      }),
                      far.end());
        }
        near.erase(incoming);
    }
    if (near.size() > 1 || far.size() > 1) {
        out.status = RouteStatus::Ambiguous;
        return out;
    }
    if (near.empty()) {
        if (!far.empty()) return out;
        // 对齐 #578 短弯侧臂防误判终点：在声明 End 前检查脚旁/脚后略下方是否有单侧延续的 90° 侧臂。
        const int side_y0 = std::clamp(out.feet.y - px(28.0 * scale), roi.y, roi.bottom() - 1);
        const int side_y1 = std::clamp(out.feet.y + px(88.0 * scale), side_y0 + 1, roi.bottom());
        const int min_lat = px(56.0 * scale);
        int left_px = 0, right_px = 0;
        int left_min_x = out.feet.x, right_max_x = out.feet.x;
        double left_sum_x = 0.0, left_sum_y = 0.0;
        double right_sum_x = 0.0, right_sum_y = 0.0;
        for (int y = side_y0; y < side_y1; ++y) {
            const std::uint8_t* lrow = line.row(y);
            for (int x = roi.x; x < roi.right(); ++x) {
                if (lrow[x] == 0) continue;
                const int dx = x - out.feet.x;
                if (dx <= -min_lat) {
                    ++left_px;
                    left_min_x = std::min(left_min_x, x);
                    left_sum_x += static_cast<double>(x);
                    left_sum_y += static_cast<double>(y);
                } else if (dx >= min_lat) {
                    ++right_px;
                    right_max_x = std::max(right_max_x, x);
                    right_sum_x += static_cast<double>(x);
                    right_sum_y += static_cast<double>(y);
                }
            }
        }
        const int side_min_area = std::max(80, px(140.0 * scale * scale));
        const int side_min_reach = px(130.0 * scale);
        const bool has_left_arm = (left_px >= side_min_area && (out.feet.x - left_min_x) >= side_min_reach);
        const bool has_right_arm = (right_px >= side_min_area && (right_max_x - out.feet.x) >= side_min_reach);
        if (has_left_arm != has_right_arm) {
            const Point side_target = has_left_arm
                                          ? Point{px(left_sum_x / left_px), px(left_sum_y / left_px)}
                                          : Point{px(right_sum_x / right_px), px(right_sum_y / right_px)};
            const double side_ang = angle(out.feet, side_target);
            if (diff(side_ang, heading) <= 2.25) {
                out.status = RouteStatus::Follow;
                out.bend = true;
                out.angle = side_ang;
                out.heading = side_ang;
                return out;
            }
        }

        const ArmRing behind = track.arms(65.0, scale);
        if (behind.saturated) {
            out.status = RouteStatus::Ambiguous;
            return out;
        }
        if (std::count_if(behind.points.begin(), behind.points.end(), is_incoming) == 1 &&
            distance(out.feet, out.nearest) < scale * 24.0) {
            out.status = RouteStatus::End;
            if (painted && wood_stations && !(returning && distance(out.nearest, out.feet) > scale * 22.0)) {
                find_station(out, painted_scene, heading, light);
            }
        }
        return out;
    }

    const double tangent = angle(out.nearest, near.front());
    if (diff(tangent, heading) > 2.22) return out;
    out.heading = tangent;
    out.target_xy = near.front();
    if (!far.empty()) {
        out.preview_xy = far.front();
    }
    out.bend = far.empty() || diff(tangent, heading) > 0.42 ||
               diff(tangent, angle(out.nearest, far.front())) > 0.24;
    const Point target = out.bend ? near.front() : far.front();
    const bool off_center_returning = returning && distance(out.nearest, out.feet) > scale * 22.0;
    if (off_center_returning) {
        out.bend = true;
    }
    if (distance(target, out.feet) < scale * 12.0) return out;
    out.angle = angle(out.feet, target);
    if (diff(out.angle, heading) > 2.25) return out;
    out.status = RouteStatus::Follow;
    // 修复 [H-08]：回线偏离中心 > 22*scale 时屏蔽站点识别，防止两侧沙土误杀为 Ambiguous。
    if (painted && wood_stations && !off_center_returning) {
        find_station(out, painted_scene, tangent, light);
    }
    return out;
}

std::optional<GuideBackPlan> guide_back_to_line(const ImageView& frame,
                                                const CoordMapper& mapper,
                                                const LineObservation& current_obs,
                                                double current_heading,
                                                std::string_view material,
                                                std::string_view custom_hsv,
                                                int server_minute,
                                                int sunrise,
                                                int sunset,
                                                const ImageView& precomputed_line_mask,
                                                const GuideBackConfig& cfg) {
    // 已有明确跟踪方向或处于分叉歧义态时绝不抢占原始规划器分支。
    if (current_obs.status == RouteStatus::Follow || current_obs.status == RouteStatus::Ambiguous) {
        return std::nullopt;
    }
    if (frame.empty() || frame.channels() < 3 || frame.width() != mapper.frame_width() ||
        frame.height() != mapper.frame_height() || !std::isfinite(current_heading)) {
        return std::nullopt;
    }

    const Point feet = route_feet(mapper);
    const Rect safe = mapper.safe_rect().clamped(frame.width(), frame.height());
    if (safe.w < 64 || safe.h < 64) {
        return std::nullopt;
    }
    const double scale = std::max(0.25, static_cast<double>(safe.h) / 720.0);
    const double max_dist_px = std::max(40.0 * scale, cfg.max_dist_px_720 * scale);
    const double min_off_px = std::max(0.0, cfg.min_off_px_720 * scale);
    const int min_area_px = std::max(16, px(static_cast<double>(cfg.min_area_px_720) * scale * scale));

    Image line_mask;
    Image road_mask;
    if (!precomputed_line_mask.empty() && precomputed_line_mask.channels() == 1 &&
        precomputed_line_mask.width() == frame.width() && precomputed_line_mask.height() == frame.height()) {
        line_mask = Image::from_view(precomputed_line_mask);
    } else {
        const int search_r = px(max_dist_px + 60.0 * scale);
        const int rx0 = std::max(safe.x, feet.x - search_r);
        const int ry0 = std::max(safe.y, feet.y - search_r);
        const Rect wide_roi{
            rx0,
            ry0,
            std::min(safe.right(), feet.x + search_r) - rx0,
            std::min(safe.bottom(), feet.y + search_r) - ry0,
        };
        if (wide_roi.w < 32 || wide_roi.h < 32) {
            return std::nullopt;
        }
        if (material == "white_line") {
            const LineLight light = LineLight::from_clock(server_minute, sunrise, sunset);
            WhiteLineScene scene = extract_white_line_scene(frame, wide_roi, light, scale);
            line_mask = std::move(scene.line_full);
            road_mask = std::move(scene.road_full);
            if (count_nonzero(line_mask.view()) < min_area_px) {
                Image slate = extract_snow_slate_white_line(frame, wide_roi, scale);
                if (count_nonzero(slate.view()) >= min_area_px) {
                    line_mask = std::move(slate);
                }
            }
        } else {
            line_mask = detect_paving(frame, feet, material, custom_hsv, &road_mask, cfg.max_dist_px_720);
        }
    }
    if (line_mask.empty() || count_nonzero(line_mask.view()) < min_area_px) {
        return std::nullopt;
    }

    // 屏蔽四周 HUD 边缘；仅白线模式屏蔽角色白色躯干，铺路模式 line_mask 已是色域过滤后的细化中线，
    // 不应挖出不对称 60x84px 矩形洞导致回线偏向左上角边界。
    const int hud_l = safe.x + px(safe.w * 0.06);
    const int hud_r = safe.right() - px(safe.w * 0.08);
    const int hud_t = safe.y + px(safe.h * 0.08);
    const int hud_b = safe.bottom() - px(safe.h * 0.08);
    const bool mask_body = (material == "white_line");
    const int body_x0 = feet.x - px(30.0 * scale);
    const int body_x1 = feet.x + px(30.0 * scale);
    const int body_y0 = feet.y - px(68.0 * scale);
    const int body_y1 = feet.y + px(16.0 * scale);
    for (int y = 0; y < line_mask.height(); ++y) {
        auto* row = line_mask.row(y);
        if (y < hud_t || y >= hud_b) {
            std::fill_n(row, line_mask.width(), std::uint8_t{0});
            continue;
        }
        for (int x = 0; x < line_mask.width(); ++x) {
            if (x < hud_l || x >= hud_r ||
                (mask_body && x >= body_x0 && x <= body_x1 && y >= body_y0 && y <= body_y1)) {
                row[x] = 0;
            }
        }
    }

    // 8-连通域过滤面积 < min_area_px 的零星反光，寻找最近可信路线像素；
    // 近距离平局时优先顺航向（current_heading）对齐点，消除左上角扫描顺序偏置。
    const int w = line_mask.width();
    const int h = line_mask.height();
    std::vector<std::uint8_t> visited(static_cast<std::size_t>(w) * static_cast<std::size_t>(h), 0);
    std::vector<Point> comp;
    bool found_any = false;
    double best_d = std::numeric_limits<double>::infinity();
    double best_score = std::numeric_limits<double>::infinity();
    Point best_pt{};
    auto point_score = [&](Point pt, double d) {
        const double align_pen = 6.0 * scale * (1.0 - std::cos(diff(angle(feet, pt), current_heading)));
        return d + align_pen;
    };

    for (int y = hud_t; y < hud_b; ++y) {
        for (int x = hud_l; x < hud_r; ++x) {
            const std::size_t idx = static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + x;
            if (!line_mask.row(y)[x] || visited[idx]) continue;
            comp.clear();
            comp.push_back({x, y});
            visited[idx] = 1;
            double comp_best_d = std::numeric_limits<double>::infinity();
            double comp_best_score = std::numeric_limits<double>::infinity();
            Point comp_best_pt{};
            for (std::size_t qi = 0; qi < comp.size(); ++qi) {
                const Point q = comp[qi];
                const double d = distance(feet, q);
                const double sc = point_score(q, d);
                if (sc < comp_best_score) {
                    comp_best_score = sc;
                    comp_best_d = d;
                    comp_best_pt = q;
                }
                for (int dy = -1; dy <= 1; ++dy) {
                    for (int dx = -1; dx <= 1; ++dx) {
                        if (dx == 0 && dy == 0) continue;
                        const int nx = q.x + dx;
                        const int ny = q.y + dy;
                        if (nx < hud_l || nx >= hud_r || ny < hud_t || ny >= hud_b) continue;
                        const std::size_t ni = static_cast<std::size_t>(ny) * static_cast<std::size_t>(w) + nx;
                        if (!line_mask.row(ny)[nx] || visited[ni]) continue;
                        visited[ni] = 1;
                        comp.push_back({nx, ny});
                    }
                }
            }
            if (static_cast<int>(comp.size()) < min_area_px) continue;
            if (comp_best_d <= max_dist_px && comp_best_score < best_score) {
                best_score = comp_best_score;
                best_d = comp_best_d;
                best_pt = comp_best_pt;
                found_any = true;
            }
        }
    }

    if (!found_any || best_d < min_off_px || best_d > max_dist_px) {
        return std::nullopt;
    }

    GuideBackPlan plan{};
    plan.found = true;
    plan.target = best_pt;
    plan.dist_px = best_d;
    plan.angle = angle(feet, best_pt);
    plan.synthetic.status = RouteStatus::Follow;
    plan.synthetic.feet = feet;
    plan.synthetic.nearest = best_pt;
    plan.synthetic.angle = plan.angle;
    plan.synthetic.bend = true;
    // 关键防 180° 死循环约束：回线只调整摇杆走回方向，严禁把主巡逻航向覆盖为横向/反向角。
    plan.synthetic.heading = current_heading;
    plan.synthetic.mask = std::move(road_mask);
    return plan;
}

bool route_step(TaskContext& ctx, VirtualJoystick& joy, const LineObservation& route) {
    if (ctx.should_stop() || route.status != RouteStatus::Follow || !std::isfinite(route.angle)) {
        return false;
    }
    const double duration =
        joy.is_multitouch() ? (route.bend ? 0.095 : 0.18) : (route.bend ? 0.16 : 0.25);
    const bool moved = joy.step_move(route.angle, route.bend ? 0.72 : 1.0, duration, true);
    joy.release_all(TouchReleaseReason::NormalHold);
    return moved && !ctx.should_stop();
}

bool route_cruise(TaskContext& ctx,
                  VirtualJoystick& joy,
                  const LineObservation& route,
                  bool smooth_bend_mode,
                  bool sprint_requested) {
    if (ctx.should_stop() || route.status != RouteStatus::Follow || !std::isfinite(route.angle)) {
        return false;
    }
    if (!joy.is_multitouch()) {
        return route_step(ctx, joy, route);
    }
    const bool gentle = route.bend || smooth_bend_mode;
    CruiseControlOptions opts{};
    opts.enforce_outer_ring = !gentle;
    opts.min_outer_ratio = VirtualJoystick::kMinOuterRingRatio;
    opts.sprint_requested = sprint_requested && !gentle;
    // 平缓弯道/回线使用 0.86 幅值持续推杆，避开 <0.75 内圈慢走与 50% 中点驻留，直道满推 1.0 外圈。
    const double mag = gentle ? 0.86 : 1.0;
    return joy.drive_cruise(route.angle, mag, opts) && !ctx.should_stop();
}

// route_frame_changed 的唯一实现定义在 route_metrics.cpp，避免跨模块 ODR 重复定义。

RouteMotionSample route_motion_detail(const ImageView& prev,
                                      const ImageView& cur,
                                      const ImageView& exclude_mask) {
    RouteMotionSample sample{};
    sample.frame_changed = route_frame_changed(prev, cur);
    if (!sample.frame_changed) {
        sample.status = RouteMotionStatus::Unknown;
        return sample;
    }
    const auto vo = nav::VisualOdometry2D{}.estimate(prev, cur, exclude_mask);
    sample.vo_dx_px = vo.dx_px;
    sample.vo_dy_px = vo.dy_px;
    sample.texture_score = vo.texture_score;
    sample.inlier_cells = vo.inlier_cells;
    if (!vo.valid || vo.match_failed || vo.texture_score < 0.15 ||
        vo.inlier_cells < std::max(1, vo.required_inlier_cells)) {
        sample.low_texture_vo = true;
        sample.status = RouteMotionStatus::Unknown;
        return sample;
    }
    sample.status = std::hypot(vo.dx_px, vo.dy_px) < std::max(0.6, cur.height() / 600.0)
                        ? RouteMotionStatus::NoProgress
                        : RouteMotionStatus::Progress;
    return sample;
}

RouteMotionStatus route_motion(const ImageView& prev, const ImageView& cur) {
    return route_motion_detail(prev, cur).status;
}

std::optional<double> white_line_corner_leg_slope(const LineObservation& obs,
                                                  std::optional<Point> player_xy,
                                                  double min_run_px,
                                                  double max_slope) {
    if (obs.status != RouteStatus::Follow || !obs.target_xy.has_value() || !obs.preview_xy.has_value()) {
        return std::nullopt;
    }
    const double px_x = static_cast<double>(player_xy.has_value() ? player_xy->x : obs.feet.x);
    const double tx = static_cast<double>(obs.target_xy->x);
    const double ty = static_cast<double>(obs.target_xy->y);
    const double qx = static_cast<double>(obs.preview_xy->x);
    const double qy = static_cast<double>(obs.preview_xy->y);
    const double run = qx - tx;
    if (std::abs(run) < min_run_px || (tx - px_x) * run < 0.0) {
        return std::nullopt;
    }
    const double slope = (qy - ty) / run;
    if (!std::isfinite(slope) || std::abs(slope) > max_slope) {
        return std::nullopt;
    }
    return slope;
}

std::optional<double> white_line_corner_ahead_px(const LineObservation& obs,
                                                 std::optional<Point> player_xy,
                                                 std::optional<double> leg_slope,
                                                 double min_run_px,
                                                 double max_slope) {
    const auto slope = white_line_corner_leg_slope(obs, player_xy, min_run_px, max_slope);
    if (!slope.has_value()) {
        return std::nullopt;
    }
    const Point feet_pt = player_xy.value_or(obs.feet);
    const double px_x = static_cast<double>(feet_pt.x);
    const double px_y = static_cast<double>(feet_pt.y);
    const double tx = static_cast<double>(obs.target_xy->x);
    const double ty = static_cast<double>(obs.target_xy->y);
    const double use_slope = leg_slope.value_or(*slope);
    return px_y - (ty + (px_x - tx) * use_slope);
}

void WhiteLineCornerApproachState::reset_on_lost_or_dead_end() noexcept {
    last_tap_ahead_px.reset();
    last_tap_held_s = 0.0;
    corner_slopes.clear();
    at_corner = false;
}

void WhiteLineCornerApproachState::reset_after_pause() noexcept {
    last_tap_ahead_px.reset();
    last_tap_held_s = 0.0;
    corner_slopes.clear();
}

std::optional<double> WhiteLineCornerApproachState::evaluate_step(const LineObservation& obs,
                                                                  bool align_camera,
                                                                  bool pivoting,
                                                                  bool after_pause,
                                                                  double scale,
                                                                  double held_s) {
    const auto prev_tap_ahead = last_tap_ahead_px;
    const double prev_tap_held = last_tap_held_s;
    last_tap_ahead_px.reset();
    last_tap_held_s = 0.0;
    at_corner = false;

    const double safe_scale = std::max(0.25, scale);
    const std::optional<double> slope =
        (align_camera && !pivoting)
            ? white_line_corner_leg_slope(obs, std::nullopt, 36.0 * safe_scale)
            : std::nullopt;

    // 沙地/花丛在单帧会将远端前瞻点拉偏 10-15px；利用直行逼近期间视角不变的特性，
    // 累帧收集斜率并额外计入一次水平先验 0.0 取中值，避免单帧歪斜导致过早转向或冲过拐点。
    std::vector<double> slopes = after_pause ? std::vector<double>{} : corner_slopes;
    if (slope.has_value()) {
        slopes.push_back(*slope);
    }
    corner_slopes.clear();

    std::optional<double> ahead;
    if (slope.has_value()) {
        std::vector<double> with_level = slopes;
        with_level.push_back(0.0);
        std::sort(with_level.begin(), with_level.end());
        const size_t n = with_level.size();
        const double med_slope =
            (n % 2 == 1) ? with_level[n / 2] : 0.5 * (with_level[n / 2 - 1] + with_level[n / 2]);
        ahead = white_line_corner_ahead_px(obs, std::nullopt, med_slope, 36.0 * safe_scale);
    }

    if (!ahead.has_value()) {
        corner_steps = 0;
        corner_stalls = 0;
        corner_skip = false;
        return std::nullopt;
    }

    if (prev_tap_ahead.has_value() && !after_pause && prev_tap_held > 1e-4) {
        const double moved = *prev_tap_ahead - *ahead;
        if (moved < kMinProgressPx720 * safe_scale) {
            // 对齐上游 #758：单次点按未前进不直接判定受阻，连续 2 次无进展再交回常规转向。
            ++corner_stalls;
            if (corner_stalls >= kStallTapsLimit) {
                corner_skip = true;
            }
        } else {
            corner_stalls = 0;
            const double sample =
                std::clamp(moved / prev_tap_held, kMinTapPxPerS * safe_scale, kMaxTapPxPerS * safe_scale);
            tap_px_per_s = 0.5 * (tap_px_per_s + sample);
        }
    }

    if (corner_skip || *ahead > kMaxAheadPx720 * safe_scale) {
        return std::nullopt;
    }
    if (*ahead <= kAtCornerThresholdPx720 * safe_scale) {
        at_corner = true;
        return std::nullopt;
    }
    ++corner_steps;
    if (corner_steps > kMaxSteps) {
        corner_skip = true;
        return std::nullopt;
    }

    corner_slopes = std::move(slopes);
    last_tap_ahead_px = *ahead;
    last_tap_held_s = std::max(0.05, held_s);
    return *ahead;
}

namespace {

int min_yaw_dx(std::optional<double> ppd) noexcept {
    if (!ppd.has_value()) {
        return 12;
    }
    return std::clamp(static_cast<int>(std::lround(1.0 * (*ppd))), 6, 16);
}

bool perform_yaw_drag(TaskContext& ctx,
                      VirtualJoystick& joy,
                      int dx,
                      const YawDragFn& drag_fn) {
    if (dx == 0) {
        return true;
    }
    if (drag_fn) {
        return drag_fn(dx);
    }
    joy.release_all(TouchReleaseReason::SharpTurn);
    int rem = dx;
    constexpr int kChunkMaxPx = 260;
    while (rem != 0 && !ctx.should_stop()) {
        const int chunk = std::clamp(rem, -kChunkMaxPx, kChunkMaxPx);
        if (!joy.drag_camera(static_cast<double>(chunk), 0.0, 6, 0.018, /*resume_move=*/false)) {
            return false;
        }
        rem -= chunk;
        if (rem != 0 && ctx.clock) {
            ctx.clock->sleep_s(0.055);
        }
    }
    return !ctx.should_stop();
}

void sleep_yaw_settle(TaskContext& ctx, double seconds) {
    if (!ctx.clock || seconds <= 0.0) {
        return;
    }
    double rem = seconds;
    while (rem > 1e-6 && !ctx.should_stop()) {
        const double step = std::min(rem, 0.05);
        ctx.clock->sleep_s(step);
        rem -= step;
    }
}

double default_ppd_from_joy(const VirtualJoystick& joy) noexcept {
    const double deg_per_px = joy.effective_deg_per_camera_px720();
    if (std::isfinite(deg_per_px) && deg_per_px > 1e-4) {
        const double ppd = 1.0 / deg_per_px;
        if (ppd >= kYawMinPxPerDeg && ppd <= kYawMaxPxPerDeg) {
            return ppd;
        }
    }
    return kYawDefaultPxPerDeg;
}

} // namespace

YawSensitivity::YawSensitivity(std::optional<double> initial_px_per_deg) {
    if (initial_px_per_deg.has_value() && std::isfinite(*initial_px_per_deg) &&
        *initial_px_per_deg >= kYawMinPxPerDeg && *initial_px_per_deg <= kYawMaxPxPerDeg) {
        samples_.push_back(*initial_px_per_deg);
    }
}

std::optional<double> YawSensitivity::px_per_deg() const noexcept {
    if (samples_.empty()) {
        return std::nullopt;
    }
    std::vector<double> sorted = samples_;
    std::sort(sorted.begin(), sorted.end());
    const std::size_t n = sorted.size();
    return (n % 2 == 1) ? sorted[n / 2] : 0.5 * (sorted[n / 2 - 1] + sorted[n / 2]);
}

void YawSensitivity::reset() noexcept {
    samples_.clear();
}

std::optional<double> YawSensitivity::record(int dx, double step_deg) {
    const double adx = std::abs(static_cast<double>(dx));
    const double adeg = std::abs(step_deg);
    if (!std::isfinite(step_deg) || adx < static_cast<double>(kYawSampleMinDx) ||
        adeg < kYawSampleMinDeg || static_cast<double>(dx) * step_deg <= 0.0) {
        return std::nullopt;
    }
    const double sample = adx / adeg;
    if (!std::isfinite(sample) || sample < kYawMinPxPerDeg || sample > kYawMaxPxPerDeg) {
        return std::nullopt;
    }
    if (const auto cur = px_per_deg();
        cur.has_value() && adeg >= 10.0 &&
        (sample > (*cur) * kYawSensitivityResetRatio ||
         sample < (*cur) / kYawSensitivityResetRatio)) {
        samples_.clear();
    }
    samples_.push_back(sample);
    if (samples_.size() > kYawSensitivityWindow) {
        samples_.erase(samples_.begin(),
                       samples_.begin() + static_cast<std::ptrdiff_t>(samples_.size() - kYawSensitivityWindow));
    }
    return sample;
}

double unwrap_yaw_step_deg(double skew_before, double skew_after, int dx) noexcept {
    if (dx == 0 || !std::isfinite(skew_before) || !std::isfinite(skew_after)) {
        return 0.0;
    }
    const double move_sign = (dx > 0) ? 1.0 : -1.0;
    const double raw_fwd = move_sign * (skew_before - skew_after);
    double shifted = std::fmod(raw_fwd + kYawTurnWrapNegTolDeg, 90.0);
    if (shifted < 0.0) {
        shifted += 90.0;
    }
    const double fwd = shifted - kYawTurnWrapNegTolDeg;
    return move_sign * fwd;
}

std::optional<double> estimate_route_yaw_deg(const ImageView& frame,
                                             const CoordMapper* mapper,
                                             bool clock_free) {
    if (frame.empty() || frame.channels() != 3 || frame.width() < 32 || frame.height() < 32) {
        return std::nullopt;
    }
    Image wl = extract_soil_sandwich_white_line(frame, {}, mapper);
    if (wl.empty()) {
        return std::nullopt;
    }
    const int w = wl.width();
    const int h = wl.height();
    const ImageView wlv = wl.view();
    int wl_count = 0;
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* row = wlv.row(y);
        for (int x = 0; x < w; ++x) {
            if (row[x] != 0) ++wl_count;
        }
    }
    if (wl_count < 40) {
        if (!clock_free) {
            return std::nullopt;
        }
        // clock_free 兜底：在白线掩膜极稀疏时直接对全图高对比亮线梯度投票（排除顶/底 HUD 与中心角色框）。
    }
    // 透视前缩比（720P 俯视网格步距约 93.5/100 ≈ 0.85，与上游 GRID_STEP_Y/GRID_STEP_X 对齐）。
    constexpr double kForeshorten = 0.85;
    constexpr double kMinCoherence = 0.35;
    double sum_cos = 0.0;
    double sum_sin = 0.0;
    double sum_w = 0.0;
    const int y0 = std::max(2, static_cast<int>(h * 0.14));
    const int y1 = std::min(h - 3, static_cast<int>(h * 0.86));
    const int x0 = std::max(2, static_cast<int>(w * 0.08));
    const int x1 = std::min(w - 3, static_cast<int>(w * 0.92));
    const int cx0 = static_cast<int>(w * 0.42);
    const int cx1 = static_cast<int>(w * 0.58);
    const int cy0 = static_cast<int>(h * 0.36);
    const int cy1 = static_cast<int>(h * 0.68);
    const int step = std::max(1, h / 360);

    auto luma = [&](int x, int y) -> double {
        const std::uint8_t* p = frame.row(y) + x * 3;
        return 0.114 * p[0] + 0.587 * p[1] + 0.299 * p[2];
    };

    const bool use_wl_gate = (wl_count >= 40);
    for (int y = y0; y <= y1; y += step) {
        for (int x = x0; x <= x1; x += step) {
            if (x >= cx0 && x <= cx1 && y >= cy0 && y <= cy1) continue;
            if (use_wl_gate) {
                bool near_wl = false;
                for (int dy = -6; dy <= 6 && !near_wl; dy += 3) {
                    const int ny = std::clamp(y + dy, 0, h - 1);
                    const std::uint8_t* wrow = wlv.row(ny);
                    for (int dx = -6; dx <= 6; dx += 3) {
                        const int nx = std::clamp(x + dx, 0, w - 1);
                        if (wrow[nx] != 0) {
                            near_wl = true;
                            break;
                        }
                    }
                }
                if (!near_wl) continue;
            }
            const double gx = -luma(x - 1, y - 1) + luma(x + 1, y - 1) -
                              2.0 * luma(x - 1, y) + 2.0 * luma(x + 1, y) -
                              luma(x - 1, y + 1) + luma(x + 1, y + 1);
            const double gy = -luma(x - 1, y - 1) - 2.0 * luma(x, y - 1) - luma(x + 1, y - 1) +
                              luma(x - 1, y + 1) + 2.0 * luma(x, y + 1) + luma(x + 1, y + 1);
            const double mag = std::hypot(gx, gy);
            if (mag < 28.0) continue;
            // 边缘切向 = (-gy, gx)，反透视前缩后 4 折编码。
            const double tx = -gy;
            const double ty = gx / kForeshorten;
            const double ang4 = 4.0 * std::atan2(ty, tx);
            sum_cos += mag * std::cos(ang4);
            sum_sin += mag * std::sin(ang4);
            sum_w += mag;
        }
    }
    if (sum_w <= 1e-6) {
        return std::nullopt;
    }
    const double coherence = std::hypot(sum_cos, sum_sin) / sum_w;
    if (coherence < kMinCoherence) {
        return std::nullopt;
    }
    const double deg = 0.25 * std::atan2(sum_sin, sum_cos) * (180.0 / kPi);
    if (!std::isfinite(deg)) {
        return std::nullopt;
    }
    return deg;
}

std::optional<double> align_camera_to_line_closed_loop(TaskContext& ctx,
                                                       VirtualJoystick& joy,
                                                       YawSensitivity& cal,
                                                       const SkewMeasureFn& skew_fn,
                                                       int max_iters,
                                                       double tol_deg,
                                                       const YawDragFn& drag_fn,
                                                       bool pitch_restore) {
    if (!skew_fn) {
        return std::nullopt;
    }
    std::optional<double> prev;
    std::optional<int> last_dx;
    std::optional<double> local_ppd;
    const int iters = std::max(1, max_iters);

    for (int i = 0; i < iters; ++i) {
        if (ctx.should_stop()) {
            return prev;
        }
        Image frame = [&]() {
            if (!ctx.frames) return Image{};
            auto r = ctx.frames->capture();
            return r.ok() ? std::move(r.value) : Image{};
        }();
        if (frame.empty()) {
            return prev;
        }
        const auto skew_opt = skew_fn(frame.view());
        if (!skew_opt.has_value() || !std::isfinite(*skew_opt)) {
            return prev;
        }
        const double skew = *skew_opt;
        if (prev.has_value() && last_dx.has_value()) {
            const double step_deg = unwrap_yaw_step_deg(*prev, skew, *last_dx);
            (void)cal.record(*last_dx, step_deg);
            if (!cal.px_per_deg().has_value() &&
                static_cast<double>(*last_dx) * step_deg > 0.0 &&
                std::abs(step_deg) >= kYawLocalSampleMinDeg) {
                const double est = std::abs(static_cast<double>(*last_dx)) / std::abs(step_deg);
                if (est >= kYawMinPxPerDeg && est <= kYawMaxPxPerDeg) {
                    local_ppd = est;
                }
            }
        }
        prev = skew;
        if (std::abs(skew) <= tol_deg) {
            if (pitch_restore && last_dx.has_value() && !ctx.should_stop()) {
                (void)lock_top_down_pitch(ctx, joy, 2);
                sleep_yaw_settle(ctx, 0.08);
            }
            return skew;
        }

        const auto eff_ppd = cal.px_per_deg().has_value() ? cal.px_per_deg() : local_ppd;
        int dx = 0;
        if (eff_ppd.has_value()) {
            const double step_deg_cmd =
                std::clamp(skew * kYawAlignDamping, -kYawTurnStepMaxDeg, kYawTurnStepMaxDeg);
            dx = static_cast<int>(std::lround(step_deg_cmd * (*eff_ppd)));
            const int cap = std::max(220, static_cast<int>(std::lround(kYawTurnStepMaxDeg * (*eff_ppd))));
            dx = std::clamp(dx, -cap, cap);
        } else {
            dx = static_cast<int>(std::lround(skew * kYawUnscaledAlignPxPerDeg));
            dx = std::clamp(dx, -kYawProbeDx, kYawProbeDx);
        }

        const int min_dx = min_yaw_dx(eff_ppd);
        if (std::abs(dx) < min_dx) {
            dx = (skew >= 0.0) ? min_dx : -min_dx;
        }
        if (!perform_yaw_drag(ctx, joy, dx, drag_fn)) {
            return prev;
        }
        last_dx = dx;
        sleep_yaw_settle(ctx, kYawCameraSettleS);
    }

    if (pitch_restore && !ctx.should_stop()) {
        (void)lock_top_down_pitch(ctx, joy, 2);
        sleep_yaw_settle(ctx, 0.08);
    }
    Image final_frame = [&]() {
            if (!ctx.frames) return Image{};
            auto r = ctx.frames->capture();
            return r.ok() ? std::move(r.value) : Image{};
        }();
    if (final_frame.empty()) {
        return prev;
    }
    const auto final_skew = skew_fn(final_frame.view());
    if (final_skew.has_value() && std::isfinite(*final_skew) && prev.has_value() && last_dx.has_value()) {
        (void)cal.record(*last_dx, unwrap_yaw_step_deg(*prev, *final_skew, *last_dx));
    }
    return final_skew.has_value() ? final_skew : prev;
}

std::optional<double> turn_quarter_closed_loop(TaskContext& ctx,
                                               VirtualJoystick& joy,
                                               int quarter_turns,
                                               YawSensitivity& cal,
                                               const SkewMeasureFn& skew_fn,
                                               const YawDragFn& drag_fn,
                                               bool pitch_restore) {
    if (quarter_turns == 0) {
        return align_camera_to_line_closed_loop(
            ctx, joy, cal, skew_fn, /*max_iters=*/4, kYawAlignTolDeg, drag_fn, pitch_restore);
    }

    const int turns = (std::abs(quarter_turns) >= 2) ? 2 : 1;
    const int sign = (quarter_turns > 0) ? 1 : -1;
    const double target_yaw = static_cast<double>(sign * turns) * 90.0;
    const double fallback_ppd = default_ppd_from_joy(joy);

    Image f0 = [&]() {
            if (!ctx.frames) return Image{};
            auto r = ctx.frames->capture();
            return r.ok() ? std::move(r.value) : Image{};
        }();
    const std::optional<double> s0 = (!f0.empty() && skew_fn) ? skew_fn(f0.view()) : std::nullopt;
    if (!s0.has_value() || !std::isfinite(*s0)) {
        const double ppd = cal.px_per_deg().value_or(fallback_ppd);
        const int open_dx = static_cast<int>(std::lround(target_yaw * ppd));
        if (!perform_yaw_drag(ctx, joy, open_dx, drag_fn) || ctx.should_stop()) {
            return std::nullopt;
        }
        sleep_yaw_settle(ctx, kYawCameraSettleS);
        if (pitch_restore && !ctx.should_stop()) {
            (void)lock_top_down_pitch(ctx, joy, 2);
        }
        return align_camera_to_line_closed_loop(
            ctx, joy, cal, skew_fn, /*max_iters=*/6, kYawAlignTolDeg, drag_fn, pitch_restore);
    }

    double yaw = -(*s0);
    const double start_yaw = yaw;
    double prev_skew = *s0;
    int probe_dx = kYawProbeDx;
    int probe_dx_acc = 0;
    double probe_deg_acc = 0.0;
    int total_dx = 0;
    int unmeasured_dx = 0;
    int missing_streak = 0;
    int stall_streak = 0;

    for (int step = 0; step < kYawTurnMaxSteps; ++step) {
        if (ctx.should_stop()) {
            return std::nullopt;
        }
        const double rem_deg = target_yaw - yaw;
        if (std::abs(rem_deg) <= kYawAlignTolDeg && unmeasured_dx == 0) {
            if (std::abs(yaw - start_yaw) >= 45.0) {
                (void)cal.record(total_dx, yaw - start_yaw);
            }
            break;
        }

        const int move_sign = (rem_deg >= 0.0) ? 1 : -1;
        const auto ppd = cal.px_per_deg();
        int dx = 0;
        if (unmeasured_dx != 0) {
            const int step_mag =
                !ppd.has_value()
                    ? kYawProbeDx
                    : std::clamp(static_cast<int>(std::lround(12.0 * (*ppd))), 16, kYawLowSensProbeMaxDx);
            dx = move_sign * step_mag;
        } else if (!ppd.has_value()) {
            dx = move_sign * probe_dx;
        } else {
            double step_deg_cmd = 0.0;
            if (std::abs(rem_deg) > kYawTurnStepMaxDeg) {
                step_deg_cmd = static_cast<double>(move_sign) * kYawTurnStepMaxDeg;
            } else if (std::abs(rem_deg) <= kYawTurnApproachDeg) {
                step_deg_cmd = rem_deg * 0.85;
            } else {
                step_deg_cmd = rem_deg * 0.92;
            }
            dx = static_cast<int>(std::lround(step_deg_cmd * (*ppd)));
            const int min_dx = min_yaw_dx(ppd);
            if (std::abs(dx) < min_dx) {
                dx = move_sign * min_dx;
            }
        }

        if (!perform_yaw_drag(ctx, joy, dx, drag_fn) || ctx.should_stop()) {
            return std::nullopt;
        }
        total_dx += dx;
        sleep_yaw_settle(ctx, kYawCameraSettleS);

        Image frame = [&]() {
            if (!ctx.frames) return Image{};
            auto r = ctx.frames->capture();
            return r.ok() ? std::move(r.value) : Image{};
        }();
        if (frame.empty()) {
            break;
        }
        const auto curr_skew = skew_fn(frame.view());
        if (!curr_skew.has_value() || !std::isfinite(*curr_skew)) {
            ++missing_streak;
            unmeasured_dx += dx;
            if (missing_streak >= 3) {
                const double est_ppd = cal.px_per_deg().value_or(fallback_ppd);
                yaw += static_cast<double>(unmeasured_dx) / est_ppd;
                unmeasured_dx = 0;
                const double leftover_deg = target_yaw - yaw;
                if (std::abs(leftover_deg) > kYawAlignTolDeg) {
                    const int leftover_dx = static_cast<int>(std::lround(leftover_deg * est_ppd));
                    if (!perform_yaw_drag(ctx, joy, leftover_dx, drag_fn) || ctx.should_stop()) {
                        return std::nullopt;
                    }
                    sleep_yaw_settle(ctx, kYawCameraSettleS);
                }
                break;
            }
            continue;
        }

        missing_streak = 0;
        const int eff_dx = unmeasured_dx + dx;
        unmeasured_dx = 0;
        const auto est_ppd_for_unwrap = cal.px_per_deg();
        double step_deg = 0.0;
        if (eff_dx != dx && est_ppd_for_unwrap.has_value() &&
            std::abs(static_cast<double>(eff_dx)) / (*est_ppd_for_unwrap) >= 60.0) {
            step_deg = static_cast<double>(eff_dx) / (*est_ppd_for_unwrap);
            yaw += step_deg;
            double delta = std::fmod(-(*curr_skew) - yaw + 45.0, 90.0);
            if (delta < 0.0) {
                delta += 90.0;
            }
            yaw += delta - 45.0;
        } else {
            step_deg = unwrap_yaw_step_deg(prev_skew, *curr_skew, eff_dx);
            (void)cal.record(eff_dx, step_deg);
            if (!cal.px_per_deg().has_value() && static_cast<double>(eff_dx) * step_deg > 0.0) {
                probe_dx_acc += std::abs(eff_dx);
                probe_deg_acc += std::abs(step_deg);
                if (probe_deg_acc >= kYawSampleMinDeg) {
                    (void)cal.record(probe_dx_acc, probe_deg_acc);
                } else if (std::abs(step_deg) < 4.5) {
                    probe_dx = std::min(
                        kYawLowSensProbeMaxDx,
                        static_cast<int>(std::lround(static_cast<double>(probe_dx) * 2.2)));
                }
            }
            yaw += step_deg;
        }

        prev_skew = *curr_skew;

        if (std::abs(step_deg) < 0.8) {
            if (++stall_streak >= 3) {
                break;
            }
        } else {
            stall_streak = 0;
        }
    }

    if (ctx.should_stop()) {
        return std::nullopt;
    }
    if (pitch_restore) {
        (void)lock_top_down_pitch(ctx, joy, 2);
    }
    return align_camera_to_line_closed_loop(
        ctx, joy, cal, skew_fn, /*max_iters=*/6, kYawAlignTolDeg, drag_fn, pitch_restore);
}

bool looks_like_corner_180_overshoot(double ahead_px,
                                     double behind_px,
                                     bool opposite_branch_at_feet,
                                     bool expected_back_branch_at_feet,
                                     int quarter_turn,
                                     double leg_goes_on_px) noexcept {
    if (quarter_turn == 0 || std::abs(quarter_turn) >= 2) {
        return false;
    }
    return ahead_px >= leg_goes_on_px && behind_px < leg_goes_on_px &&
           opposite_branch_at_feet && !expected_back_branch_at_feet;
}

} // namespace petit
