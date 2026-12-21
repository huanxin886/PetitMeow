#include "petit/flower_vision.hpp"
#include "flower_internal.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <utility>
#include <vector>

namespace petit {

namespace {

using flower_detail::median_value;
using flower_detail::solve_linear_system;

std::vector<Point> detect_intersections(const ImageView& area) {
    const int w = area.width();
    const int h = area.height();
    if (w < 15 || h < 15 || area.channels() < 3) return {};

    // white = min(b, g, r)
    std::vector<std::uint8_t> white(static_cast<std::size_t>(w) * static_cast<std::size_t>(h));
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* row = area.row(y);
        const int ch = area.channels();
        std::uint8_t* wrow = white.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        for (int x = 0; x < w; ++x) {
            const std::uint8_t b = row[x * ch + 0];
            const std::uint8_t g = row[x * ch + 1];
            const std::uint8_t r = row[x * ch + 2];
            wrow[x] = std::min({b, g, r});
        }
    }

    // 15x15 菱形+十字二值模板: (|x-7|+|y-7| <= 5) || (|x-7| <= 1) || (|y-7| <= 1)
    std::vector<std::pair<int, int>> cross_ones;
    cross_ones.reserve(100);
    for (int dy = 0; dy < 15; ++dy) {
        for (int dx = 0; dx < 15; ++dx) {
            const int ax = std::abs(dx - 7);
            const int ay = std::abs(dy - 7);
            if (ax + ay <= 5 || ax <= 1 || ay <= 1) {
                cross_ones.emplace_back(dx, dy);
            }
        }
    }
    const double n_pix = 225.0;
    const double n_ones = static_cast<double>(cross_ones.size());
    const double t_mean = n_ones / n_pix;
    // sum((t - t_mean)^2) = n_ones * (1 - t_mean)
    const double t_norm = std::sqrt(n_ones * (1.0 - t_mean));

    // 利用 white 与 white^2 积分图实现 O(1) 局部均值与方差计算。
    const int iw = w + 1;
    std::vector<double> int_sum(static_cast<std::size_t>(h + 1) * static_cast<std::size_t>(iw), 0.0);
    std::vector<double> int_sq(static_cast<std::size_t>(h + 1) * static_cast<std::size_t>(iw), 0.0);
    for (int y = 0; y < h; ++y) {
        double rs = 0.0;
        double rsq = 0.0;
        const std::uint8_t* wrow = white.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        const std::size_t prev_off = static_cast<std::size_t>(y) * static_cast<std::size_t>(iw);
        const std::size_t cur_off = static_cast<std::size_t>(y + 1) * static_cast<std::size_t>(iw);
        for (int x = 0; x < w; ++x) {
            const double v = static_cast<double>(wrow[x]);
            rs += v;
            rsq += v * v;
            int_sum[cur_off + static_cast<std::size_t>(x + 1)] =
                int_sum[prev_off + static_cast<std::size_t>(x + 1)] + rs;
            int_sq[cur_off + static_cast<std::size_t>(x + 1)] =
                int_sq[prev_off + static_cast<std::size_t>(x + 1)] + rsq;
        }
    }

    const int sw = w - 14;
    const int sh = h - 14;
    std::vector<float> score(static_cast<std::size_t>(sw) * static_cast<std::size_t>(sh), -1.0f);
    for (int y = 0; y < sh; ++y) {
        const std::size_t r0 = static_cast<std::size_t>(y) * static_cast<std::size_t>(iw);
        const std::size_t r1 = static_cast<std::size_t>(y + 15) * static_cast<std::size_t>(iw);
        float* srow = score.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(sw);
        for (int x = 0; x < sw; ++x) {
            const std::size_t c0 = static_cast<std::size_t>(x);
            const std::size_t c1 = static_cast<std::size_t>(x + 15);
            const double p_sum = int_sum[r1 + c1] - int_sum[r0 + c1] - int_sum[r1 + c0] + int_sum[r0 + c0];
            const double p_sq = int_sq[r1 + c1] - int_sq[r0 + c1] - int_sq[r1 + c0] + int_sq[r0 + c0];
            const double p_var = p_sq - (p_sum * p_sum) / n_pix;
            if (p_var <= 1e-6) {
                srow[x] = 0.0f;
                continue;
            }
            double dot_ones = 0.0;
            for (const auto& [dx, dy] : cross_ones) {
                dot_ones += static_cast<double>(
                    white[static_cast<std::size_t>(y + dy) * static_cast<std::size_t>(w) +
                          static_cast<std::size_t>(x + dx)]);
            }
            const double num = dot_ones - t_mean * p_sum;
            const double den = std::sqrt(p_var) * t_norm;
            srow[x] = (den > 1e-9) ? static_cast<float>(num / den) : 0.0f;
        }
    }

    // 13x13 局部极大值检测 + 中心亮度与菱形臂形态过滤。
    std::vector<Point> points;
    for (int y = 0; y < sh; ++y) {
        for (int x = 0; x < sw; ++x) {
            const float s = score[static_cast<std::size_t>(y) * static_cast<std::size_t>(sw) +
                                  static_cast<std::size_t>(x)];
            if (s <= 0.62f) continue;
            if (white[static_cast<std::size_t>(y + 7) * static_cast<std::size_t>(w) +
                      static_cast<std::size_t>(x + 7)] <= 68) {
                continue;
            }
            const int y0 = std::max(0, y - 6);
            const int y1 = std::min(sh - 1, y + 6);
            const int x0 = std::max(0, x - 6);
            const int x1 = std::min(sw - 1, x + 6);
            bool is_max = true;
            for (int ny = y0; ny <= y1 && is_max; ++ny) {
                const float* nrow = score.data() + static_cast<std::size_t>(ny) * static_cast<std::size_t>(sw);
                for (int nx = x0; nx <= x1; ++nx) {
                    if (nrow[nx] > s) {
                        is_max = false;
                        break;
                    }
                }
            }
            if (!is_max) continue;

            int background = 255;
            for (int dy = 3; dy < 12; ++dy) {
                const std::uint8_t* wrow = white.data() +
                                           static_cast<std::size_t>(y + dy) * static_cast<std::size_t>(w);
                for (int dx = 3; dx < 12; ++dx) {
                    background = std::min(background, static_cast<int>(wrow[x + dx]));
                }
            }
            const bool pale = (background >= 120);
            const int thresh = background + (pale ? 20 : 38);
            int filled = 0;
            int core = 0;
            for (int dy = 3; dy < 12; ++dy) {
                const std::uint8_t* wrow = white.data() +
                                           static_cast<std::size_t>(y + dy) * static_cast<std::size_t>(w);
                for (int dx = 3; dx < 12; ++dx) {
                    if (static_cast<int>(wrow[x + dx]) > thresh) {
                        ++filled;
                        if (dy >= 5 && dy <= 9 && dx >= 5 && dx <= 9) {
                            ++core;
                        }
                    }
                }
            }
            bool keep = (filled >= 49) || (filled >= 32 && core >= 22);
            if (keep && pale) {
                int arms = 0;
                for (int dy : {1, 13}) {
                    const std::uint8_t* wrow = white.data() +
                                               static_cast<std::size_t>(y + dy) * static_cast<std::size_t>(w);
                    for (int dx = 3; dx < 12; ++dx) {
                        if (static_cast<int>(wrow[x + dx]) > thresh) ++arms;
                    }
                }
                for (int dy = 3; dy < 12; ++dy) {
                    const std::uint8_t* wrow = white.data() +
                                               static_cast<std::size_t>(y + dy) * static_cast<std::size_t>(w);
                    for (int dx : {1, 13}) {
                        if (static_cast<int>(wrow[x + dx]) > thresh) ++arms;
                    }
                }
                if (arms > 12) keep = false;
            }
            if (keep) {
                points.push_back(Point{x + 7, y + 7});
            }
        }
    }
    return points;
}

std::optional<std::pair<double, double>> lattice_step(const std::vector<Point>& points,
                                                      int axis,
                                                      double scale) {
    const std::size_t n = points.size();
    std::vector<double> vx;
    std::vector<double> vy;
    vx.reserve(n);
    vy.reserve(n);
    const double min_len = 36.0 * scale;
    for (std::size_t i = 0; i < n; ++i) {
        double best_len = std::numeric_limits<double>::infinity();
        double best_dx = 0.0;
        double best_dy = 0.0;
        for (std::size_t j = 0; j < n; ++j) {
            if (i == j) continue;
            const double dx = static_cast<double>(points[j].x - points[i].x);
            const double dy = static_cast<double>(points[j].y - points[i].y);
            const double along = (axis == 0) ? dx : dy;
            const double across = (axis == 0) ? dy : dx;
            const double len = std::hypot(dx, dy);
            if (along > 0.0 && std::abs(across) < along * 0.74 && len > min_len && len < 91.0) {
                if (len < best_len) {
                    best_len = len;
                    best_dx = dx;
                    best_dy = dy;
                }
            }
        }
        if (std::isfinite(best_len)) {
            vx.push_back(best_dx);
            vy.push_back(best_dy);
        }
    }
    if (vx.size() < 4) return std::nullopt;
    return std::make_pair(median_value(std::move(vx)), median_value(std::move(vy)));
}

// DLT 估计平面单应矩阵 H（h22 = 1），返回 -H[2,1] 透视系数。
std::optional<double> estimate_vertical_perspective(
    const std::vector<std::pair<double, double>>& src,
    const std::vector<std::pair<double, double>>& dst) {
    const std::size_t n = src.size();
    if (n < 4 || dst.size() != n) return std::nullopt;
    std::vector<std::vector<double>> ata(8, std::vector<double>(8, 0.0));
    std::vector<double> atb(8, 0.0);
    auto accum = [&](const std::array<double, 8>& row, double rhs) {
        for (std::size_t r = 0; r < 8; ++r) {
            atb[r] += row[r] * rhs;
            for (std::size_t c = 0; c < 8; ++c) {
                ata[r][c] += row[r] * row[c];
            }
        }
    };
    for (std::size_t i = 0; i < n; ++i) {
        const double x = src[i].first;
        const double y = src[i].second;
        const double u = dst[i].first;
        const double v = dst[i].second;
        accum({x, y, 1.0, 0.0, 0.0, 0.0, -u * x, -u * y}, u);
        accum({0.0, 0.0, 0.0, x, y, 1.0, -v * x, -v * y}, v);
    }
    std::vector<double> h;
    if (!solve_linear_system(std::move(ata), std::move(atb), h)) {
        return std::nullopt;
    }
    const double p = -h[7];
    if (p > 0.0 && p < 0.01) return p;
    return std::nullopt;
}

} // namespace

Point FlowerGrid::point(int col, int row) const {
    const double denom = 1.0 - perspective * static_cast<double>(row);
    const double scale = (denom > 1e-3) ? (1.0 / denom) : 1.0;
    const double px = static_cast<double>(center.x) +
                      (right.first * static_cast<double>(col) + down.first * static_cast<double>(row)) * scale;
    const double py = static_cast<double>(center.y) +
                      (right.second * static_cast<double>(col) + down.second * static_cast<double>(row)) * scale;
    return Point{static_cast<int>(std::lround(px)), static_cast<int>(std::lround(py))};
}

double FlowerGrid::pitch() const {
    return std::hypot(right.first, right.second);
}

std::optional<FlowerGrid> flower_grid_near(const ImageView& frame,
                                           Point cursor,
                                           double vertical_scale,
                                           double horizontal_scale) {
    if (frame.empty() || frame.channels() < 3) return std::nullopt;
    const int left = std::max(0, cursor.x - 210);
    const int top = std::max(0, cursor.y - 210);
    const int right_x = std::min(frame.width(), cursor.x + 211);
    const int bottom_y = std::min(frame.height(), cursor.y + 211);
    if (right_x - left < 50 || bottom_y - top < 50) return std::nullopt;

    const ImageView area = frame.subview(Rect{left, top, right_x - left, bottom_y - top});
    auto points = detect_intersections(area);
    for (auto& pt : points) {
        pt.x += left;
        pt.y += top;
    }
    if (static_cast<int>(points.size()) < kFlowerMinGridJunctions || points.size() > 150) {
        return std::nullopt;
    }

    const auto right_step = lattice_step(points, 0, horizontal_scale);
    const auto down_step = lattice_step(points, 1, vertical_scale);
    if (!right_step || !down_step) return std::nullopt;

    const double b00 = right_step->first;
    const double b01 = right_step->second;
    const double b10 = down_step->first;
    const double b11 = down_step->second;
    const double det = b00 * b11 - b01 * b10;
    if (std::abs(det) < 1e-9) return std::nullopt;
    const double inv00 = b11 / det;
    const double inv01 = -b01 / det;
    const double inv10 = -b10 / det;
    const double inv11 = b00 / det;

    const std::size_t n = points.size();
    int best_count = 0;
    std::vector<std::pair<int, int>> best_steps;
    std::vector<bool> best_keep;

    for (std::size_t anchor = 0; anchor < n; ++anchor) {
        int count = 0;
        std::vector<std::pair<int, int>> steps(n);
        std::vector<bool> keep(n, false);
        for (std::size_t j = 0; j < n; ++j) {
            const double dx = static_cast<double>(points[j].x - points[anchor].x);
            const double dy = static_cast<double>(points[j].y - points[anchor].y);
            const int sc = static_cast<int>(std::lround(dx * inv00 + dy * inv10));
            const int sr = static_cast<int>(std::lround(dx * inv01 + dy * inv11));
            const double pred_x = static_cast<double>(sc) * b00 + static_cast<double>(sr) * b10;
            const double pred_y = static_cast<double>(sc) * b01 + static_cast<double>(sr) * b11;
            if (std::hypot(pred_x - dx, pred_y - dy) < 5.0) {
                keep[j] = true;
                steps[j] = {sc, sr};
                ++count;
            }
        }
        if (count > best_count) {
            best_count = count;
            best_steps = std::move(steps);
            best_keep = std::move(keep);
        }
    }
    if (best_count < kFlowerMinGridJunctions) return std::nullopt;

    // 3x3 法方程拟合仿射变换 [c, r, 1] -> (x, y)。
    std::vector<std::vector<double>> ata(3, std::vector<double>(3, 0.0));
    std::vector<double> atx(3, 0.0);
    std::vector<double> aty(3, 0.0);
    int min_r = std::numeric_limits<int>::max();
    int max_r = std::numeric_limits<int>::min();
    for (std::size_t j = 0; j < n; ++j) {
        if (!best_keep[j]) continue;
        const double c = static_cast<double>(best_steps[j].first);
        const double r = static_cast<double>(best_steps[j].second);
        min_r = std::min(min_r, best_steps[j].second);
        max_r = std::max(max_r, best_steps[j].second);
        const std::array<double, 3> row = {c, r, 1.0};
        const double px = static_cast<double>(points[j].x);
        const double py = static_cast<double>(points[j].y);
        for (std::size_t a = 0; a < 3; ++a) {
            atx[a] += row[a] * px;
            aty[a] += row[a] * py;
            for (std::size_t b = 0; b < 3; ++b) {
                ata[a][b] += row[a] * row[b];
            }
        }
    }
    std::vector<double> fx, fy;
    if (!solve_linear_system(ata, atx, fx) || !solve_linear_system(ata, aty, fy)) {
        return std::nullopt;
    }

    const double f00 = fx[0], f01 = fy[0];
    const double f10 = fx[1], f11 = fy[1];
    const double orig_x = fx[2], orig_y = fy[2];
    const double ux = f00 / horizontal_scale;
    const double uy = f01 / vertical_scale;
    const double vx = f10 / horizontal_scale;
    const double vy = f11 / vertical_scale;
    const double norm_u = std::hypot(ux, uy);
    const double norm_v = std::hypot(vx, vy);
    if (norm_u <= 1e-6 || norm_v <= 1e-6) return std::nullopt;
    const double ratio = norm_u / norm_v;
    const double dot_uv = ux * vx + uy * vy;
    if (!(ratio > 0.90 && ratio < 1.11) || std::abs(dot_uv) >= 0.08 * norm_u * norm_v) {
        return std::nullopt;
    }

    const double fdet = f00 * f11 - f01 * f10;
    if (std::abs(fdet) < 1e-9) return std::nullopt;
    const double cx_rel = static_cast<double>(cursor.x) - orig_x;
    const double cy_rel = static_cast<double>(cursor.y) - orig_y;
    const double off_c = (cx_rel * f11 - cy_rel * f10) / fdet;
    const double off_r = (-cx_rel * f01 + cy_rel * f00) / fdet;
    const double tile_c = std::floor(off_c) + 0.5;
    const double tile_r = std::floor(off_r) + 0.5;
    const double center_x = tile_c * f00 + tile_r * f10 + orig_x;
    const double center_y = tile_c * f01 + tile_r * f11 + orig_y;

    double perspective = 0.0;
    if (max_r - min_r >= 4) {
        std::vector<std::pair<double, double>> src_pts;
        std::vector<std::pair<double, double>> dst_pts;
        for (std::size_t j = 0; j < n; ++j) {
            if (!best_keep[j]) continue;
            src_pts.emplace_back(static_cast<double>(best_steps[j].first) - tile_c,
                                 static_cast<double>(best_steps[j].second) - tile_r);
            dst_pts.emplace_back(static_cast<double>(points[j].x),
                                 static_cast<double>(points[j].y));
        }
        if (auto p = estimate_vertical_perspective(src_pts, dst_pts)) {
            perspective = *p;
        }
    }

    return FlowerGrid{
        Point{static_cast<int>(std::lround(center_x)), static_cast<int>(std::lround(center_y))},
        {f00, f01},
        {f10, f11},
        perspective,
    };
}

} // namespace petit
