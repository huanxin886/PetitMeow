#include "petit/perception/onnx/chop_viewgen_ai.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <numbers>
#include <string>
#include <vector>

namespace petit {
namespace {

constexpr double kPi = std::numbers::pi;
constexpr double kLegacyFullSpanDy = 1680.0;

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

// 可分离矩形结构元 1D 膨胀/腐蚀（O(W*H)）。
Image morph_dilate_rect(const ImageView& src, int kw, int kh) {
    const int w = src.width();
    const int h = src.height();
    if (w <= 0 || h <= 0) return {};
    const int rx = std::max(0, kw / 2);
    const int ry = std::max(0, kh / 2);
    Image tmp(w, h, PixelFormat::Gray8, 0);
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* srow = src.row(y);
        std::uint8_t* drow = tmp.row(y);
        int sum = 0;
        const int init_end = std::min(w - 1, rx);
        for (int x = 0; x <= init_end; ++x) {
            sum += (srow[x] != 0) ? 1 : 0;
        }
        for (int x = 0; x < w; ++x) {
            drow[x] = (sum > 0) ? 255 : 0;
            const int rem = x - rx;
            if (rem >= 0 && srow[rem] != 0) --sum;
            const int add = x + rx + 1;
            if (add < w && srow[add] != 0) ++sum;
        }
    }
    Image dst(w, h, PixelFormat::Gray8, 0);
    for (int x = 0; x < w; ++x) {
        int sum = 0;
        const int init_end = std::min(h - 1, ry);
        for (int y = 0; y <= init_end; ++y) {
            sum += (tmp.row(y)[x] != 0) ? 1 : 0;
        }
        for (int y = 0; y < h; ++y) {
            dst.row(y)[x] = (sum > 0) ? 255 : 0;
            const int rem = y - ry;
            if (rem >= 0 && tmp.row(rem)[x] != 0) --sum;
            const int add = y + ry + 1;
            if (add < h && tmp.row(add)[x] != 0) ++sum;
        }
    }
    return dst;
}

Image morph_erode_rect(const ImageView& src, int kw, int kh) {
    const int w = src.width();
    const int h = src.height();
    if (w <= 0 || h <= 0) return {};
    const int rx = std::max(0, kw / 2);
    const int ry = std::max(0, kh / 2);
    Image tmp(w, h, PixelFormat::Gray8, 0);
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* srow = src.row(y);
        std::uint8_t* drow = tmp.row(y);
        int zero_cnt = 0;
        const int init_end = std::min(w - 1, rx);
        for (int x = 0; x <= init_end; ++x) {
            if (srow[x] == 0) ++zero_cnt;
        }
        for (int x = 0; x < w; ++x) {
            drow[x] = (zero_cnt == 0) ? 255 : 0;
            const int rem = x - rx;
            if (rem >= 0 && srow[rem] == 0) --zero_cnt;
            const int add = x + rx + 1;
            if (add < w && srow[add] == 0) ++zero_cnt;
        }
    }
    Image dst(w, h, PixelFormat::Gray8, 0);
    for (int x = 0; x < w; ++x) {
        int zero_cnt = 0;
        const int init_end = std::min(h - 1, ry);
        for (int y = 0; y <= init_end; ++y) {
            if (tmp.row(y)[x] == 0) ++zero_cnt;
        }
        for (int y = 0; y < h; ++y) {
            dst.row(y)[x] = (zero_cnt == 0) ? 255 : 0;
            const int rem = y - ry;
            if (rem >= 0 && tmp.row(rem)[x] == 0) --zero_cnt;
            const int add = y + ry + 1;
            if (add < h && tmp.row(add)[x] == 0) ++zero_cnt;
        }
    }
    return dst;
}

Image morph_close_rect(const ImageView& src, int kw, int kh) {
    Image dilated = morph_dilate_rect(src, kw, kh);
    if (dilated.empty()) return {};
    return morph_erode_rect(dilated.view(), kw, kh);
}

struct LinearFit {
    bool ok = false;
    double slope = 0.0;     // dx / dy
    double intercept = 0.0; // x = slope * y + intercept
    int inliers = 0;
};

LinearFit fit_line_x_of_y(const std::vector<double>& ys, const std::vector<double>& xs) {
    LinearFit out{};
    const std::size_t n = ys.size();
    if (n < static_cast<std::size_t>(kRailMinFitRows)) return out;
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
    std::string trimmed(raw);
    const auto first = trimmed.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return 0.55;
    const auto last = trimmed.find_last_not_of(" \t\r\n");
    trimmed = trimmed.substr(first, last - first + 1);
    try {
        std::size_t pos = 0;
        const double val = std::stod(trimmed, &pos);
        if (pos != trimmed.size()) return std::nullopt;
        return normalize_low_angle_pitch_u(val);
    } catch (...) {
        return std::nullopt;
    }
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

    std::vector<double> row_ys;
    std::vector<double> row_xs;
    row_ys.reserve(static_cast<std::size_t>(std::max(0, kRailYMax - kRailYMin + 1)));
    row_xs.reserve(row_ys.capacity());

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
            ++obs.white_line_px;
            if (y > obs.wl_y_max) obs.wl_y_max = y;
            if (y >= kBottomContinueY) ++bottom_wl_px;

            if (y >= kRailYMin && y <= kRailYMax) {
                if (x >= kRailXMin && x <= kRailXMax) {
                    if (x < rail_x_min) rail_x_min = x;
                    if (x > rail_x_max) rail_x_max = x;
                    rail_sum_x += static_cast<double>(x);
                    ++rail_cnt;
                }
                if (x >= kStubXMin && x <= kStubXMax) {
                    stub_sum_x += static_cast<double>(x);
                    ++stub_px;
                }
            }

            if (y >= kBranchYMin && y < kBranchYMax) {
                if (x < branch_min_x) branch_min_x = x;
                if (x > branch_max_x) branch_max_x = x;
                if (x < kBranchLeftX) ++branch_left_px;
                else if (x >= kBranchRightX) ++branch_right_px;
            }
        }

        if (rail_cnt > 0 && (rail_x_max - rail_x_min) <= kRailMaxRowSpan) {
            row_ys.push_back(static_cast<double>(y));
            row_xs.push_back(rail_sum_x / static_cast<double>(rail_cnt));
        }
    }

    obs.bottom_continues = (bottom_wl_px >= kBottomContinueMinPx);

    if (const LinearFit pass1 = fit_line_x_of_y(row_ys, row_xs); pass1.ok) {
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
        const LinearFit pass2 = fit_line_x_of_y(in_ys, in_xs);
        const LinearFit& best = pass2.ok ? pass2 : pass1;
        obs.valid_rail = true;
        obs.rail_fit_rows = best.inliers;
        obs.rail_x_at_feet = best.slope * kFeetY + best.intercept;
        obs.rail_x_at_bottom = best.slope * 700.0 + best.intercept;
        obs.rail_angle_deg = std::atan(best.slope) * (180.0 / kPi);
    } else if (stub_px >= kStubMinPx) {
        obs.has_stub = true;
        obs.rail_x_at_feet = stub_sum_x / static_cast<double>(stub_px);
        obs.rail_x_at_bottom = obs.rail_x_at_feet;
        obs.rail_angle_deg = 0.0;
    }

    const int branch_span = (branch_max_x >= branch_min_x) ? (branch_max_x - branch_min_x) : 0;
    if (branch_span >= kBranchMinSpanX) {
        const int dom = std::max(branch_left_px, branch_right_px);
        const int minor = std::max(1, std::min(branch_left_px, branch_right_px));
        if (dom >= kBranchMinPx && static_cast<double>(dom) / static_cast<double>(minor) >= kBranchMinDominance) {
            if (branch_right_px > branch_left_px) {
                obs.branch_side = +1;
                obs.turn_sign = -1;
                obs.branch_px = branch_right_px;
            } else {
                obs.branch_side = -1;
                obs.turn_sign = +1;
                obs.branch_px = branch_left_px;
            }
        }
    }

    if (!soil_mask.empty() && soil_mask.channels() == 1) {
        const int sy0 = std::clamp(kBottomContinueY, 0, soil_mask.height());
        const int sx0 = std::clamp(kDeadEndSoilXMin, 0, soil_mask.width());
        const int sx1 = std::clamp(kDeadEndSoilXMax, sx0, soil_mask.width());
        for (int y = sy0; y < soil_mask.height(); ++y) {
            const std::uint8_t* row = soil_mask.row(y);
            for (int x = sx0; x < sx1; ++x) {
                if (row[x] != 0) ++obs.bottom_soil_px;
            }
        }
    }
    obs.dead_end = (obs.white_line_px >= kDeadEndMinWlPx &&
                    !obs.bottom_continues &&
                    obs.branch_side == 0 &&
                    obs.bottom_soil_px < kDeadEndMaxBottomSoilPx &&
                    obs.wl_y_max < kDeadEndMaxWlY);

    if (!chop_tile_mask.empty() && chop_tile_mask.channels() == 1) {
        const Image closed = morph_close_rect(chop_tile_mask, 19, 5);
        const int tw = closed.width();
        const int th = closed.height();
        std::vector<std::uint8_t> visited(static_cast<std::size_t>(tw) * static_cast<std::size_t>(th), 0);
        std::vector<int> qx;
        std::vector<int> qy;
        qx.reserve(4096);
        qy.reserve(4096);

        std::vector<LowAngleTile> raw_tiles;
        const int y_start = std::clamp(static_cast<int>(kTileCyMin) - 60, 0, th);
        for (int y = y_start; y < th; ++y) {
            const std::uint8_t* row = closed.row(y);
            const std::size_t roff = static_cast<std::size_t>(y) * static_cast<std::size_t>(tw);
            for (int x = 0; x < tw; ++x) {
                if (row[x] == 0 || visited[roff + static_cast<std::size_t>(x)] != 0) continue;
                qx.clear();
                qy.clear();
                qx.push_back(x);
                qy.push_back(y);
                visited[roff + static_cast<std::size_t>(x)] = 1;

                int min_x = x, max_x = x, min_y = y, max_y = y;
                double sum_x = 0.0, sum_y = 0.0;
                int area = 0;

                for (std::size_t head = 0; head < qx.size(); ++head) {
                    const int cx = qx[head];
                    const int cy = qy[head];
                    ++area;
                    sum_x += static_cast<double>(cx);
                    sum_y += static_cast<double>(cy);
                    if (cx < min_x) min_x = cx;
                    if (cx > max_x) max_x = cx;
                    if (cy < min_y) min_y = cy;
                    if (cy > max_y) max_y = cy;

                    for (int dy = -1; dy <= 1; ++dy) {
                        const int ny = cy + dy;
                        if (ny < 0 || ny >= th) continue;
                        const std::uint8_t* nrow = closed.row(ny);
                        const std::size_t noff = static_cast<std::size_t>(ny) * static_cast<std::size_t>(tw);
                        for (int dx = -1; dx <= 1; ++dx) {
                            if (dx == 0 && dy == 0) continue;
                            const int nx = cx + dx;
                            if (nx < 0 || nx >= tw) continue;
                            const std::size_t nidx = noff + static_cast<std::size_t>(nx);
                            if (nrow[nx] != 0 && visited[nidx] == 0) {
                                visited[nidx] = 1;
                                qx.push_back(nx);
                                qy.push_back(ny);
                            }
                        }
                    }
                }

                if (area < kTileAreaMin || area > kTileAreaMax) continue;
                const double cx = sum_x / static_cast<double>(area);
                const double cy = sum_y / static_cast<double>(area);
                const double dx_feet = cx - kFeetX;
                if (cy < kTileCyMin || std::abs(dx_feet) < kTileAbsDxMin || std::abs(dx_feet) > kTileAbsDxMax) {
                    continue;
                }
                LowAngleTile t{};
                t.side = (dx_feet < 0.0) ? -1 : +1;
                t.cx = cx;
                t.cy = cy;
                t.dx_from_feet = dx_feet;
                t.area = area;
                t.bbox = Rect{min_x, min_y, max_x - min_x + 1, max_y - min_y + 1};
                raw_tiles.push_back(t);
            }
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
