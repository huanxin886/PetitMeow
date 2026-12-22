#include "side_internal.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <limits>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "petit/common/vision/color.hpp"

namespace petit::nav {
namespace {

using namespace side_detail;

// 沙土砖常量。
constexpr float kTexMax = 9.0f;
constexpr double kColFrac = 0.35;
constexpr int kGapMerge = 8;
constexpr double kRoadMargin = 60.0;
constexpr int kTileWMin = 45;
constexpr int kTileWMax = 135;
constexpr int kTilePartMin = 22;
constexpr int kPartBesideCharMin = 34;
constexpr double kWbLLo = 0.50;
constexpr double kWbLHi = 1.10;
constexpr double kWbAMin = -6.0;
constexpr double kWbBMin = 12.0;

// 帧间位移常量。
constexpr double kVoMinResponse = 0.08;
constexpr int kVoMinSpan = 180;
constexpr double kTileShiftMax = 130.0;
constexpr double kTileShiftTol = 16.0;
constexpr double kTileEdgePad = 50.0;

std::optional<SideRoad> find_side_road_impl(const std::vector<std::uint8_t>& lab,
                                            const std::vector<float>& tex) {
    const auto& hudm = side_hud_mask();
    const auto& bins = side_road_bins();
    const int Y = kSideRoadSearchY1 - kSideRoadSearchY0;
    std::vector<std::pair<double, double>> cands;
    std::vector<LabPixelF> col_prof(static_cast<std::size_t>(Y));
    std::array<std::uint8_t, kSideRoadBin> b_tmp{};

    for (int x0 : bins) {
        for (int ry = 0; ry < Y; ++ry) {
            const int y = kSideRoadSearchY0 + ry;
            const std::size_t row_off = static_cast<std::size_t>(y) * kSideNormW;
            for (int c = 0; c < 3; ++c) {
                for (int k = 0; k < kSideRoadBin; ++k) {
                    b_tmp[k] = lab[(row_off + x0 + k) * 3 + c];
                }
                std::sort(b_tmp.begin(), b_tmp.end());
                const float med = 0.5f * (b_tmp[kSideRoadBin / 2 - 1] + b_tmp[kSideRoadBin / 2]);
                if (c == 0) col_prof[ry].L = med;
                else if (c == 1) col_prof[ry].A = med;
                else col_prof[ry].B = med;
            }
        }
        auto ev = eval_profile_1d(col_prof);
        for (int ry = 0; ry < Y; ++ry) {
            if (!ev.valid[ry]) continue;
            const std::size_t row_off = static_cast<std::size_t>(kSideRoadSearchY0 + ry) * kSideNormW;
            int hud_cnt = 0;
            for (int k = 0; k < kSideRoadBin; ++k) {
                if (hudm[row_off + x0 + k] != 0) ++hud_cnt;
            }
            if (hud_cnt * 2 > kSideRoadBin) {
                ev.valid[ry] = 0;
                ev.score[ry] = -std::numeric_limits<double>::infinity();
            }
        }
        // 取该列前 kCandsPerCol 个 NMS 峰值（间隔 12 行）。
        for (int p = 0; p < kCandsPerCol; ++p) {
            int best_j = -1;
            double best_s = -std::numeric_limits<double>::infinity();
            for (int ry = 0; ry < Y; ++ry) {
                if (ev.valid[ry] && ev.score[ry] > best_s) {
                    best_s = ev.score[ry];
                    best_j = ry;
                }
            }
            if (best_j < 0) break;
            cands.emplace_back(static_cast<double>(x0) + kSideRoadBin * 0.5,
                               static_cast<double>(kSideRoadSearchY0 + best_j));
            for (int ry = std::max(0, best_j - 12); ry <= std::min(Y - 1, best_j + 12); ++ry) {
                ev.valid[ry] = 0;
                ev.score[ry] = -std::numeric_limits<double>::infinity();
            }
        }
    }

    const auto fit = fit_side_road_line(cands);
    if (!fit.has_value()) {
        return std::nullopt;
    }

    std::set<int> road_cols;
    for (const auto& [px, _] : fit->inliers) {
        road_cols.insert(static_cast<int>(std::lround(px - kSideRoadBin * 0.5)));
    }

    SideRoad road;
    road.y = fit->y0;
    road.k = fit->k;
    road.pts = fit->inliers;
    road.left = scan_side_end("left", road.y, road.k, road_cols, tex, hudm);
    road.right = scan_side_end("right", road.y, road.k, road_cols, tex, hudm);

    auto probe_end_turn = [&](SideRoadEnd& e, std::string_view side) {
        if (!e.x.has_value() || (e.reason != "stop" && e.reason != "hidden")) {
            return;
        }
        const double ye = road.y + road.k * (*e.x - kSideOx);
        double lo = *e.x - 60.0;
        double hi = *e.x + 60.0;
        if (e.reason == "hidden") {
            if (side == "right") hi += kHiddenTurnExtra;
            else lo -= kHiddenTurnExtra;
        }
        double best_frac = 0.0;
        std::string best_turn;
        std::optional<double> best_xm;
        const std::array<std::tuple<const char*, double, double>, 2> probes{{
            {"up", ye - 35.0, ye - kVertSearch},
            {"down", ye + 35.0, ye + kVertSearch},
        }};
        for (const auto& [name, y_from, y_to] : probes) {
            const auto [frac, xm] = detect_vertical_road(lab, lo, hi, y_from, y_to);
            if (frac >= kVertMinFrac && xm.has_value() && frac > best_frac) {
                best_frac = frac;
                best_turn = name;
                best_xm = xm;
            }
        }
        if (!best_turn.empty()) {
            e.turn = best_turn;
            e.turn_x = best_xm;
        }
    };
    probe_end_turn(road.left, "left");
    probe_end_turn(road.right, "right");

    // 脚下竖路（正站在拐角上，或刚转完弯的来路）。
    const std::array<std::tuple<const char*, double, double>, 2> feet_probes{{
        {"up", static_cast<double>(kSideCharY0 - 4), static_cast<double>(kSideCharY0 - 164)},
        {"down", static_cast<double>(kSideCharY1 + 4), static_cast<double>(kSideCharY1 + 164)},
    }};
    for (const auto& [name, y_from, y_to] : feet_probes) {
        const auto [frac, xm] = detect_vertical_road(lab, kSideOx - 110.0, kSideOx + 110.0, y_from, y_to);
        if (frac >= kVertMinFrac && xm.has_value()) {
            road.feet_turn.emplace_back(name);
            road.feet_x[name] = *xm;
        }
    }
    return road;
}

std::optional<std::array<float, 3>> sample_line_color(const std::vector<std::uint8_t>& lab,
                                                      const SideRoad& road) {
    std::vector<float> Ls, As, Bs;
    for (const auto& [px, _] : road.pts) {
        const int x = static_cast<int>(px);
        const int y = static_cast<int>(std::lround(road.y_at(px)));
        if (y < 1 || y >= kSideNormH - 1) continue;
        for (int dy = -1; dy <= 1; ++dy) {
            for (int dx : {-2, 0, 2}) {
                const int nx = std::clamp(x + dx, 0, kSideNormW - 1);
                const std::size_t idx = (static_cast<std::size_t>(y + dy) * kSideNormW + nx) * 3;
                Ls.push_back(static_cast<float>(lab[idx + 0]));
                As.push_back(static_cast<float>(lab[idx + 1]));
                Bs.push_back(static_cast<float>(lab[idx + 2]));
            }
        }
    }
    if (Ls.size() < 6 * 9) {
        return std::nullopt;
    }
    auto med = [](std::vector<float>& v) -> float {
        std::sort(v.begin(), v.end());
        const std::size_t n = v.size();
        return (n % 2 == 1) ? v[n / 2] : 0.5f * (v[n / 2 - 1] + v[n / 2]);
    };
    return std::array<float, 3>{med(Ls), med(As), med(Bs)};
}

std::vector<SideTile> find_side_tiles_impl(const SideRoad& road,
                                           const std::vector<std::uint8_t>& lab,
                                           const std::vector<float>& tex) {
    const auto line = sample_line_color(lab, road);
    if (!line.has_value()) {
        return {};
    }
    const int l_lo = std::max(0, static_cast<int>(std::ceil(kWbLLo * (*line)[0])));
    const int l_hi = std::min(255, static_cast<int>(std::floor(kWbLHi * (*line)[0])));
    const int a_lo = std::max(0, static_cast<int>(std::ceil((*line)[1] + kWbAMin)));
    const int b_lo = std::max(0, static_cast<int>(std::ceil((*line)[2] + kWbBMin)));

    const auto& hudm = side_hud_mask();
    const double lo = (road.left.reason == "edge")
                          ? 0.0
                          : (road.left.x.value_or(static_cast<double>(kSideCharX0)) - kRoadMargin);
    const double hi = (road.right.reason == "edge")
                          ? static_cast<double>(kSideNormW)
                          : (road.right.x.value_or(static_cast<double>(kSideCharX1)) + kRoadMargin);
    const double nominal = 0.5 * (kTileWMin + kTileWMax);

    std::vector<SideTile> out;
    for (int side : {1, -1}) {
        std::vector<float> sig(kSideNormW, std::numeric_limits<float>::quiet_NaN());
        std::vector<double> yc_arr(kSideNormW, 0.0);
        for (int x = 0; x < kSideNormW; ++x) {
            const double yc = road.y_at(static_cast<double>(x)) - static_cast<double>(side) * kSideTileDy;
            yc_arr[x] = yc;
            const int yc_i = static_cast<int>(std::lround(yc));
            int seen_cnt = 0;
            int sand_cnt = 0;
            int char_cnt = 0;
            for (int dy = -kSideTileHalfH; dy < kSideTileHalfH; ++dy) {
                const int y = yc_i + dy;
                if (y < 0 || y >= kSideNormH) continue;
                const bool in_char = (x >= kSideCharX0 && x < kSideCharX1 && y >= kSideCharY0 && y < kSideCharY1);
                if (in_char) {
                    ++char_cnt;
                    continue;
                }
                const std::size_t pix = static_cast<std::size_t>(y) * kSideNormW + x;
                if (hudm[pix] != 0) continue;
                ++seen_cnt;
                if (tex[pix] < kTexMax) {
                    const std::uint8_t L = lab[pix * 3 + 0];
                    const std::uint8_t A = lab[pix * 3 + 1];
                    const std::uint8_t B = lab[pix * 3 + 2];
                    if (L >= l_lo && L <= l_hi && A >= a_lo && B >= b_lo) {
                        ++sand_cnt;
                    }
                }
            }
            if (char_cnt <= kSideTileHalfH && seen_cnt >= std::max(4, kSideTileHalfH / 2)) {
                sig[x] = static_cast<float>(sand_cnt) / static_cast<float>(seen_cnt);
            }
        }

        std::vector<std::pair<int, int>> runs;
        int x = 0;
        while (x < kSideNormW) {
            if (std::isnan(sig[x]) || sig[x] < static_cast<float>(kColFrac)) {
                ++x;
                continue;
            }
            const int a = x;
            while (x < kSideNormW && !std::isnan(sig[x]) && sig[x] >= static_cast<float>(kColFrac)) {
                ++x;
            }
            if (!runs.empty() && a - runs.back().second <= kGapMerge) {
                runs.back().second = x;
            } else {
                runs.emplace_back(a, x);
            }
        }

        for (const auto& [a, b] : runs) {
            const int w = b - a;
            double xc = 0.5 * static_cast<double>(a + b);
            if (xc < lo || xc > hi) continue;
            const bool nan_left = (a > 0 && std::isnan(sig[a - 1]));
            const bool nan_right = (b < kSideNormW && std::isnan(sig[std::min(kSideNormW - 1, b)]));
            const bool at_edge = (a <= 1 || b >= kSideNormW - 1);
            std::string kind;
            if (w >= kTileWMin && w <= kTileWMax && !nan_left && !nan_right && !at_edge) {
                kind = "full";
            } else if (w >= kTilePartMin && w < kTileWMax && (nan_left || nan_right || at_edge)) {
                const bool beside_char =
                    (nan_left && std::abs(a - kSideCharX1) <= 3) ||
                    (nan_right && std::abs(b - kSideCharX0) <= 3);
                if (beside_char && w < kPartBesideCharMin) {
                    continue;
                }
                kind = "part";
                if (w < kTileWMin) {
                    if (nan_right || b >= kSideNormW - 1) {
                        xc = static_cast<double>(a) + 0.5 * nominal;
                    } else if (nan_left || a <= 1) {
                        xc = static_cast<double>(b) - 0.5 * nominal;
                    }
                }
            } else {
                continue;
            }
            double sum_f = 0.0;
            int cnt_f = 0;
            for (int col = a; col < b; ++col) {
                if (!std::isnan(sig[col])) {
                    sum_f += sig[col];
                    ++cnt_f;
                }
            }
            const int x_idx = std::clamp(static_cast<int>(xc), 0, kSideNormW - 1);
            out.push_back(SideTile{
                xc,
                yc_arr[x_idx],
                w,
                std::move(kind),
                side,
                cnt_f > 0 ? (sum_f / static_cast<double>(cnt_f)) : 0.0,
            });
        }
    }
    return out;
}

} // namespace

std::vector<SideTile> SideSight::tiles_on(int side) const {
    std::vector<SideTile> out;
    for (const auto& t : tiles) {
        if (t.side == side) {
            out.push_back(t);
        }
    }
    std::sort(out.begin(), out.end(), [](const SideTile& a, const SideTile& b) {
        return a.x < b.x;
    });
    return out;
}

double skew_from_side_slope(double slope) noexcept {
    constexpr double kForeshorten = 0.85;
    const double ang4 = 4.0 * std::atan2(slope / kForeshorten, 1.0);
    return 0.25 * std::atan2(std::sin(ang4), std::cos(ang4)) * (180.0 / kPi);
}

double side_pitch_at(double y) noexcept {
    return kSidePitchRoad + (y - kSideOy) * kPitchSlope;
}

bool detect_side_forward_road(const ImageView& frame) {
    Image norm = resize_to_norm_720(frame);
    if (norm.empty()) {
        return false;
    }
    const auto lab = compute_lab_u8(norm.view());
    const auto [frac, xm] = detect_vertical_road(
        lab, kSideOx - 110.0, kSideOx + 110.0, static_cast<double>(kSideCharY0 - 4), static_cast<double>(kSideCharY0 - 204));
    return frac >= kVertMinFrac && xm.has_value();
}

SideSight see_side_frame(const ImageView& frame) {
    const auto t0 = std::chrono::steady_clock::now();
    SideSight out{};
    Image norm = resize_to_norm_720(frame);
    if (norm.empty()) {
        return out;
    }
    const auto lab = compute_lab_u8(norm.view());
    const auto tex = compute_texture(norm.view());
    out.road = find_side_road_impl(lab, tex);
    if (out.road.has_value()) {
        out.tiles = find_side_tiles_impl(*out.road, lab, tex);
    }
    const auto t1 = std::chrono::steady_clock::now();
    out.ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    return out;
}

std::optional<double> side_tile_shift(const std::vector<std::pair<double, double>>& prev_tiles,
                                      const std::vector<std::pair<double, double>>& cur_tiles,
                                      int direction) {
    auto usable = [](double x) noexcept -> bool {
        return x > kTileEdgePad && x < (kSideNormW - kTileEdgePad) &&
               !(x > (kSideCharX0 - kTileEdgePad) && x < (kSideCharX1 + kTileEdgePad));
    };
    std::vector<std::pair<double, double>> a;
    for (const auto& p : prev_tiles) {
        if (usable(p.first)) a.push_back(p);
    }
    const int need = (direction != 0) ? 1 : 2;
    if (static_cast<int>(a.size()) < need || cur_tiles.empty()) {
        return std::nullopt;
    }

    std::vector<double> cands;
    for (const auto& [xa, _] : a) {
        for (const auto& [xb, __] : cur_tiles) {
            const double d = xb - xa;
            if (std::abs(d) > kTileShiftMax) continue;
            if (direction != 0 && d * static_cast<double>(direction) > 8.0) continue;
            cands.push_back(std::round(d * 10.0) / 10.0);
        }
    }
    std::sort(cands.begin(), cands.end());
    cands.erase(std::unique(cands.begin(), cands.end()), cands.end());

    bool has_best = false;
    int best_cnt = -1;
    double best_neg_err = -1e18;
    double best_d = 0.0;

    for (double d : cands) {
        int cnt = 0;
        double err_sum = 0.0;
        for (const auto& [xa, _] : a) {
            const double xs = xa + d;
            if (!usable(xs)) continue;
            double min_r = 1e18;
            for (const auto& [xb, __] : cur_tiles) {
                min_r = std::min(min_r, std::abs(xb - xs));
            }
            if (min_r <= kTileShiftTol) {
                ++cnt;
                err_sum += min_r;
            }
        }
        if (cnt < need) continue;
        const double neg_err = -err_sum;
        if (!has_best || cnt > best_cnt || (cnt == best_cnt && neg_err > best_neg_err)) {
            has_best = true;
            best_cnt = cnt;
            best_neg_err = neg_err;
            best_d = d;
        }
    }
    if (!has_best) {
        return std::nullopt;
    }

    double sum_ds = 0.0;
    int cnt_ds = 0;
    for (const auto& [xa, ya] : a) {
        const double xs = xa + best_d;
        if (!usable(xs)) continue;
        double best_xb = 0.0;
        double min_r = 1e18;
        for (const auto& [xb, _] : cur_tiles) {
            const double r = std::abs(xb - xs);
            if (r < min_r) {
                min_r = r;
                best_xb = xb;
            }
        }
        if (min_r <= kTileShiftTol) {
            sum_ds += (best_xb - xa) * (kSidePitchRoad / side_pitch_at(ya));
            ++cnt_ds;
        }
    }
    if (cnt_ds < need) {
        return std::nullopt;
    }
    return sum_ds / static_cast<double>(cnt_ds);
}

SideGroundShift side_ground_shift(const ImageView& prev, const ImageView& cur) {
    Image na = resize_to_norm_720(prev);
    Image nb = resize_to_norm_720(cur);
    if (na.empty() || nb.empty()) {
        return {};
    }
    auto to_gray = [](const ImageView& img) {
        std::vector<float> g(static_cast<std::size_t>(kSideNormW) * kSideNormH, 0.0f);
        for (int y = 0; y < kSideNormH; ++y) {
            const std::uint8_t* r = img.row(y);
            for (int x = 0; x < kSideNormW; ++x) {
                g[static_cast<std::size_t>(y) * kSideNormW + x] =
                    static_cast<float>(common::luma_rec601(r[x * 3 + 0], r[x * 3 + 1], r[x * 3 + 2]));
            }
        }
        return g;
    };
    const auto ga = to_gray(na.view());
    const auto gb = to_gray(nb.view());
    const auto& hudm = side_hud_mask();

    // 在非角色、非 HUD 的行带内用一维垂直投影归一化互相关估计水平平移 dx（快速且抗纵向微扰）。
    auto band_estimate = [&](int y0, int y1, int x0, int x1) -> std::optional<SideGroundShift> {
        int best_a = 0, best_b = 0, cur_a = -1;
        for (int x = x0; x <= x1; ++x) {
            bool bad = (x == x1);
            if (!bad) {
                int hud_cnt = 0;
                for (int y = y0; y < y1; ++y) {
                    if (hudm[static_cast<std::size_t>(y) * kSideNormW + x] != 0) ++hud_cnt;
                }
                bad = (hud_cnt * 100 >= (y1 - y0));
            }
            if (!bad && cur_a < 0) cur_a = x;
            else if (bad && cur_a >= 0) {
                if (x - cur_a > best_b - best_a) {
                    best_a = cur_a;
                    best_b = x;
                }
                cur_a = -1;
            }
        }
        const int span = best_b - best_a;
        if (span < kVoMinSpan) {
            return std::nullopt;
        }
        std::vector<double> pa(static_cast<std::size_t>(span), 0.0);
        std::vector<double> pb(static_cast<std::size_t>(span), 0.0);
        for (int i = 0; i < span; ++i) {
            double sa = 0.0, sb = 0.0;
            for (int y = y0; y < y1; y += 2) {
                const std::size_t off = static_cast<std::size_t>(y) * kSideNormW + (best_a + i);
                sa += ga[off];
                sb += gb[off];
            }
            pa[i] = sa;
            pb[i] = sb;
        }
        const int max_lag = std::min(110, span / 3);
        auto ncc_at = [&](int lag) -> double {
            const int i0 = std::max(0, -lag);
            const int i1 = std::min(span, span - lag);
            const int n = i1 - i0;
            if (n < 60) return -1.0;
            double ma = 0.0, mb = 0.0;
            for (int i = i0; i < i1; ++i) {
                ma += pa[i];
                mb += pb[i + lag];
            }
            ma /= n;
            mb /= n;
            double num = 0.0, da = 0.0, db = 0.0;
            for (int i = i0; i < i1; ++i) {
                const double va = pa[i] - ma;
                const double vb = pb[i + lag] - mb;
                num += va * vb;
                da += va * va;
                db += vb * vb;
            }
            const double denom = std::sqrt(da * db);
            return (denom > 1e-6) ? (num / denom) : 0.0;
        };

        int best_lag = 0;
        double best_r = -1.0;
        for (int lag = -max_lag; lag <= max_lag; lag += 2) {
            const double r = ncc_at(lag);
            if (r > best_r) {
                best_r = r;
                best_lag = lag;
            }
        }
        for (int lag = std::max(-max_lag, best_lag - 2); lag <= std::min(max_lag, best_lag + 2); ++lag) {
            const double r = ncc_at(lag);
            if (r > best_r) {
                best_r = r;
                best_lag = lag;
            }
        }
        if (best_r < kVoMinResponse) {
            return std::nullopt;
        }
        const double scale_k = kSidePitchRoad / side_pitch_at(0.5 * (y0 + y1));
        return SideGroundShift{static_cast<double>(best_lag) * scale_k, 0.0, best_r};
    };

    const std::array<std::pair<int, int>, 2> primary_bands{{{320, 440}, {400, 500}}};
    std::vector<SideGroundShift> est;
    auto run_bands = [&](const auto& bands) {
        for (const auto& [y0, y1] : bands) {
            for (const auto& [x0, x1] : std::array<std::pair<int, int>, 2>{{{0, kSideCharX0}, {kSideCharX1, kSideNormW}}}) {
                if (auto e = band_estimate(y0, y1, x0, x1); e.has_value()) {
                    est.push_back(*e);
                }
            }
        }
    };
    run_bands(primary_bands);
    if (est.empty()) {
        const std::array<std::pair<int, int>, 1> fallback_bands{{{500, 620}}};
        run_bands(fallback_bands);
    }
    if (est.empty()) {
        return {};
    }
    std::sort(est.begin(), est.end(), [](const SideGroundShift& a, const SideGroundShift& b) {
        return a.dx < b.dx;
    });
    double total_w = 0.0;
    for (const auto& e : est) total_w += e.confidence;
    double acc = 0.0;
    double med_dx = est[est.size() / 2].dx;
    for (const auto& e : est) {
        acc += e.confidence;
        if (acc >= 0.5 * total_w) {
            med_dx = e.dx;
            break;
        }
    }
    double max_conf = 0.0;
    for (const auto& e : est) {
        if (std::abs(e.dx - med_dx) <= 3.0) {
            max_conf = std::max(max_conf, e.confidence);
        }
    }
    return SideGroundShift{med_dx, 0.0, max_conf};
}

} // namespace petit::nav
