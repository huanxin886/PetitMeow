#include "petit/common/text/ascii_str.hpp"
#include "petit/common/text/number_parse.hpp"
#include "petit/common/vision/connected_components.hpp"
#include "petit/perception/onnx/chop_viewgen_ai.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>
#include <numbers>
#include <string>
#include <vector>

namespace petit {
namespace {

constexpr double kPi = std::numbers::pi;
constexpr double kLegacyFullSpanDy = 1680.0;
constexpr double kRefW = 1280.0;
constexpr double kRefH = 720.0;
constexpr int kRefWi = 1280;
constexpr int kRefHi = 720;

// 归一化 1280x720 低视角后退砍树几何常量（对齐 PR #787）。
constexpr double kFeetX = 640.0;
constexpr double kFeetY = 560.0;
constexpr int kRailYMin = 582;
constexpr int kRailYMax = 716;
constexpr int kRailXMin = 430;
constexpr int kRailXMax = 850;
constexpr int kRailMaxRowSpan = 120;
constexpr int kRailMinFitRows = 10;
constexpr double kRailInlierTolPx = 14.0;
constexpr int kBottomContinueY = 678;
constexpr int kBottomContinueMinPx = 140;
constexpr int kStubXMin = 530;
constexpr int kStubXMax = 750;
constexpr int kStubMinPx = 80;

constexpr int kBranchYMin = 520;
constexpr int kBranchYMax = 720;
constexpr int kBranchMinSpanX = 180;
constexpr int kBranchLeftX = 540;
constexpr int kBranchRightX = 740;
constexpr int kBranchMinPx = 1100;
constexpr double kBranchMinDominance = 2.0;

constexpr int kDeadEndMinWlPx = 140;
constexpr int kDeadEndSoilXMin = 500;
constexpr int kDeadEndSoilXMax = 780;
constexpr int kDeadEndMaxBottomSoilPx = 180;
constexpr int kDeadEndMaxWlY = 692;

constexpr int kTileAreaMin = 420;
constexpr int kTileAreaMax = 26000;
constexpr double kTileCyMin = 450.0;
constexpr double kTileAbsDxMin = 75.0;
constexpr double kTileAbsDxMax = 420.0;
constexpr double kTileMergeDy = 36.0;
constexpr double kTileMergeDx = 140.0;
constexpr double kTileReadyYMin = 530.0;
constexpr double kTileReadyYMax = 574.0;
constexpr double kTileReadyTargetY = 550.0;
constexpr double kTileApproachYMax = 665.0;

// 可分离矩形结构元 1D 膨胀/腐蚀（O(W*H)）：纵向改为行主序滑动累加，配合 thread_local 缓冲避免每帧堆分配。
template <bool Erode>
inline bool morph_hit(std::uint8_t v) noexcept {
    return Erode ? (v == 0) : (v != 0);
}

template <bool Erode>
inline std::uint8_t morph_out(int count) noexcept {
    return Erode ? ((count == 0) ? 255 : 0) : ((count > 0) ? 255 : 0);
}

template <bool Erode>
void morph_rect_into(const ImageView& src,
                     int kw,
                     int kh,
                     std::vector<std::uint8_t>& tmp,
                     std::vector<int>& col_sum,
                     std::vector<std::uint8_t>& dst) {
    const int w = src.width();
    const int h = src.height();
    const std::size_t total = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    if (tmp.size() < total) tmp.resize(total);
    if (dst.size() < total) dst.resize(total);
    if (col_sum.size() < static_cast<std::size_t>(w)) col_sum.resize(static_cast<std::size_t>(w));
    const int rx = std::max(0, kw / 2);
    const int ry = std::max(0, kh / 2);

    for (int y = 0; y < h; ++y) {
        const std::uint8_t* srow = src.row(y);
        std::uint8_t* drow = tmp.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        int count = 0;
        const int init_end = std::min(w - 1, rx);
        for (int x = 0; x <= init_end; ++x) {
            if (morph_hit<Erode>(srow[x])) ++count;
        }
        for (int x = 0; x < w; ++x) {
            drow[x] = morph_out<Erode>(count);
            const int rem = x - rx;
            if (rem >= 0 && morph_hit<Erode>(srow[rem])) --count;
            const int add = x + rx + 1;
            if (add < w && morph_hit<Erode>(srow[add])) ++count;
        }
    }

    std::fill_n(col_sum.begin(), w, 0);
    const int init_y_end = std::min(h - 1, ry);
    for (int y = 0; y <= init_y_end; ++y) {
        const std::uint8_t* trow = tmp.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        for (int x = 0; x < w; ++x) {
            if (morph_hit<Erode>(trow[x])) ++col_sum[x];
        }
    }
    for (int y = 0; y < h; ++y) {
        std::uint8_t* drow = dst.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        for (int x = 0; x < w; ++x) {
            drow[x] = morph_out<Erode>(col_sum[x]);
        }
        const int rem = y - ry;
        if (rem >= 0) {
            const std::uint8_t* rrow = tmp.data() + static_cast<std::size_t>(rem) * static_cast<std::size_t>(w);
            for (int x = 0; x < w; ++x) {
                if (morph_hit<Erode>(rrow[x])) --col_sum[x];
            }
        }
        const int add = y + ry + 1;
        if (add < h) {
            const std::uint8_t* arow = tmp.data() + static_cast<std::size_t>(add) * static_cast<std::size_t>(w);
            for (int x = 0; x < w; ++x) {
                if (morph_hit<Erode>(arow[x])) ++col_sum[x];
            }
        }
    }
}

struct MorphScratch {
    std::vector<std::uint8_t> tmp;
    std::vector<std::uint8_t> dilated;
    std::vector<std::uint8_t> closed;
    std::vector<int> col_sum;
};

// 返回指针仅在当前线程下次调用 morph_close_rect_scratch 前有效，供紧邻的连通域扫描零拷贝复用。
const std::uint8_t* morph_close_rect_scratch(const ImageView& src, int kw, int kh) {
    const int w = src.width();
    const int h = src.height();
    if (w <= 0 || h <= 0) return nullptr;
    thread_local MorphScratch scratch;
    morph_rect_into<false>(src, kw, kh, scratch.tmp, scratch.col_sum, scratch.dilated);
    const ImageView dilated_view(scratch.dilated.data(), w, h, 1, w);
    morph_rect_into<true>(dilated_view, kw, kh, scratch.tmp, scratch.col_sum, scratch.closed);
    return scratch.closed.data();
}

constexpr bool is_ref_size(int w, int h) noexcept {
    return w == kRefWi && h == kRefHi;
}

inline int scale_coord(int ref_val, double scale) noexcept {
    return static_cast<int>(std::lround(static_cast<double>(ref_val) / scale));
}

inline int scale_count_to_ref(int raw_cnt, double area_scale) noexcept {
    return static_cast<int>(std::lround(static_cast<double>(raw_cnt) * area_scale));
}

inline int scaled_odd_kernel(int ref_k, double scale) noexcept {
    int k = std::max(1, static_cast<int>(std::lround(static_cast<double>(ref_k) / scale)));
    if ((k % 2) == 0) ++k;
    return k;
}

struct LinearFit {
    bool ok = false;
    double slope = 0.0;     // dx / dy
    double intercept = 0.0; // x = slope * y + intercept
    int inliers = 0;
};

LinearFit fit_line_x_of_y(const std::vector<double>& ys,
                          const std::vector<double>& xs,
                          int min_fit_rows = kRailMinFitRows) {
    LinearFit out{};
    const std::size_t n = ys.size();
    if (n < static_cast<std::size_t>(min_fit_rows)) return out;
    double my = 0.0;
    double mx = 0.0;
    for (std::size_t i = 0; i < n; ++i) {
        my += ys[i];
        mx += xs[i];
    }
    my /= static_cast<double>(n);
    mx /= static_cast<double>(n);
    double num = 0.0;
    double den = 0.0;
    for (std::size_t i = 0; i < n; ++i) {
        const double dy = ys[i] - my;
        num += dy * (xs[i] - mx);
        den += dy * dy;
    }
    if (den < 1e-6) return out;
    out.slope = num / den;
    out.intercept = mx - out.slope * my;
    out.inliers = static_cast<int>(n);
    out.ok = true;
    return out;
}

} // namespace

std::optional<double> normalize_low_angle_pitch_u(double val) noexcept {
    if (!std::isfinite(val) || val < 0.0) return std::nullopt;
    if (val == 0.0) return 0.0;
    if (val > 100.0) {
        val /= kLegacyFullSpanDy;
    } else if (val > 1.0) {
        val /= 100.0;
    }
    if (val < 0.15 || val > 0.95) return std::nullopt;
    return val;
}

std::optional<double> parse_low_angle_pitch_u(std::string_view raw) noexcept {
    const std::string_view trimmed = common::trim_ascii_view(raw);
    if (trimmed.empty()) return 0.55;
    const auto val = common::parse_double(trimmed);
    if (!val.has_value()) return std::nullopt;
    return normalize_low_angle_pitch_u(*val);
}

bool is_valid_low_angle_pitch_u(double val) noexcept {
    return std::isfinite(val) && (val == 0.0 || (val >= 0.15 && val <= 0.95));
}

void BackwardChopMemory::remember_chopped(const LowAngleTile& tile) {
    if (tile.side == 0) return;
    for (auto& e : entries_) {
        if (e.side == tile.side &&
            std::abs(e.pred_cy - tile.cy) <= kSameRowAbsorbDyPx &&
            std::abs(e.pred_dx - tile.dx_from_feet) <= kLateralTolPx) {
            e.pred_dx = tile.dx_from_feet;
            e.pred_cy = tile.cy;
            e.missed_frames = 0;
            return;
        }
    }
    entries_.push_back(Entry{tile.side, tile.dx_from_feet, tile.cy, 0});
}

void BackwardChopMemory::advance_backward(double shift_px) {
    for (auto& e : entries_) {
        e.pred_cy -= shift_px;
    }
    entries_.erase(std::remove_if(entries_.begin(), entries_.end(), [](const Entry& e) {
        return e.pred_cy < kForgetY;
    }), entries_.end());
}

void BackwardChopMemory::observe(const std::vector<LowAngleTile>& visible_tiles) {
    for (auto& e : entries_) {
        bool matched = false;
        double best_dist = std::numeric_limits<double>::infinity();
        const LowAngleTile* best_tile = nullptr;
        for (const auto& t : visible_tiles) {
            if (t.side != e.side) continue;
            const double dy = e.pred_cy - t.cy;
            const double dx = std::abs(t.dx_from_feet - e.pred_dx);
            if (dx <= kLateralTolPx && dy >= -kDownwardTolPx && dy <= kUpwardMaxPx) {
                const double dist = std::abs(dy) + 0.35 * dx;
                if (dist < best_dist) {
                    best_dist = dist;
                    best_tile = &t;
                    matched = true;
                }
            }
        }
        if (matched && best_tile != nullptr) {
            e.pred_cy = best_tile->cy;
            e.pred_dx = best_tile->dx_from_feet;
            e.missed_frames = 0;
        } else {
            ++e.missed_frames;
        }
    }
    entries_.erase(std::remove_if(entries_.begin(), entries_.end(), [](const Entry& e) {
        return e.pred_cy < kForgetY || e.missed_frames >= 6;
    }), entries_.end());
}

bool BackwardChopMemory::is_chopped(const LowAngleTile& tile) const noexcept {
    for (const auto& e : entries_) {
        if (e.side != tile.side) continue;
        const double dy = e.pred_cy - tile.cy;
        const double dx = std::abs(tile.dx_from_feet - e.pred_dx);
        if (dx <= kLateralTolPx &&
            (std::abs(dy) <= kStationaryDyPx || (dy >= -kDownwardTolPx && dy <= kSameRowAbsorbDyPx))) {
            return true;
        }
    }
    return false;
}

LowAngleObs analyze_low_angle_masks(const ImageView& white_line_mask,
                                    const ImageView& soil_mask,
                                    const ImageView& chop_tile_mask,
                                    const BackwardChopMemory* memory) {
    LowAngleObs obs{};
    if (white_line_mask.empty() || white_line_mask.channels() != 1) return obs;
    const int w = white_line_mask.width();
    const int h = white_line_mask.height();
    const bool wl_exact = is_ref_size(w, h);
    const double wl_sx = kRefW / static_cast<double>(w);
    const double wl_sy = kRefH / static_cast<double>(h);
    const double wl_area_scale = wl_sx * wl_sy;

    // 阈值按网格尺寸缩放，1280x720 保持完全一致的整型边界，480x288 等低分辨率网格消除 4x 上采样开销。
    const int rail_y_min = wl_exact ? kRailYMin : scale_coord(kRailYMin, wl_sy);
    const int rail_y_max = wl_exact ? kRailYMax : scale_coord(kRailYMax, wl_sy);
    const int rail_x_min_lim = wl_exact ? kRailXMin : scale_coord(kRailXMin, wl_sx);
    const int rail_x_max_lim = wl_exact ? kRailXMax : scale_coord(kRailXMax, wl_sx);
    const int stub_x_min = wl_exact ? kStubXMin : scale_coord(kStubXMin, wl_sx);
    const int stub_x_max = wl_exact ? kStubXMax : scale_coord(kStubXMax, wl_sx);
    const int bottom_continue_y = wl_exact ? kBottomContinueY : scale_coord(kBottomContinueY, wl_sy);
    const int branch_y_min = wl_exact ? kBranchYMin : scale_coord(kBranchYMin, wl_sy);
    const int branch_y_max = wl_exact ? kBranchYMax : scale_coord(kBranchYMax, wl_sy);
    const int branch_left_x = wl_exact ? kBranchLeftX : scale_coord(kBranchLeftX, wl_sx);
    const int branch_right_x = wl_exact ? kBranchRightX : scale_coord(kBranchRightX, wl_sx);
    const int min_fit_rows = wl_exact
        ? kRailMinFitRows
        : std::max(4, static_cast<int>(std::lround(static_cast<double>(kRailMinFitRows) / wl_sy)));

    std::vector<double> row_ys;
    std::vector<double> row_xs;
    row_ys.reserve(static_cast<std::size_t>(std::max(0, rail_y_max - rail_y_min + 1)));
    row_xs.reserve(row_ys.capacity());

    int raw_wl_px = 0;
    int raw_wl_y_max = -1;
    int bottom_wl_px = 0;
    int stub_px = 0;
    double stub_sum_x = 0.0;
    int branch_min_x = w;
    int branch_max_x = -1;
    int branch_left_px = 0;
    int branch_right_px = 0;

    for (int y = 0; y < h; ++y) {
        const std::uint8_t* row = white_line_mask.row(y);
        int rail_x_min = w;
        int rail_x_max = -1;
        int rail_cnt = 0;
        double rail_sum_x = 0.0;

        for (int x = 0; x < w; ++x) {
            if (row[x] == 0) continue;
            ++raw_wl_px;
            if (y > raw_wl_y_max) raw_wl_y_max = y;
            if (y >= bottom_continue_y) ++bottom_wl_px;

            if (y >= rail_y_min && y <= rail_y_max) {
                if (x >= rail_x_min_lim && x <= rail_x_max_lim) {
                    if (x < rail_x_min) rail_x_min = x;
                    if (x > rail_x_max) rail_x_max = x;
                    rail_sum_x += static_cast<double>(x);
                    ++rail_cnt;
                }
                if (x >= stub_x_min && x <= stub_x_max) {
                    stub_sum_x += static_cast<double>(x);
                    ++stub_px;
                }
            }

            if (y >= branch_y_min && y < branch_y_max) {
                if (x < branch_min_x) branch_min_x = x;
                if (x > branch_max_x) branch_max_x = x;
                if (x < branch_left_x) ++branch_left_px;
                else if (x >= branch_right_x) ++branch_right_px;
            }
        }

        const double rail_span_ref = wl_exact
            ? static_cast<double>(rail_x_max - rail_x_min)
            : static_cast<double>(rail_x_max - rail_x_min) * wl_sx;
        if (rail_cnt > 0 && rail_span_ref <= static_cast<double>(kRailMaxRowSpan)) {
            const double mean_x = rail_sum_x / static_cast<double>(rail_cnt);
            if (wl_exact) {
                row_ys.push_back(static_cast<double>(y));
                row_xs.push_back(mean_x);
            } else {
                row_ys.push_back((static_cast<double>(y) + 0.5) * wl_sy);
                row_xs.push_back((mean_x + 0.5) * wl_sx);
            }
        }
    }

    obs.white_line_px = wl_exact ? raw_wl_px : scale_count_to_ref(raw_wl_px, wl_area_scale);
    obs.wl_y_max = (raw_wl_y_max < 0)
        ? 0
        : (wl_exact ? raw_wl_y_max
                    : std::min(kRefHi - 1,
                               static_cast<int>(std::lround((static_cast<double>(raw_wl_y_max) + 0.5) * wl_sy))));
    const int bottom_wl_ref = wl_exact ? bottom_wl_px : scale_count_to_ref(bottom_wl_px, wl_area_scale);
    const int stub_ref = wl_exact ? stub_px : scale_count_to_ref(stub_px, wl_area_scale);
    obs.bottom_continues = (bottom_wl_ref >= kBottomContinueMinPx);

    if (const LinearFit pass1 = fit_line_x_of_y(row_ys, row_xs, min_fit_rows); pass1.ok) {
        std::vector<double> in_ys;
        std::vector<double> in_xs;
        in_ys.reserve(row_ys.size());
        in_xs.reserve(row_xs.size());
        for (std::size_t i = 0; i < row_ys.size(); ++i) {
            const double pred = pass1.slope * row_ys[i] + pass1.intercept;
            if (std::abs(row_xs[i] - pred) <= kRailInlierTolPx) {
                in_ys.push_back(row_ys[i]);
                in_xs.push_back(row_xs[i]);
            }
        }
        const LinearFit pass2 = fit_line_x_of_y(in_ys, in_xs, min_fit_rows);
        const LinearFit& best = pass2.ok ? pass2 : pass1;
        obs.valid_rail = true;
        obs.rail_fit_rows = best.inliers;
        obs.rail_x_at_feet = best.slope * kFeetY + best.intercept;
        obs.rail_x_at_bottom = best.slope * 700.0 + best.intercept;
        obs.rail_angle_deg = std::atan(best.slope) * (180.0 / kPi);
    } else if (stub_ref >= kStubMinPx) {
        const double stub_mean_x = stub_sum_x / static_cast<double>(stub_px);
        obs.has_stub = true;
        obs.rail_x_at_feet = wl_exact ? stub_mean_x : ((stub_mean_x + 0.5) * wl_sx);
        obs.rail_x_at_bottom = obs.rail_x_at_feet;
        obs.rail_angle_deg = 0.0;
    }

    const double branch_span_ref = (branch_max_x >= branch_min_x)
        ? (wl_exact ? static_cast<double>(branch_max_x - branch_min_x)
                    : static_cast<double>(branch_max_x - branch_min_x) * wl_sx)
        : 0.0;
    if (branch_span_ref >= static_cast<double>(kBranchMinSpanX)) {
        const int branch_left_ref = wl_exact ? branch_left_px : scale_count_to_ref(branch_left_px, wl_area_scale);
        const int branch_right_ref = wl_exact ? branch_right_px : scale_count_to_ref(branch_right_px, wl_area_scale);
        const int dom = std::max(branch_left_ref, branch_right_ref);
        const int minor = std::max(1, std::min(branch_left_ref, branch_right_ref));
        if (dom >= kBranchMinPx && static_cast<double>(dom) / static_cast<double>(minor) >= kBranchMinDominance) {
            if (branch_right_ref > branch_left_ref) {
                obs.branch_side = +1;
                obs.turn_sign = -1;
                obs.branch_px = branch_right_ref;
            } else {
                obs.branch_side = -1;
                obs.turn_sign = +1;
                obs.branch_px = branch_left_ref;
            }
        }
    }

    if (!soil_mask.empty() && soil_mask.channels() == 1) {
        const int soil_w = soil_mask.width();
        const int soil_h = soil_mask.height();
        const bool soil_exact = is_ref_size(soil_w, soil_h);
        const double soil_sx = kRefW / static_cast<double>(soil_w);
        const double soil_sy = kRefH / static_cast<double>(soil_h);
        const double soil_area_scale = soil_sx * soil_sy;
        const int sy0 = std::clamp(soil_exact ? kBottomContinueY : scale_coord(kBottomContinueY, soil_sy), 0, soil_h);
        const int sx0 = std::clamp(soil_exact ? kDeadEndSoilXMin : scale_coord(kDeadEndSoilXMin, soil_sx), 0, soil_w);
        const int sx1 = std::clamp(soil_exact ? kDeadEndSoilXMax : scale_coord(kDeadEndSoilXMax, soil_sx), sx0, soil_w);
        int raw_soil_px = 0;
        for (int y = sy0; y < soil_h; ++y) {
            const std::uint8_t* row = soil_mask.row(y);
            for (int x = sx0; x < sx1; ++x) {
                if (row[x] != 0) ++raw_soil_px;
            }
        }
        obs.bottom_soil_px = soil_exact ? raw_soil_px : scale_count_to_ref(raw_soil_px, soil_area_scale);
    }
    obs.dead_end = (obs.white_line_px >= kDeadEndMinWlPx &&
                    !obs.bottom_continues &&
                    obs.branch_side == 0 &&
                    obs.bottom_soil_px < kDeadEndMaxBottomSoilPx &&
                    obs.wl_y_max < kDeadEndMaxWlY);

    if (!chop_tile_mask.empty() && chop_tile_mask.channels() == 1) {
        const int tw = chop_tile_mask.width();
        const int th = chop_tile_mask.height();
        const bool tile_exact = is_ref_size(tw, th);
        const double tile_sx = kRefW / static_cast<double>(tw);
        const double tile_sy = kRefH / static_cast<double>(th);
        const double tile_area_scale = tile_sx * tile_sy;
        const int kw = tile_exact ? 19 : scaled_odd_kernel(19, tile_sx);
        const int kh = tile_exact ? 5 : scaled_odd_kernel(5, tile_sy);
        const std::uint8_t* closed_data = morph_close_rect_scratch(chop_tile_mask, kw, kh);
        const int ref_y_start = static_cast<int>(kTileCyMin) - 60;
        // 向上取整（减去极小浮点误差容差），保证非 1280x720 网格映射回 720p 后仍严格隔离 y < 390 噪声。
        const int y_start = std::clamp(
            tile_exact ? ref_y_start
                       : static_cast<int>(std::ceil(static_cast<double>(ref_y_start) / tile_sy - 1e-9)),
            0,
            th);
        // 仅在 [y_start, th) 下半区域执行连通域提取，既跳过上方无关行又防止 y < y_start 噪声与前景块粘连。
        std::vector<common::ConnectedComponent> comps;
        if (closed_data != nullptr && y_start < th) {
            comps = common::find_connected_components(
                common::GrayView{closed_data + static_cast<std::size_t>(y_start) * static_cast<std::size_t>(tw),
                                 tw,
                                 th - y_start,
                                 tw},
                common::Connectivity::Eight);
        }

        std::vector<LowAngleTile> raw_tiles;
        for (const auto& c : comps) {
            const int area_ref = tile_exact ? c.area : scale_count_to_ref(c.area, tile_area_scale);
            if (area_ref < kTileAreaMin || area_ref > kTileAreaMax) continue;
            const double cx_ref = tile_exact ? c.cx : ((c.cx + 0.5) * tile_sx);
            const double cy_ref = tile_exact
                ? (c.cy + static_cast<double>(y_start))
                : ((c.cy + static_cast<double>(y_start) + 0.5) * tile_sy);
            const double dx_feet = cx_ref - kFeetX;
            if (cy_ref < kTileCyMin || std::abs(dx_feet) < kTileAbsDxMin || std::abs(dx_feet) > kTileAbsDxMax) {
                continue;
            }
            LowAngleTile t{};
            t.side = (dx_feet < 0.0) ? -1 : +1;
            t.cx = cx_ref;
            t.cy = cy_ref;
            t.dx_from_feet = dx_feet;
            t.area = area_ref;
            if (tile_exact) {
                t.bbox = Rect{c.x, c.y + y_start, c.w, c.h};
            } else {
                const int bx0 = std::clamp(static_cast<int>(std::lround(static_cast<double>(c.x) * tile_sx)), 0, kRefWi);
                const int by0 = std::clamp(
                    static_cast<int>(std::lround(static_cast<double>(c.y + y_start) * tile_sy)), 0, kRefHi);
                const int bx1 = std::clamp(
                    static_cast<int>(std::lround(static_cast<double>(c.x + c.w) * tile_sx)), bx0, kRefWi);
                const int by1 = std::clamp(
                    static_cast<int>(std::lround(static_cast<double>(c.y + y_start + c.h) * tile_sy)), by0, kRefHi);
                t.bbox = Rect{bx0, by0, bx1 - bx0, by1 - by0};
            }
            raw_tiles.push_back(t);
        }

        std::sort(raw_tiles.begin(), raw_tiles.end(), [](const LowAngleTile& a, const LowAngleTile& b) {
            return a.area > b.area;
        });
        std::vector<bool> merged(raw_tiles.size(), false);
        for (std::size_t i = 0; i < raw_tiles.size(); ++i) {
            if (merged[i]) continue;
            LowAngleTile cur = raw_tiles[i];
            merged[i] = true;
            bool changed = true;
            while (changed) {
                changed = false;
                for (std::size_t j = 0; j < raw_tiles.size(); ++j) {
                    if (merged[j]) continue;
                    const auto& o = raw_tiles[j];
                    if (o.side != cur.side) continue;
                    if (std::abs(o.cy - cur.cy) <= kTileMergeDy &&
                        std::abs(o.cx - cur.cx) <= kTileMergeDx) {
                        const int total_area = cur.area + o.area;
                        cur.cx = (cur.cx * cur.area + o.cx * o.area) / static_cast<double>(total_area);
                        cur.cy = (cur.cy * cur.area + o.cy * o.area) / static_cast<double>(total_area);
                        cur.dx_from_feet = cur.cx - kFeetX;
                        const int bx0 = std::min(cur.bbox.x, o.bbox.x);
                        const int by0 = std::min(cur.bbox.y, o.bbox.y);
                        const int bx1 = std::max(cur.bbox.right(), o.bbox.right());
                        const int by1 = std::max(cur.bbox.bottom(), o.bbox.bottom());
                        cur.bbox = Rect{bx0, by0, bx1 - bx0, by1 - by0};
                        cur.area = total_area;
                        merged[j] = true;
                        changed = true;
                    }
                }
            }
            obs.tiles.push_back(cur);
        }

        double best_ready_dist = std::numeric_limits<double>::infinity();
        double best_approach_cy = std::numeric_limits<double>::infinity();
        for (const auto& t : obs.tiles) {
            if (memory != nullptr && memory->is_chopped(t)) continue;
            if (t.cy >= kTileReadyYMin && t.cy <= kTileReadyYMax) {
                const double dist = std::abs(t.cy - kTileReadyTargetY);
                if (dist < best_ready_dist) {
                    best_ready_dist = dist;
                    obs.ready_tile = t;
                }
            } else if (t.cy > kTileReadyYMax && t.cy <= kTileApproachYMax) {
                if (t.cy < best_approach_cy) {
                    best_approach_cy = t.cy;
                    obs.approach_tile = t;
                }
            }
        }
    }

    return obs;
}

LowAngleRouteEndKind classify_low_angle_route_end(const ImageView& bgr_frame,
                                                  const LowAngleObs& obs) {
    if (bgr_frame.empty() || (!obs.valid_rail && !obs.has_stub) || obs.wl_y_max <= 0) {
        return LowAngleRouteEndKind::Uncertain;
    }

    Image owned_bgr;
    ImageView bgr = bgr_frame;
    if (bgr.channels() != 3) {
        owned_bgr = to_bgr24(bgr);
        bgr = owned_bgr.view();
    }
    Image resized;
    if (bgr.width() != 1280 || bgr.height() != 720) {
        resized = resize(bgr, 1280, 720, InterpMode::Bilinear);
        bgr = resized.view();
    }

    const double slope = std::tan(obs.rail_angle_deg * (kPi / 180.0));
    constexpr int kHalfStripeWin = 70;
    constexpr int kShoulderW = 10;
    constexpr int kHalfGroundWin = 80;
    constexpr int kSliceLen = 2 * kHalfStripeWin + 1;
    constexpr int kMinConsecStripeRows = 8;
    constexpr int kMinGroundRows = 18;

    auto median_u8_slice = [](std::vector<std::uint8_t>& vals) -> double {
        if (vals.empty()) return 0.0;
        const std::size_t mid = vals.size() / 2u;
        std::nth_element(vals.begin(), vals.begin() + static_cast<std::ptrdiff_t>(mid), vals.end());
        if (vals.size() % 2u == 1u) return static_cast<double>(vals[mid]);
        const std::uint8_t hi = vals[mid];
        const std::uint8_t lo = *std::max_element(vals.begin(), vals.begin() + static_cast<std::ptrdiff_t>(mid));
        return 0.5 * (static_cast<double>(lo) + static_cast<double>(hi));
    };

    int consec_stripe_rows = 0;
    const int ground_y_start = std::max(kBottomContinueY, obs.wl_y_max + 8);
    int ground_rows = 0;
    int grass_cnt[3] = {0, 0, 0};
    int snow_cnt[3] = {0, 0, 0};
    constexpr int kBandStart[3] = {0, 59, 119};
    constexpr int kBandEnd[3] = {42, 102, 161};

    std::uint8_t row_h[2 * kHalfGroundWin + 1];
    std::uint8_t row_s[2 * kHalfGroundWin + 1];
    std::uint8_t row_v[2 * kHalfGroundWin + 1];
    std::vector<std::uint8_t> buf;
    buf.reserve(80);

    for (int y = kBottomContinueY; y < 720; ++y) {
        const int center = static_cast<int>(std::lround(
            obs.rail_x_at_feet + slope * (static_cast<double>(y) - kFeetY)));
        if (center - 85 < 0 || center + 85 >= 1280) {
            return LowAngleRouteEndKind::Uncertain;
        }

        const std::uint8_t* px = bgr.row(y);
        const int gx0 = center - kHalfGroundWin;
        for (int i = 0; i < 2 * kHalfGroundWin + 1; ++i) {
            const std::uint8_t* p = px + static_cast<std::size_t>(gx0 + i) * 3u;
            bgr_to_hsv_pixel(p[0], p[1], p[2], row_h[i], row_s[i], row_v[i]);
        }

        constexpr int kStripeOff = kHalfGroundWin - kHalfStripeWin;
        bool row_has_stripe = false;
        int x = 0;
        while (x < kSliceLen) {
            const std::uint8_t s0 = row_s[kStripeOff + x];
            const std::uint8_t v0 = row_v[kStripeOff + x];
            if (!(s0 <= 95 && v0 >= 75)) {
                ++x;
                continue;
            }
            const int left = x;
            while (x < kSliceLen &&
                   row_s[kStripeOff + x] <= 95 &&
                   row_v[kStripeOff + x] >= 75) {
                ++x;
            }
            const int right = x;
            const int run_w = right - left;
            const double run_center = 0.5 * static_cast<double>(left + right);
            if (run_w < 10 || run_w > 76 || std::abs(run_center - static_cast<double>(kHalfStripeWin)) > 34.0) {
                continue;
            }

            auto med_range = [&](const std::uint8_t* arr, int a, int b) -> double {
                buf.assign(arr + a, arr + b);
                return median_u8_slice(buf);
            };
            const int gl = kStripeOff + left;
            const int gr = kStripeOff + right;
            const double s_stripe = med_range(row_s, gl, gr);
            const double v_stripe = med_range(row_v, gl, gr);
            const double s_lsh = med_range(row_s, gl - kShoulderW, gl);
            const double v_lsh = med_range(row_v, gl - kShoulderW, gl);
            const double s_rsh = med_range(row_s, gr, gr + kShoulderW);
            const double v_rsh = med_range(row_v, gr, gr + kShoulderW);

            const bool left_ok = (s_lsh - s_stripe >= 30.0) || (v_stripe - v_lsh >= 30.0);
            const bool right_ok = (s_rsh - s_stripe >= 30.0) || (v_stripe - v_rsh >= 30.0);
            if (left_ok && right_ok) {
                row_has_stripe = true;
                break;
            }
        }

        if (row_has_stripe) {
            if (++consec_stripe_rows >= kMinConsecStripeRows) {
                return LowAngleRouteEndKind::Continuation;
            }
        } else {
            consec_stripe_rows = 0;
        }

        if (y >= ground_y_start) {
            ++ground_rows;
            for (int b = 0; b < 3; ++b) {
                for (int i = kBandStart[b]; i < kBandEnd[b]; ++i) {
                    const std::uint8_t hv = row_h[i];
                    const std::uint8_t sv = row_s[i];
                    const std::uint8_t vv = row_v[i];
                    if (hv >= 26 && hv <= 90 && sv >= 65 && vv >= 45) ++grass_cnt[b];
                    if (sv <= 55 && vv >= 95) ++snow_cnt[b];
                }
            }
        }
    }

    if (!obs.dead_end || ground_rows < kMinGroundRows) {
        return LowAngleRouteEndKind::Uncertain;
    }

    bool all_grass = true;
    bool all_snow = true;
    for (int b = 0; b < 3; ++b) {
        const double denom = static_cast<double>(ground_rows * (kBandEnd[b] - kBandStart[b]));
        if (static_cast<double>(grass_cnt[b]) / denom < 0.82) all_grass = false;
        if (static_cast<double>(snow_cnt[b]) / denom < 0.82) all_snow = false;
    }
    return (all_grass || all_snow) ? LowAngleRouteEndKind::ClearEnd : LowAngleRouteEndKind::Uncertain;
}

} // namespace petit
