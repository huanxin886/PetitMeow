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

#include "petit/nav/pose_estimator.hpp"
#include "petit/paving.hpp"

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
            // 排斥大片沙滩或相邻拼接的长条沙土块。
            if (bw > kTaskMaxBoxW720 || bh > kTaskMaxBoxH720 ||
                span_across > 135.0 || span_along > 115.0) {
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

} // namespace

Point route_feet(const CoordMapper& mapper) {
    return mapper.has_point("route_feet") ? mapper.point("route_feet")
                                          : mapper.map_point({Anchor::Center, 0, 60});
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
                              bool returning) {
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
        painted_scene = extract_white_line_scene(frame, roi, light, scale);
        line = painted_scene.line_full;
        out.mask = painted_scene.road_full;
    } else {
        line = detect_paving(frame, out.feet, material, custom_hsv, &out.mask);
    }
    if (line.empty()) return out;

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

bool route_frame_changed(const ImageView& prev, const ImageView& cur) {
    if (prev.empty() || cur.empty() || prev.width() != cur.width() ||
        prev.height() != cur.height() || prev.channels() != cur.channels()) {
        return false;
    }
    const int x0 = cur.width() / 5;
    const int x1 = cur.width() - x0;
    int changes = 0;
    for (int y = cur.height() / 6; y < cur.height() * 5 / 6; y += 2) {
        for (int x = x0; x < x1; x += 2) {
            const auto* p = prev.ptr(x, y);
            const auto* q = cur.ptr(x, y);
            for (int c = 0; c < std::min(3, cur.channels()); ++c) {
                if (std::abs(static_cast<int>(p[c]) - static_cast<int>(q[c])) <= 3) continue;
                if (++changes >= 8) return true;
                break;
            }
        }
    }
    return false;
}

RouteMotionSample route_motion_detail(const ImageView& prev, const ImageView& cur) {
    RouteMotionSample sample{};
    sample.frame_changed = route_frame_changed(prev, cur);
    if (!sample.frame_changed) {
        sample.status = RouteMotionStatus::Unknown;
        return sample;
    }
    const auto vo = nav::VisualOdometry2D{}.estimate(prev, cur);
    sample.vo_dx_px = vo.dx_px;
    sample.vo_dy_px = vo.dy_px;
    sample.texture_score = vo.texture_score;
    sample.inlier_cells = vo.inlier_cells;
    if (!vo.valid || vo.match_failed || vo.texture_score < 0.15 || vo.inlier_cells < 4) {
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

} // namespace petit
