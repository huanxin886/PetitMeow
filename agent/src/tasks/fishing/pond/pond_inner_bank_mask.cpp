#include "pond_inner_bank_internal.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <numeric>
#include <vector>

namespace petit {

namespace inner_bank_detail {

std::vector<int> connected_components_with_stats(const ImageView& binary,
                                                 std::vector<InnerCompStat>& out_stats) {
    const int w = binary.width();
    const int h = binary.height();
    std::vector<int> labels(static_cast<std::size_t>(w) * static_cast<std::size_t>(h), 0);
    out_stats.clear();
    out_stats.push_back(InnerCompStat{});  // label 0 = background

    std::vector<std::pair<int, int>> stack;
    stack.reserve(256);
    int cur = 0;
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const std::size_t idx = static_cast<std::size_t>(y) * w + x;
            if (binary.row(y)[x] == 0 || labels[idx] != 0) continue;
            ++cur;
            InnerCompStat st{};
            st.label = cur;
            st.min_x = st.max_x = x;
            st.min_y = st.max_y = y;
            labels[idx] = cur;
            stack.clear();
            stack.emplace_back(x, y);
            while (!stack.empty()) {
                const auto [cx, cy] = stack.back();
                stack.pop_back();
                ++st.area;
                st.min_x = std::min(st.min_x, cx);
                st.max_x = std::max(st.max_x, cx);
                st.min_y = std::min(st.min_y, cy);
                st.max_y = std::max(st.max_y, cy);
                for (int dy = -1; dy <= 1; ++dy) {
                    const int ny = cy + dy;
                    if (ny < 0 || ny >= h) continue;
                    const std::uint8_t* nrow = binary.row(ny);
                    for (int dx = -1; dx <= 1; ++dx) {
                        if (dx == 0 && dy == 0) continue;
                        const int nx = cx + dx;
                        if (nx < 0 || nx >= w) continue;
                        const std::size_t nidx = static_cast<std::size_t>(ny) * w + nx;
                        if (nrow[nx] != 0 && labels[nidx] == 0) {
                            labels[nidx] = cur;
                            stack.emplace_back(nx, ny);
                        }
                    }
                }
            }
            out_stats.push_back(st);
        }
    }
    return labels;
}

// 两遍 3x3 倒角近似欧氏距离变换（到值==0像素的距离）。
std::vector<float> chamfer_dist_to_zero(const ImageView& binary) {
    const int w = binary.width();
    const int h = binary.height();
    constexpr float kInf = 1e6f;
    constexpr float kDiag = 1.41421356f;
    std::vector<float> dist(static_cast<std::size_t>(w) * static_cast<std::size_t>(h), kInf);
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* row = binary.row(y);
        const std::size_t off = static_cast<std::size_t>(y) * w;
        for (int x = 0; x < w; ++x) {
            if (row[x] == 0) dist[off + x] = 0.0f;
        }
    }
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            float d = dist[static_cast<std::size_t>(y) * w + x];
            if (d == 0.0f) continue;
            if (x > 0) d = std::min(d, dist[static_cast<std::size_t>(y) * w + (x - 1)] + 1.0f);
            if (y > 0) {
                d = std::min(d, dist[static_cast<std::size_t>(y - 1) * w + x] + 1.0f);
                if (x > 0) d = std::min(d, dist[static_cast<std::size_t>(y - 1) * w + (x - 1)] + kDiag);
                if (x + 1 < w) d = std::min(d, dist[static_cast<std::size_t>(y - 1) * w + (x + 1)] + kDiag);
            }
            dist[static_cast<std::size_t>(y) * w + x] = d;
        }
    }
    for (int y = h - 1; y >= 0; --y) {
        for (int x = w - 1; x >= 0; --x) {
            float d = dist[static_cast<std::size_t>(y) * w + x];
            if (d == 0.0f) continue;
            if (x + 1 < w) d = std::min(d, dist[static_cast<std::size_t>(y) * w + (x + 1)] + 1.0f);
            if (y + 1 < h) {
                d = std::min(d, dist[static_cast<std::size_t>(y + 1) * w + x] + 1.0f);
                if (x + 1 < w) d = std::min(d, dist[static_cast<std::size_t>(y + 1) * w + (x + 1)] + kDiag);
                if (x > 0) d = std::min(d, dist[static_cast<std::size_t>(y + 1) * w + (x - 1)] + kDiag);
            }
            dist[static_cast<std::size_t>(y) * w + x] = d;
        }
    }
    return dist;
}

// 矩形核二值形态学闭运算（带边界复制 BORDER_REPLICATE），用于垂直桥接短凹槽。
Image morph_close_rect_replicate(const ImageView& src, int kw, int kh) {
    const int w = src.width();
    const int h = src.height();
    const int rx = kw / 2;
    const int ry = kh / 2;

    // 分离式膨胀：先水平，再垂直（带 replicate）。
    Image tmp(w, h, 1);
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* srow = src.row(y);
        std::uint8_t* trow = tmp.row(y);
        for (int x = 0; x < w; ++x) {
            std::uint8_t v = 0;
            for (int dx = -rx; dx <= rx; ++dx) {
                const int sx = std::clamp(x + dx, 0, w - 1);
                if (srow[sx] != 0) {
                    v = 255;
                    break;
                }
            }
            trow[x] = v;
        }
    }
    Image dil(w, h, 1);
    for (int x = 0; x < w; ++x) {
        // 使用滑动计数 O(h)
        int cnt = 0;
        for (int dy = -ry; dy <= ry; ++dy) {
            const int sy = std::clamp(dy, 0, h - 1);
            if (tmp.row(sy)[x] != 0) ++cnt;
        }
        dil.row(0)[x] = (cnt > 0) ? 255 : 0;
        for (int y = 1; y < h; ++y) {
            const int out_y = std::clamp(y - 1 - ry, 0, h - 1);
            const int in_y = std::clamp(y + ry, 0, h - 1);
            if (tmp.row(out_y)[x] != 0) --cnt;
            if (tmp.row(in_y)[x] != 0) ++cnt;
            dil.row(y)[x] = (cnt > 0) ? 255 : 0;
        }
    }

    // 分离式腐蚀：先水平，再垂直（带 replicate）。
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* drow = dil.row(y);
        std::uint8_t* trow = tmp.row(y);
        for (int x = 0; x < w; ++x) {
            std::uint8_t v = 255;
            for (int dx = -rx; dx <= rx; ++dx) {
                const int sx = std::clamp(x + dx, 0, w - 1);
                if (drow[sx] == 0) {
                    v = 0;
                    break;
                }
            }
            trow[x] = v;
        }
    }
    Image out(w, h, 1);
    const int full_h = 2 * ry + 1;
    for (int x = 0; x < w; ++x) {
        int cnt = 0;
        for (int dy = -ry; dy <= ry; ++dy) {
            const int sy = std::clamp(dy, 0, h - 1);
            if (tmp.row(sy)[x] != 0) ++cnt;
        }
        out.row(0)[x] = (cnt == full_h) ? 255 : 0;
        for (int y = 1; y < h; ++y) {
            const int out_y = std::clamp(y - 1 - ry, 0, h - 1);
            const int in_y = std::clamp(y + ry, 0, h - 1);
            if (tmp.row(out_y)[x] != 0) --cnt;
            if (tmp.row(in_y)[x] != 0) ++cnt;
            out.row(y)[x] = (cnt == full_h) ? 255 : 0;
        }
    }
    return out;
}

Image fill_convex_polygon_mask(int w, int h, const std::vector<Point>& hull) {
    Image out(w, h, 1);
    if (hull.size() < 3) return out;
    int min_y = h - 1;
    int max_y = 0;
    for (const auto& p : hull) {
        min_y = std::min(min_y, p.y);
        max_y = std::max(max_y, p.y);
    }
    min_y = std::clamp(min_y, 0, h - 1);
    max_y = std::clamp(max_y, 0, h - 1);
    const std::size_t n = hull.size();
    for (int y = min_y; y <= max_y; ++y) {
        double x_min = static_cast<double>(w);
        double x_max = -1.0;
        for (std::size_t i = 0; i < n; ++i) {
            const Point a = hull[i];
            const Point b = hull[(i + 1) % n];
            if (a.y == b.y) {
                if (a.y == y) {
                    x_min = std::min(x_min, static_cast<double>(std::min(a.x, b.x)));
                    x_max = std::max(x_max, static_cast<double>(std::max(a.x, b.x)));
                }
                continue;
            }
            const int lo = std::min(a.y, b.y);
            const int hi = std::max(a.y, b.y);
            if (y < lo || y > hi) continue;
            const double t = static_cast<double>(y - a.y) / static_cast<double>(b.y - a.y);
            const double x = static_cast<double>(a.x) + t * static_cast<double>(b.x - a.x);
            x_min = std::min(x_min, x);
            x_max = std::max(x_max, x);
        }
        const int ix0 = std::clamp(static_cast<int>(std::floor(x_min)), 0, w - 1);
        const int ix1 = std::clamp(static_cast<int>(std::ceil(x_max)), 0, w - 1);
        if (ix0 <= ix1) {
            std::uint8_t* row = out.row(y);
            std::fill(row + ix0, row + ix1 + 1, std::uint8_t{255});
        }
    }
    return out;
}

// 水平翻转单通道图像。
Image flip_horizontal(const ImageView& src) {
    Image out(src.width(), src.height(), 1);
    const int w = src.width();
    const int h = src.height();
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* srow = src.row(y);
        std::uint8_t* drow = out.row(y);
        for (int x = 0; x < w; ++x) {
            drow[x] = srow[w - 1 - x];
        }
    }
    return out;
}

// Moore-Neighbor 轮廓追踪：提取二值图所有外/内边界（点序顺时针围绕前景，反转后与上游 cv2.findContours[::-1] 一致）。
std::vector<std::vector<Point>> trace_binary_contours(const ImageView& binary) {
    const int w = binary.width();
    const int h = binary.height();
    std::vector<std::vector<Point>> contours;
    if (w < 3 || h < 3) return contours;

    // 标记所有边界像素（前景且 4-邻域有背景或在图边）。
    std::vector<std::uint8_t> is_border(static_cast<std::size_t>(w) * h, 0);
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* row = binary.row(y);
        for (int x = 0; x < w; ++x) {
            if (row[x] == 0) continue;
            const bool edge = (x == 0 || y == 0 || x == w - 1 || y == h - 1 ||
                               row[x - 1] == 0 || row[x + 1] == 0 ||
                               binary.row(y - 1)[x] == 0 || binary.row(y + 1)[x] == 0);
            if (edge) is_border[static_cast<std::size_t>(y) * w + x] = 1;
        }
    }

    // 8 邻域顺时针偏移：W, NW, N, NE, E, SE, S, SW
    static constexpr int kDx[8] = {-1, -1, 0, 1, 1, 1, 0, -1};
    static constexpr int kDy[8] = {0, -1, -1, -1, 0, 1, 1, 1};
    std::vector<std::uint8_t> visited(static_cast<std::size_t>(w) * h, 0);

    auto at_fg = [&](int x, int y) -> bool {
        return x >= 0 && x < w && y >= 0 && y < h && binary.row(y)[x] != 0;
    };

    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const std::size_t sidx = static_cast<std::size_t>(y) * w + x;
            if (!is_border[sidx] || visited[sidx]) continue;
            // 仅从左侧为背景（或左图边）的边界点起追，避免重复起追同一轮廓。
            if (at_fg(x - 1, y)) continue;

            std::vector<Point> poly;
            poly.reserve(128);
            int cx = x;
            int cy = y;
            int back_dir = 0;  // 上一步背景方向（西）
            int first_nx = -1;
            int first_ny = -1;
            const int max_steps = w * h * 2;
            for (int step = 0; step < max_steps; ++step) {
                visited[static_cast<std::size_t>(cy) * w + cx] = 1;
                int found_dir = -1;
                for (int k = 1; k <= 8; ++k) {
                    const int dir = (back_dir + k) & 7;
                    const int nx = cx + kDx[dir];
                    const int ny = cy + kDy[dir];
                    if (at_fg(nx, ny)) {
                        found_dir = dir;
                        break;
                    }
                }
                if (found_dir < 0) {
                    poly.push_back(Point{cx, cy});
                    break;
                }
                const int nx = cx + kDx[found_dir];
                const int ny = cy + kDy[found_dir];
                if (step == 0) {
                    first_nx = nx;
                    first_ny = ny;
                } else if (cx == x && cy == y && nx == first_nx && ny == first_ny) {
                    // Jacob 终止条件：回到起点且离开方向与首步一致才视为闭合，避免 1px 细腰/8 字形轮廓提前截断。
                    break;
                }
                poly.push_back(Point{cx, cy});
                // 下一步搜索起点：当前进入方向反向
                back_dir = (found_dir + 4) & 7;
                cx = nx;
                cy = ny;
            }
            if (poly.size() >= 24) {
                contours.push_back(std::move(poly));
            }
        }
    }
    return contours;
}

std::optional<InnerBankDivider> find_divider(const std::vector<int>& labels,
                                             const std::vector<InnerCompStat>& stats,
                                             const std::vector<std::uint8_t>& keep) {
    std::vector<int> pools;
    for (std::size_t i = 1; i < stats.size(); ++i) {
        if (i >= keep.size() || keep[i] == 0) continue;
        const auto& st = stats[i];
        if (st.min_x <= 205 && st.max_x + 1 >= 86 && st.width() >= 24 && st.height() >= 8) {
            pools.push_back(st.label);
        }
    }
    for (const int i : pools) {
        const auto& si = stats[static_cast<std::size_t>(i)];
        if (si.min_y > 90 || si.area < 900) continue;

        // 每列上池最底行 upper[x]
        std::array<int, kGridW> upper{};
        upper.fill(-1);
        for (int x = si.min_x; x <= si.max_x; ++x) {
            for (int y = si.max_y; y >= si.min_y; --y) {
                if (labels[static_cast<std::size_t>(y) * kGridW + x] == i) {
                    upper[static_cast<std::size_t>(x)] = y;
                    break;
                }
            }
        }

        for (const int j : pools) {
            if (j == i) continue;
            const auto& sj = stats[static_cast<std::size_t>(j)];
            if (sj.max_y + 1 < 95) continue;

            std::array<int, kGridW> lower{};
            lower.fill(-1);
            std::vector<int> cols;
            cols.reserve(128);
            const int x0 = std::max(si.min_x, sj.min_x);
            const int x1 = std::min(si.max_x, sj.max_x);
            for (int x = x0; x <= x1; ++x) {
                if (upper[static_cast<std::size_t>(x)] < 22) continue;
                for (int y = sj.min_y; y <= sj.max_y; ++y) {
                    if (labels[static_cast<std::size_t>(y) * kGridW + x] == j) {
                        lower[static_cast<std::size_t>(x)] = y;
                        break;
                    }
                }
                const int lo = lower[static_cast<std::size_t>(x)];
                const int up = upper[static_cast<std::size_t>(x)];
                if (lo >= 48) {
                    const int gap = lo - up;
                    if (gap >= 12 && gap <= kInnerBankMaxDividerGap) {
                        cols.push_back(x);
                    }
                }
            }
            if (cols.size() < 18 || cols.back() < 85 || cols.front() > 205) continue;

            std::vector<int> near_cols = cols;
            std::sort(near_cols.begin(), near_cols.end(), [](int a, int b) {
                return std::abs(a - kInnerBankCenterX) < std::abs(b - kInnerBankCenterX);
            });
            if (near_cols.size() > 40) near_cols.resize(40);

            std::vector<int> ups;
            std::vector<int> los;
            ups.reserve(near_cols.size());
            los.reserve(near_cols.size());
            for (const int x : near_cols) {
                ups.push_back(upper[static_cast<std::size_t>(x)]);
                los.push_back(lower[static_cast<std::size_t>(x)]);
            }
            std::sort(ups.begin(), ups.end());
            std::sort(los.begin(), los.end());
            const int top = ups[ups.size() / 2];
            const int bottom = los[los.size() / 2];
            if (top > 138) continue;

            int x1_lip = -1;
            const int fy0 = std::max(0, top - 30);
            const int fy1 = std::min(kGridH - 1, top + 7);
            for (int y = fy0; y <= fy1; ++y) {
                for (int x = kGridW - 1; x >= 0; --x) {
                    if (labels[static_cast<std::size_t>(y) * kGridW + x] == i) {
                        x1_lip = std::max(x1_lip, x);
                        break;
                    }
                }
            }
            int x2_lip = -1;
            const int ry0 = std::max(0, bottom - 8);
            const int ry1 = std::min(kGridH - 1, bottom + 29);
            for (int y = ry0; y <= ry1; ++y) {
                for (int x = kGridW - 1; x >= 0; --x) {
                    if (labels[static_cast<std::size_t>(y) * kGridW + x] == j) {
                        x2_lip = std::max(x2_lip, x);
                        break;
                    }
                }
            }
            if (x1_lip < 0 || x2_lip < 0) continue;
            if (x1_lip >= 315 && x2_lip < 200) {
                x1_lip = std::max(x2_lip, cols.back());
            }
            if (std::min(x1_lip, x2_lip) < 85 ||
                std::abs(x1_lip - x2_lip) > std::min(80, bottom - top + 20)) {
                continue;
            }
            return InnerBankDivider{top, bottom, x1_lip, x2_lip};
        }
    }
    return std::nullopt;
}

} // namespace inner_bank_detail

using namespace inner_bank_detail;

std::vector<Point> convex_hull_2d(std::vector<Point> pts) {
    if (pts.size() <= 1) return pts;
    std::sort(pts.begin(), pts.end(), [](Point a, Point b) {
        return (a.x != b.x) ? (a.x < b.x) : (a.y < b.y);
    });
    pts.erase(std::unique(pts.begin(), pts.end(),
                          [](Point a, Point b) { return a.x == b.x && a.y == b.y; }),
              pts.end());
    if (pts.size() <= 2) return pts;

    auto cross = [](Point o, Point a, Point b) -> long long {
        return (static_cast<long long>(a.x) - o.x) * (static_cast<long long>(b.y) - o.y) -
               (static_cast<long long>(a.y) - o.y) * (static_cast<long long>(b.x) - o.x);
    };
    std::vector<Point> hull;
    hull.reserve(pts.size() * 2);
    for (const Point p : pts) {
        while (hull.size() >= 2 && cross(hull[hull.size() - 2], hull.back(), p) <= 0) {
            hull.pop_back();
        }
        hull.push_back(p);
    }
    const std::size_t lower_sz = hull.size() + 1;
    for (std::size_t i = pts.size() - 1; i-- > 0;) {
        const Point p = pts[i];
        while (hull.size() >= lower_sz && cross(hull[hull.size() - 2], hull.back(), p) <= 0) {
            hull.pop_back();
        }
        hull.push_back(p);
    }
    hull.pop_back();
    return hull;
}

Image repair_pond_walking_mask_small(const ImageView& water_small, int inward_sign) {
    if (water_small.empty() || water_small.width() != kGridW || water_small.height() != kGridH) {
        return Image::from_view(water_small);
    }
    if (inward_sign != 1 && inward_sign != -1) {
        return Image::from_view(water_small);
    }
    Image work = (inward_sign > 0) ? Image::from_view(water_small) : flip_horizontal(water_small);

    // 1/4 分辨率对应原图 464..549 -> 116..137 行，478..793 -> 119..198 列。
    std::vector<double> rows;
    std::vector<double> edges;
    for (int y = 116; y <= 137; y += 3) {
        const std::uint8_t* row = work.row(y);
        if (row[119] == 0 || row[198] != 0) continue;
        int right_edge = -1;
        for (int x = 198; x >= 119; --x) {
            if (row[x] != 0) {
                right_edge = x;
                break;
            }
        }
        if (right_edge >= 119) {
            rows.push_back(static_cast<double>(y));
            edges.push_back(static_cast<double>(right_edge));
        }
    }
    if (rows.size() >= 5) {
        const double n = static_cast<double>(rows.size());
        double sr = 0.0, se = 0.0, srr = 0.0, sre = 0.0;
        for (std::size_t i = 0; i < rows.size(); ++i) {
            sr += rows[i];
            se += edges[i];
            srr += rows[i] * rows[i];
            sre += rows[i] * edges[i];
        }
        const double denom = n * srr - sr * sr;
        if (std::abs(denom) > 1e-6) {
            const double slope = (n * sre - sr * se) / denom;
            const double intercept = (se - slope * sr) / n;
            const double at_feet = slope * 112.5 + intercept;
            double max_err = 0.0;
            for (std::size_t i = 0; i < rows.size(); ++i) {
                max_err = std::max(max_err, std::abs(slope * rows[i] + intercept - edges[i]));
            }
            if (std::abs(slope) <= 1.1 && at_feet >= 130.0 && at_feet < 165.5 && max_err <= 3.5) {
                int bulge_rows = 0;
                std::array<int, kGridH> row_edge{};
                row_edge.fill(-1);
                for (int y = 71; y < 114; ++y) {
                    const std::uint8_t* row = work.row(y);
                    if (row[119] == 0) continue;
                    int e = 119;
                    for (int x = 198; x >= 119; --x) {
                        if (row[x] != 0) {
                            e = x;
                            break;
                        }
                    }
                    const double line_x = slope * static_cast<double>(y) + intercept;
                    if (e < 186 && static_cast<double>(e) > line_x + 2.5) {
                        row_edge[static_cast<std::size_t>(y)] = e;
                        ++bulge_rows;
                    }
                }
                if (bulge_rows >= 5) {
                    for (int y = 71; y < 114; ++y) {
                        const int e = row_edge[static_cast<std::size_t>(y)];
                        if (e < 0) continue;
                        const double line_x = slope * static_cast<double>(y) + intercept;
                        const int limit = static_cast<int>(std::ceil(std::max(line_x, static_cast<double>(e) - 21.0)));
                        std::uint8_t* row = work.row(y);
                        for (int x = std::max(119, limit); x <= 198; ++x) {
                            row[x] = 0;
                        }
                    }
                }
            }
        }
    }
    return (inward_sign > 0) ? work : flip_horizontal(work.view());
}

int InnerBankDivider::edge(int row) const noexcept {
    if (bottom <= top) return upper_lip;
    const double t = std::clamp(static_cast<double>(row - top) / static_cast<double>(bottom - top), 0.0, 1.0);
    return static_cast<int>(std::lround(static_cast<double>(upper_lip) + t * static_cast<double>(lower_lip - upper_lip)));
}

void InnerBankDivider::bridge(Image& steering_mask) const {
    if (steering_mask.empty()) return;
    const int y0 = std::clamp(top - 6, 0, steering_mask.height() - 1);
    const int y1 = std::clamp(bottom + 6, 0, steering_mask.height() - 1);
    for (int y = y0; y <= y1; ++y) {
        const int x_end = std::clamp(edge(y), 0, steering_mask.width() - 1);
        std::uint8_t* row = steering_mask.row(y);
        std::fill(row, row + x_end + 1, std::uint8_t{255});
    }
}

void apply_inner_bank_envelope(Image& steering_mask) {
    if (steering_mask.empty()) return;
    const int w = steering_mask.width();
    const int h = steering_mask.height();

    // 1. 垂直方向闭运算 (65x3) 闭合短凹口，保留直角转弯。
    steering_mask = morph_close_rect_replicate(steering_mask.view(), 3, 65);

    // 2. 收集全部前景边界点计算 2D 凸包并填充包络。
    std::vector<Point> border_pts;
    border_pts.reserve(1024);
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* row = steering_mask.row(y);
        for (int x = 0; x < w; ++x) {
            if (row[x] == 0) continue;
            if (x == 0 || y == 0 || x == w - 1 || y == h - 1 ||
                row[x - 1] == 0 || row[x + 1] == 0 ||
                steering_mask.row(y - 1)[x] == 0 || steering_mask.row(y + 1)[x] == 0) {
                border_pts.push_back(Point{x, y});
            }
        }
    }
    if (border_pts.size() < 3) return;
    const std::vector<Point> hull = convex_hull_2d(std::move(border_pts));
    const Image envelope = fill_convex_polygon_mask(w, h, hull);

    // 3. 凹袋 pockets = envelope - steering_mask：仅填充局部小凹陷，保留宽阔转弯。
    Image pockets(w, h, 1);
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* erow = envelope.row(y);
        const std::uint8_t* srow = steering_mask.row(y);
        std::uint8_t* prow = pockets.row(y);
        for (int x = 0; x < w; ++x) {
            prow[x] = (erow[x] != 0 && srow[x] == 0) ? 255 : 0;
        }
    }
    std::vector<InnerCompStat> pstats;
    const std::vector<int> plabels = connected_components_with_stats(pockets.view(), pstats);
    if (pstats.size() <= 1) return;

    std::vector<bool> local_fill(pstats.size(), false);
    bool all_local = true;
    for (std::size_t i = 1; i < pstats.size(); ++i) {
        const double diag = std::hypot(static_cast<double>(pstats[i].width()),
                                       static_cast<double>(pstats[i].height()));
        if (diag <= static_cast<double>(kInnerBankMaxDividerGap)) {
            local_fill[i] = true;
        } else {
            all_local = false;
        }
    }
    for (int y = 0; y < h; ++y) {
        std::uint8_t* srow = steering_mask.row(y);
        const std::size_t off = static_cast<std::size_t>(y) * w;
        for (int x = 0; x < w; ++x) {
            const int lbl = plabels[off + x];
            if (lbl > 0 && local_fill[static_cast<std::size_t>(lbl)]) {
                srow[x] = 255;
            }
        }
    }
    if (all_local) return;

    // 4. 剔除延伸至图边的细长草刺（radius = 44，距核心 > 1.5*radius 判草刺）。
    const float radius = static_cast<float>(kInnerBankMaxDividerGap) * 0.5f;
    Image land(w, h, 1);
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* srow = steering_mask.row(y);
        std::uint8_t* lrow = land.row(y);
        for (int x = 0; x < w; ++x) {
            lrow[x] = (srow[x] == 0) ? 255 : 0;
        }
    }
    const std::vector<float> land_dist = chamfer_dist_to_zero(land.view());
    Image not_core(w, h, 1);
    bool has_core = false;
    for (int y = 0; y < h; ++y) {
        std::uint8_t* ncrow = not_core.row(y);
        const std::size_t off = static_cast<std::size_t>(y) * w;
        for (int x = 0; x < w; ++x) {
            if (land_dist[off + x] > radius) {
                ncrow[x] = 0;
                has_core = true;
            } else {
                ncrow[x] = 255;
            }
        }
    }
    if (!has_core) return;

    const std::vector<float> dist_from_core = chamfer_dist_to_zero(not_core.view());
    Image removed(w, h, 1);
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* erow = envelope.row(y);
        const std::uint8_t* srow = steering_mask.row(y);
        std::uint8_t* rrow = removed.row(y);
        const std::size_t off = static_cast<std::size_t>(y) * w;
        for (int x = 0; x < w; ++x) {
            rrow[x] = (dist_from_core[off + x] > radius && erow[x] != 0 && srow[x] == 0) ? 255 : 0;
        }
    }
    std::vector<InnerCompStat> rstats;
    const std::vector<int> rlabels = connected_components_with_stats(removed.view(), rstats);
    std::vector<bool> is_spur(rstats.size(), false);
    for (int y = 0; y < h; ++y) {
        const std::size_t off = static_cast<std::size_t>(y) * w;
        for (int x = 0; x < w; ++x) {
            const int lbl = rlabels[off + x];
            if (lbl > 0 && dist_from_core[off + x] > 1.5f * radius) {
                is_spur[static_cast<std::size_t>(lbl)] = true;
            }
        }
    }
    for (int y = 0; y < h; ++y) {
        std::uint8_t* srow = steering_mask.row(y);
        const std::size_t off = static_cast<std::size_t>(y) * w;
        for (int x = 0; x < w; ++x) {
            const int lbl = rlabels[off + x];
            if (lbl > 0 && is_spur[static_cast<std::size_t>(lbl)]) {
                srow[x] = 255;
            }
        }
    }
}

} // namespace petit
