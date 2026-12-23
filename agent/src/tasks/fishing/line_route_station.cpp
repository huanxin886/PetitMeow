#include "line_route_internal.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <vector>

#include "petit/common/vision/connected_components.hpp"

namespace petit::line_route_detail {
namespace {

constexpr int kTaskDaySMin = 70;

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

constexpr double kSandDuskSoilSRatio = 0.72;
constexpr double kSandDuskSoilVRatio = 1.6;
constexpr int kSandDuskGreyHLow = 14;
constexpr int kSandDuskGreyHHigh = 165;
constexpr int kSandDuskGreySAnyH = 35;
constexpr int kSandDuskGreyVMin = 60;
constexpr int kSandDuskGreyVMax = 130;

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

int median_int(std::vector<int>& values) {
    const std::size_t mid = values.size() / 2;
    std::nth_element(values.begin(), values.begin() + static_cast<std::ptrdiff_t>(mid), values.end());
    return values[mid];
}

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

} // namespace

Track::Track(const ImageView& line,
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
ArmRing Track::arms(double radius, double scale) const {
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

int Track::arm_component(Point arm) const {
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

} // namespace petit::line_route_detail
