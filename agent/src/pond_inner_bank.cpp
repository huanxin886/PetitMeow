#include "pond_inner_bank.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <numbers>
#include <numeric>
#include <vector>

#include "petit/pond.hpp"

namespace petit {
namespace {

constexpr double kPi = std::numbers::pi;
constexpr int kGridW = kInnerBankGridW;
constexpr int kGridH = kInnerBankGridH;

struct InnerCompStat {
    int label = 0;
    int min_x = 0;
    int max_x = 0;
    int min_y = 0;
    int max_y = 0;
    int area = 0;

    int width() const noexcept { return (area > 0) ? (max_x - min_x + 1) : 0; }
    int height() const noexcept { return (area > 0) ? (max_y - min_y + 1) : 0; }
};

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
                                             const std::vector<InnerCompStat>& stats) {
    std::vector<int> pools;
    for (std::size_t i = 1; i < stats.size(); ++i) {
        const auto& st = stats[i];
        if (st.min_x <= 205 && st.max_x + 1 >= 86 && st.width() >= 24 && st.height() >= 8 && st.area >= 180) {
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

bool fish_matches_quality(const FishShadow& f, std::string_view quality) noexcept {
    if (quality == "gold_only") return f.is_gold;
    return true;
}

double fish_dist_720(const FishShadow& f, double scale) noexcept {
    const double inv_s = 1.0 / std::max(0.25, scale);
    const double fx = static_cast<double>(f.cx) * inv_s;
    const double fy = static_cast<double>(f.cy) * inv_s;
    return std::hypot(fx - 640.0, fy - 450.0);
}

bool close_ahead_720(const FishShadow& f, double scale) noexcept {
    const double inv_s = 1.0 / std::max(0.25, scale);
    return static_cast<double>(f.cy) * inv_s >= 185.0 &&
           fish_dist_720(f, scale) <= kInnerBankReadyMaxDistPx720;
}

struct BankLane {
    Point origin_720{640, 450};
    Image ground_small;       // 320x180 原方向障碍图（原始水面 + 导航桥接）
    std::vector<Point> pts_720;
    std::size_t start_idx = 0;
    int sign = 0;
};

std::optional<BankLane> build_bank_lane(const ImageView& water_mask, int inward_sign) {
    if (inward_sign != 1 && inward_sign != -1) return std::nullopt;
    auto bank = InnerBankGeometry::build(water_mask, inward_sign);
    if (!bank) return std::nullopt;
    const std::vector<Point> path = bank->trace(450.0 / kInnerBankScale, kInnerBankCastOffsetPx720);
    if (path.size() < 4) return std::nullopt;

    auto sample_arc = [&](const std::vector<Point>& raw) -> std::vector<Point> {
        const auto vis = InnerBankGeometry::visible_arc(raw);
        if (vis.empty()) return {};
        std::vector<double> cum(vis.size(), 0.0);
        for (std::size_t i = 1; i < vis.size(); ++i) {
            cum[i] = cum[i - 1] + std::hypot(static_cast<double>(vis[i].x - vis[i - 1].x),
                                             static_cast<double>(vis[i].y - vis[i - 1].y));
        }
        std::size_t end = vis.size() - 1;
        for (std::size_t i = 0; i < vis.size(); ++i) {
            if (cum[i] >= 100.0) {
                end = std::min(vis.size() - 1, i + 1);
                break;
            }
        }
        std::vector<Point> out;
        for (std::size_t i = 0; i < end; i += 3) {
            out.push_back(bank->screen_xy_720(vis[i]));
        }
        out.push_back(bank->screen_xy_720(vis[end]));
        return out;
    };

    std::vector<Point> rev = path;
    std::reverse(rev.begin(), rev.end());
    std::rotate(rev.rbegin(), rev.rbegin() + 1, rev.rend());

    const auto forward = sample_arc(path);
    const auto backward = sample_arc(rev);
    if (forward.empty() || backward.empty()) return std::nullopt;

    BankLane lane;
    lane.sign = bank->inward;
    lane.ground_small = (bank->inward > 0) ? bank->raw_water.clone() : flip_horizontal(bank->raw_water.view());
    const Image blocked = (bank->inward > 0) ? bank->steering.clone() : flip_horizontal(bank->steering.view());
    for (int y = 0; y < kGridH; ++y) {
        std::uint8_t* grow = lane.ground_small.row(y);
        const std::uint8_t* brow = blocked.row(y);
        for (int x = 0; x < kGridW; ++x) {
            if (brow[x] != 0) grow[x] = 255;
        }
    }

    // backward[:0:-1] + forward
    lane.pts_720.reserve(backward.size() - 1 + forward.size());
    for (std::size_t i = backward.size(); i-- > 1;) {
        lane.pts_720.push_back(backward[i]);
    }
    lane.start_idx = lane.pts_720.size();
    lane.pts_720.insert(lane.pts_720.end(), forward.begin(), forward.end());
    return lane;
}

bool ground_at_720(const Image& ground_small, Point pt_720) noexcept {
    const int sx = std::clamp(pt_720.x / kInnerBankScale, 0, kGridW - 1);
    const int sy = std::clamp(pt_720.y / kInnerBankScale, 0, kGridH - 1);
    return ground_small.row(sy)[sx] != 0;
}

std::optional<std::size_t> bank_index_for_fish(const FishShadow& fish,
                                               const ImageView& water_mask,
                                               Size frame_size,
                                               const BankLane& lane,
                                               double vx_720,
                                               double vy_720,
                                               double scale) {
    const double inv_s = 1.0 / std::max(0.25, scale);
    const double fish_x720 = static_cast<double>(fish.cx) * inv_s;
    const double fish_y720 = static_cast<double>(fish.cy) * inv_s;

    const auto& pts = lane.pts_720;
    const std::size_t start = lane.start_idx;
    if (pts.size() < 2 || start >= pts.size()) return std::nullopt;

    const Point sp = pts[start];
    const Point ahead = pts[std::min(pts.size() - 1, start + 9)];
    const double ux = static_cast<double>(ahead.x - sp.x);
    const double uy = static_cast<double>(ahead.y - sp.y);
    const double tol = 16.0 * std::hypot(ux, uy);

    std::vector<std::pair<double, std::size_t>> options;
    options.reserve(pts.size());
    for (std::size_t i = 0; i < pts.size(); ++i) {
        const Point p = pts[i];
        const Point a = pts[i > 4 ? i - 4 : 0];
        const Point b = pts[std::min(pts.size() - 1, i + 4)];
        const double tx = static_cast<double>(b.x - a.x);
        const double ty = static_cast<double>(b.y - a.y);
        const double span = std::hypot(tx, ty);
        if (span < 32.0 || p.x < 45 || p.x >= 1235 || p.y < 75 || p.y >= 660) continue;
        if (static_cast<double>(lane.sign) *
                (static_cast<double>(p.x - sp.x) * uy - static_cast<double>(p.y - sp.y) * ux) >
            tol) {
            continue;
        }
        const double travel = std::hypot(static_cast<double>(p.x - lane.origin_720.x),
                                         static_cast<double>(p.y - lane.origin_720.y));
        const double arrival = std::min(0.72, travel / kInnerBankWalkPxPerSec);
        const double fx = fish_x720 + vx_720 * arrival - static_cast<double>(p.x);
        const double fy = fish_y720 + vy_720 * arrival - static_cast<double>(p.y);
        const double normal = static_cast<double>(lane.sign) * (fx * ty - fy * tx) / span;
        const double along = std::abs(fx * tx + fy * ty) / span;
        const double dist = std::hypot(fx, fy);
        if (normal < 36.0 || dist > 550.0 || ground_at_720(lane.ground_small, p)) continue;
        const double score = dist + 0.22 * along + 0.035 * travel;
        options.emplace_back(score, i);
    }
    std::sort(options.begin(), options.end());
    for (const auto& [score, idx] : options) {
        (void)score;
        const Point p_frame{
            static_cast<int>(std::lround(pts[idx].x * scale)),
            static_cast<int>(std::lround(pts[idx].y * scale)),
        };
        if (detail::pond_has_single_shore(water_mask, frame_size, p_frame, Point{fish.cx, fish.cy}, scale)) {
            return idx;
        }
    }
    return std::nullopt;
}

BankPosition compute_safe_stride(const std::vector<Point>& path_720,
                                 const Image& ground_small,
                                 const FishShadow* approach_fish,
                                 double scale) {
    BankPosition best;
    best.path_720 = path_720;
    if (path_720.size() < 2) return best;

    const Point origin = path_720.front();
    const Image k3 = make_ellipse_kernel(3, 3);
    const Image obstacle = dilate_binary(erode_binary(ground_small.view(), k3.view()).view(), k3.view());
    Image free_bin(kGridW, kGridH, 1);
    for (int y = 0; y < kGridH; ++y) {
        const std::uint8_t* orow = obstacle.row(y);
        std::uint8_t* frow = free_bin.row(y);
        for (int x = 0; x < kGridW; ++x) {
            frow[x] = (orow[x] == 0) ? 255 : 0;
        }
    }
    const std::vector<float> free_dist = chamfer_dist_to_zero(free_bin.view());
    auto free_px_at = [&](int x720, int y720) -> double {
        const int sx = std::clamp(x720 / kInnerBankScale, 0, kGridW - 1);
        const int sy = std::clamp(y720 / kInnerBankScale, 0, kGridH - 1);
        return static_cast<double>(free_dist[static_cast<std::size_t>(sy) * kGridW + sx]) * kInnerBankScale;
    };

    const double margin = std::min(approach_fish != nullptr ? 14.0 : 26.0, free_px_at(origin.x, origin.y));
    Point waypoint = path_720.back();
    const Point anchor = (approach_fish != nullptr && path_720.size() > 1) ? path_720[1] : path_720[0];
    for (std::size_t i = 1; i < path_720.size(); ++i) {
        const Point p = path_720[i];
        const double dist = std::hypot(static_cast<double>(p.x - origin.x), static_cast<double>(p.y - origin.y));
        bool bent = false;
        if (dist >= 65.0) {
            const double seg_len = std::hypot(static_cast<double>(p.x - anchor.x), static_cast<double>(p.y - anchor.y));
            for (std::size_t k = 1; k < i; ++k) {
                const double cross = std::abs(
                    static_cast<double>(path_720[k].x - anchor.x) * static_cast<double>(p.y - anchor.y) -
                    static_cast<double>(path_720[k].y - anchor.y) * static_cast<double>(p.x - anchor.x));
                if (cross > 34.0 * seg_len) {
                    bent = true;
                    break;
                }
            }
        }
        if (dist >= 132.0 || bent) {
            waypoint = p;
            break;
        }
    }

    const double tx = static_cast<double>(waypoint.x - origin.x);
    const double ty = static_cast<double>(waypoint.y - origin.y);
    double best_err = std::hypot(tx, ty);
    const double inv_s = 1.0 / std::max(0.25, scale);
    const double afx = approach_fish ? static_cast<double>(approach_fish->cx) * inv_s : 0.0;
    const double afy = approach_fish ? static_cast<double>(approach_fish->cy) * inv_s : 0.0;

    static constexpr std::array<std::pair<int, int>, 8> kDirs = {{
        {0, -1}, {-1, 0}, {1, 0}, {0, 1}, {-1, -1}, {1, -1}, {-1, 1}, {1, 1},
    }};
    for (const auto [sx, sy] : kDirs) {
        const double norm = std::hypot(static_cast<double>(sx), static_cast<double>(sy));
        const int reach = std::min(144, static_cast<int>(std::lround((tx * sx + ty * sy) / norm)));
        for (int len = 6; len <= reach; len += 6) {
            const int dx = static_cast<int>(std::lround(len * sx / norm));
            const int dy = static_cast<int>(std::lround(len * sy / norm));
            const int nx = origin.x + dx;
            const int ny = origin.y + dy;
            if (nx < 0 || nx >= 1280 || ny < 0 || ny >= 720) break;
            if (free_px_at(nx, ny) < margin) break;
            if (approach_fish != nullptr) {
                if (2.0 * ((afx - origin.x) * dx + (afy - origin.y) * dy) <=
                    static_cast<double>(dx * dx + dy * dy)) {
                    continue;
                }
            }
            const double rem = std::hypot(tx - dx, ty - dy);
            if (len >= 36 && rem < best_err && free_px_at(nx, ny) >= 14.0) {
                best.dx_720 = dx;
                best.dy_720 = dy;
                best.move_angle = std::atan2(static_cast<double>(dy), static_cast<double>(dx));
                best.needs_move = true;
                best.is_backward = (sy > 0);
                best_err = rem;
            }
        }
    }
    return best;
}

}  // namespace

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

std::optional<InnerBankGeometry> InnerBankGeometry::build(const ImageView& water_mask,
                                                          int preferred_inward) {
    if (water_mask.empty() || water_mask.channels() != 1) return std::nullopt;
    Image small = (water_mask.width() == kGridW && water_mask.height() == kGridH)
                      ? Image::from_view(water_mask)
                      : resize(water_mask, kGridW, kGridH, InterpMode::Nearest);
    for (int y = 0; y < kGridH; ++y) {
        std::uint8_t* row = small.row(y);
        for (int x = 0; x < kGridW; ++x) {
            row[x] = (row[x] != 0) ? 255 : 0;
        }
    }

    if (preferred_inward == 1 || preferred_inward == -1) {
        small = repair_pond_walking_mask_small(small.view(), preferred_inward);
    }

    // 裁切 HUD 覆盖角。
    for (int y = 0; y < 14; ++y) std::fill(small.row(y), small.row(y) + kGridW, std::uint8_t{0});
    for (int y = 0; y < 26; ++y) {
        std::fill(small.row(y), small.row(y) + 48, std::uint8_t{0});
        std::fill(small.row(y) + 188, small.row(y) + kGridW, std::uint8_t{0});
    }
    for (int y = 149; y < kGridH; ++y) std::fill(small.row(y), small.row(y) + 60, std::uint8_t{0});
    for (int y = 134; y < kGridH; ++y) std::fill(small.row(y) + 276, small.row(y) + kGridW, std::uint8_t{0});

    int inward = preferred_inward;
    if (inward == 0) {
        int left_cnt = 0;
        int right_cnt = 0;
        for (int y = 71; y < 150; ++y) {
            const std::uint8_t* row = small.row(y);
            for (int x = 67; x < 156; ++x) {
                if (row[x] != 0) ++left_cnt;
            }
            for (int x = 164; x < 253; ++x) {
                if (row[x] != 0) ++right_cnt;
            }
        }
        const int mx = std::max(left_cnt, right_cnt);
        if (mx < 400 || std::abs(left_cnt - right_cnt) < static_cast<int>(std::lround(0.15 * mx))) {
            return std::nullopt;
        }
        inward = (left_cnt > right_cnt) ? 1 : -1;
    }

    Image oriented = (inward > 0) ? small.clone() : flip_horizontal(small.view());
    std::vector<InnerCompStat> stats;
    const std::vector<int> labels = connected_components_with_stats(oriented.view(), stats);

    Image steering(kGridW, kGridH, 1);
    int kept_px = 0;
    for (int y = 0; y < kGridH; ++y) {
        std::uint8_t* srow = steering.row(y);
        const std::size_t off = static_cast<std::size_t>(y) * kGridW;
        for (int x = 0; x < kGridW; ++x) {
            const int lbl = labels[off + x];
            if (lbl > 0 && stats[static_cast<std::size_t>(lbl)].area >= 180) {
                srow[x] = 255;
                ++kept_px;
            } else {
                srow[x] = 0;
            }
        }
    }
    if (kept_px < 950) return std::nullopt;

    apply_inner_bank_envelope(steering);
    const auto div = find_divider(labels, stats);
    if (div.has_value() && (div->bottom >= 96 || (div->bottom - div->top) > 64)) {
        div->bridge(steering);
    }

    InnerBankGeometry geom;
    geom.inward = inward;
    geom.raw_water = std::move(oriented);
    geom.steering = std::move(steering);
    geom.divider = div;
    return geom;
}

std::vector<Point> InnerBankGeometry::trace(double origin_y_small, double clearance_px_720) const {
    Image land(kGridW, kGridH, 1);
    for (int y = 0; y < kGridH; ++y) {
        const std::uint8_t* srow = steering.row(y);
        std::uint8_t* lrow = land.row(y);
        for (int x = 0; x < kGridW; ++x) {
            lrow[x] = (srow[x] == 0) ? 255 : 0;
        }
    }
    const std::vector<float> dist = chamfer_dist_to_zero(land.view());
    const float thresh = static_cast<float>(clearance_px_720 / static_cast<double>(kInnerBankScale));
    Image walkable(kGridW, kGridH, 1);
    for (int y = 0; y < kGridH; ++y) {
        std::uint8_t* wrow = walkable.row(y);
        const std::size_t off = static_cast<std::size_t>(y) * kGridW;
        for (int x = 0; x < kGridW; ++x) {
            wrow[x] = (dist[off + x] >= thresh) ? 255 : 0;
        }
    }

    const auto contours = trace_binary_contours(walkable.view());
    double closest = 55.0;
    std::vector<Point> best_path;
    for (const auto& raw_contour : contours) {
        if (raw_contour.size() < 24) continue;
        // trace_binary_contours 已按顺时针围绕可走陆地追踪：
        // 靠左侧水面的内岸边缘自然沿屏幕向上（前进方向）单调推进，与上游 cv2.findContours[::-1] 一致。
        std::vector<Point> pts = raw_contour;
        std::size_t start_i = 0;
        double min_d = std::numeric_limits<double>::infinity();
        for (std::size_t i = 0; i < pts.size(); ++i) {
            const double d = std::hypot(static_cast<double>(pts[i].x - kInnerBankCenterX),
                                        static_cast<double>(pts[i].y) - origin_y_small);
            if (d < min_d) {
                min_d = d;
                start_i = i;
            }
        }
        if (min_d > closest) continue;

        // 禁止跨真实水面附着到对岸（允许角色脚下极短涉水前缀，禁止二次入水）。
        constexpr int kSamples = 57;
        std::array<std::uint8_t, kSamples> crossing{};
        int wet_sum = 0;
        for (int k = 0; k < kSamples; ++k) {
            const double t = static_cast<double>(k) / static_cast<double>(kSamples - 1);
            const int sx = std::clamp(
                static_cast<int>(std::lround(kInnerBankCenterX + t * (pts[start_i].x - kInnerBankCenterX))),
                0, kGridW - 1);
            const int sy = std::clamp(
                static_cast<int>(std::lround(origin_y_small + t * (pts[start_i].y - origin_y_small))),
                0, kGridH - 1);
            crossing[static_cast<std::size_t>(k)] = (raw_water.row(sy)[sx] != 0) ? 1 : 0;
            wet_sum += crossing[static_cast<std::size_t>(k)];
        }
        bool blocked_by_water = false;
        if (crossing[0] != 0) {
            for (int k = 1; k < kSamples; ++k) {
                if (crossing[static_cast<std::size_t>(k)] == 1 && crossing[static_cast<std::size_t>(k - 1)] == 0) {
                    blocked_by_water = true;
                    break;
                }
            }
            if (static_cast<double>(wet_sum) * min_d > 10.0 * kSamples) {
                blocked_by_water = true;
            }
        } else {
            for (int k = 4; k < kSamples; ++k) {
                if (crossing[static_cast<std::size_t>(k)] != 0) {
                    blocked_by_water = true;
                    break;
                }
            }
        }
        if (blocked_by_water) continue;

        std::rotate(pts.begin(), pts.begin() + static_cast<std::ptrdiff_t>(start_i), pts.end());
        best_path = std::move(pts);
        closest = min_d;
    }
    return best_path;
}

std::vector<Point> InnerBankGeometry::visible_arc(const std::vector<Point>& pts) {
    for (std::size_t i = 0; i < pts.size(); ++i) {
        if (pts[i].x < 3 || pts[i].x >= 317 || pts[i].y < 3 || pts[i].y >= 177) {
            return std::vector<Point>(pts.begin(), pts.begin() + static_cast<std::ptrdiff_t>(i));
        }
    }
    return pts;
}

Point InnerBankGeometry::screen_xy_720(Point small_pt) const noexcept {
    const int sx = (inward < 0) ? (kGridW - 1 - small_pt.x) : small_pt.x;
    return Point{sx * kInnerBankScale, small_pt.y * kInnerBankScale};
}

void BankSightings::clear() noexcept {
    pair.reset();
    previous.reset();
    pending.reset();
    previous_at = -std::numeric_limits<double>::infinity();
    seen_at = -std::numeric_limits<double>::infinity();
    lost_lock = false;
}

void BankSightings::observe(const std::vector<FishShadow>& fishes,
                            const FishShadow& active,
                            double now_s,
                            std::string_view quality,
                            double scale) {
    const double s = std::max(0.25, scale);
    const double inv_s = 1.0 / s;
    const double active_max_dim = std::max(active.box.w, active.box.h) * inv_s;
    std::vector<FishShadow> others;
    for (const auto& f : fishes) {
        if (!fish_matches_quality(f, quality)) continue;
        const double max_dim = std::max(f.box.w, f.box.h) * inv_s;
        if (f.peak_contrast < 48.0 || max_dim > 155.0) continue;
        const double dist = std::hypot(static_cast<double>(f.cx - active.cx),
                                       static_cast<double>(f.cy - active.cy)) *
                            inv_s;
        if (dist >= std::max(76.0, 0.5 * (active_max_dim + max_dim))) {
            others.push_back(f);
        }
    }
    if (others.size() == 1 && others.front().is_gold == active.is_gold) {
        pair = std::make_pair(active, others.front());
    } else {
        pair.reset();
    }
    if (others.empty() || now_s < previous_at + 0.10) return;
    if (previous.has_value() && (now_s - previous_at) <= 1.4) {
        const FishShadow* best = nullptr;
        double best_d = 104.0 * s;
        for (const auto& o : others) {
            if (o.is_gold != previous->is_gold) continue;
            const double d = std::hypot(static_cast<double>(o.cx - previous->cx),
                                        static_cast<double>(o.cy - previous->cy));
            if (d <= best_d) {
                best_d = d;
                best = &o;
            }
        }
        if (best != nullptr) {
            pending = *best;
            seen_at = now_s;
            lost_lock = false;
        }
    }
    previous = *std::max_element(others.begin(), others.end(),
                                 [](const FishShadow& a, const FishShadow& b) { return a.cy < b.cy; });
    previous_at = now_s;
}

std::optional<FishShadow> BankSightings::take(double now_s) noexcept {
    std::optional<FishShadow> fish;
    if (pending.has_value() && (now_s - seen_at) >= 0.0 && (now_s - seen_at) < 15.0) {
        fish = pending;
    }
    clear();
    return fish;
}

bool BankSightings::can_recheck(const FishShadow& fish, bool moving, double scale) noexcept {
    const double inv_s = 1.0 / std::max(0.25, scale);
    const double cy720 = static_cast<double>(fish.cy) * inv_s;
    const double max_dim = std::max(fish.box.w, fish.box.h) * inv_s;
    return cy720 >= (moving ? 360.0 : 510.0) && fish.peak_contrast >= 48.0 && max_dim <= 180.0;
}

bool BankSightings::remember_passed(const FishShadow& fish,
                                    double now_s,
                                    bool moving,
                                    double scale) noexcept {
    if (!can_recheck(fish, moving, scale)) return false;
    pending = fish;
    seen_at = now_s;
    lost_lock = true;
    return true;
}

bool InnerBankRoute::anticipate(const std::vector<FishShadow>& fishes,
                                double now_s,
                                double scale) noexcept {
    if (inward == 0) return now_s < careful_until_s;
    const double inv_s = 1.0 / std::max(0.25, scale);
    const double sign = (inward > 0) ? -1.0 : 1.0;
    for (const auto& f : fishes) {
        const double cx = static_cast<double>(f.cx) * inv_s;
        const double cy = static_cast<double>(f.cy) * inv_s;
        const double dist = std::hypot(cx - 640.0, cy - 450.0);
        if ((cx - 640.0) * sign >= -65.0 && cy >= 65.0 && cy < 560.0 && dist < 570.0 &&
            f.peak_contrast >= 32.0) {
            careful_until_s = now_s + 1.45;
            break;
        }
    }
    return now_s < careful_until_s;
}

double InnerBankRoute::backstep_seconds(const FishShadow& fish,
                                        double now_s,
                                        double scale) noexcept {
    const double cy720 = static_cast<double>(fish.cy) / std::max(0.25, scale);
    if (cy720 < 540.0 || (now_s - last_reverse_s) < 4.0) return 0.0;
    last_reverse_s = now_s;
    return std::clamp((cy720 - 440.0) / 305.0 + 0.06, 0.32, 0.74);
}

InnerBankPlan InnerBankRoute::plan(const ImageView& water_mask,
                                   const CoordMapper& mapper,
                                   double current_heading) {
    InnerBankPlan out;
    out.observation.status = RouteStatus::Lost;
    out.observation.heading = current_heading;
    out.observation.angle = current_heading;
    out.observation.feet = route_feet(mapper);
    rejoin_dx_720 = 0;

    if (water_mask.empty()) {
        out.fallback_reason = "water_mask_missing";
        return out;
    }
    auto bank = InnerBankGeometry::build(water_mask, inward);
    if (!bank) {
        out.fallback_reason = "inner_bank_geometry_unavailable";
        return out;
    }

    // 误入塘间岔路恢复：角色脚下在导航桥接带内但真实水面为干地时，检查向内圈回归路径是否全干地。
    if (bank->steering.row(kInnerBankFeetY)[kInnerBankCenterX] != 0 &&
        bank->raw_water.row(kInnerBankFeetY)[kInnerBankCenterX] == 0) {
        int mainland_offset = -1;
        for (int x = kInnerBankCenterX; x < kGridW; ++x) {
            if (bank->steering.row(kInnerBankFeetY)[x] == 0) {
                mainland_offset = x - kInnerBankCenterX - 1;
                break;
            }
        }
        if (mainland_offset > kInnerBankOffsetCells) {
            const int step = std::min(36, mainland_offset + 10);
            bool dry_strip = true;
            const int x_end = std::min(kGridW - 1, kInnerBankCenterX + step);
            for (int y = std::max(0, kInnerBankFeetY - 2);
                 y <= std::min(kGridH - 1, kInnerBankFeetY + 2) && dry_strip; ++y) {
                const std::uint8_t* wrow = bank->raw_water.row(y);
                for (int x = kInnerBankCenterX; x <= x_end; ++x) {
                    if (wrow[x] != 0) {
                        dry_strip = false;
                        break;
                    }
                }
            }
            if (dry_strip) {
                inward = bank->inward;
                rejoin_dx_720 = bank->inward * step * kInnerBankScale;
                out.rejoin_dx_720 = rejoin_dx_720;
                out.fallback_reason = "junction_rejoin_required";
                return out;
            }
        }
        out.fallback_reason = "in_divider_no_dry_rejoin";
        return out;
    }

    auto path = bank->trace(kInnerBankCenterY, kInnerBankOffsetCells * kInnerBankScale);
    if (path.empty()) {
        out.fallback_reason = "no_reachable_inner_contour";
        return out;
    }
    path = InnerBankGeometry::visible_arc(path);
    if (path.size() < 12) {
        out.fallback_reason = "visible_arc_too_short";
        return out;
    }

    const double closest_small = std::hypot(static_cast<double>(path[0].x - kInnerBankCenterX),
                                            static_cast<double>(path[0].y - kInnerBankCenterY));
    std::vector<double> lengths(path.size(), 0.0);
    for (std::size_t i = 1; i < path.size(); ++i) {
        lengths[i] = lengths[i - 1] +
                     std::hypot(static_cast<double>(path[i].x - path[i - 1].x),
                                static_cast<double>(path[i].y - path[i - 1].y)) *
                         kInnerBankScale;
    }
    auto sample_at = [&](double lookahead_720) -> Point {
        std::size_t idx = path.size() - 1;
        for (std::size_t i = 0; i < lengths.size(); ++i) {
            if (lengths[i] >= lookahead_720) {
                idx = std::min(path.size() - 1, i + 1);
                break;
            }
        }
        return bank->screen_xy_720(path[idx]);
    };

    const Point seed_720 = bank->screen_xy_720(path[0]);
    const Point near_720 = sample_at(138.0);
    const Point far_720 = sample_at(295.0);

    auto bearing_from_center = [](Point p) -> double {
        return std::atan2(static_cast<double>(p.x - kInnerBankCenterX * kInnerBankScale),
                          static_cast<double>(kInnerBankCenterY * kInnerBankScale - p.y)) *
               180.0 / kPi;
    };
    double bearing_deg = bearing_from_center(near_720);
    const double preview_deg = bearing_from_center(far_720);

    // 抛竿后背对岸线时沿有向切线原地回正，不把角色拉向草刺。
    if (bearing_deg * static_cast<double>(bank->inward) < -62.0 || std::abs(bearing_deg) > 141.0) {
        const double seed_to_near = std::hypot(static_cast<double>(near_720.x - seed_720.x),
                                               static_cast<double>(near_720.y - seed_720.y));
        if (inward == 0 || realignments >= kInnerBankMaxRealignments || seed_to_near < 110.0) {
            out.fallback_reason = "inner_bank_misaligned";
            return out;
        }
        const double tangent_deg =
            std::atan2(static_cast<double>(near_720.x - seed_720.x),
                       static_cast<double>(seed_720.y - near_720.y)) *
            180.0 / kPi;
        ++realignments;
        advance_once = true;
        out.realigning = true;
        bearing_deg = tangent_deg;
    } else {
        inward = bank->inward;
        realignments = 0;
        attempts = 0;
    }

    const double s = std::max(0.25, mapper.scale());
    out.near_xy_720 = near_720;
    out.far_xy_720 = far_720;
    out.bearing_deg = bearing_deg;
    out.preview_bearing_deg = preview_deg;
    out.reach_px_720 = lengths.back();
    out.dist_to_line_px_720 = closest_small * kInnerBankScale;

    // 屏幕弧度：上方 (-pi/2) + bearing_deg 偏转。
    const double screen_angle = std::remainder(-kPi * 0.5 + bearing_deg * kPi / 180.0, 2.0 * kPi);
    out.observation.status = RouteStatus::Follow;
    out.observation.angle = screen_angle;
    out.observation.heading = current_heading;
    out.observation.bend = (std::abs(bearing_deg) >= 26.0 || std::abs(preview_deg) >= 38.0 || out.realigning);
    out.observation.nearest = Point{
        static_cast<int>(std::lround(seed_720.x * s)),
        static_cast<int>(std::lround(seed_720.y * s)),
    };
    return out;
}

std::vector<FishShadow> order_fish_along_inner_bank(const std::vector<FishShadow>& candidates,
                                                    const ImageView& water_mask,
                                                    Size frame_size,
                                                    int inward_sign,
                                                    std::string_view quality,
                                                    double scale) {
    if (candidates.size() < 2) return candidates;
    const auto lane = build_bank_lane(water_mask, inward_sign);
    const bool gold_first = (quality == "gold_priority");
    const double inv_s = 1.0 / std::max(0.25, scale);

    struct Keyed {
        bool non_gold_penalty;
        double along_key;
        double neg_cy;
        std::size_t orig_idx;
    };
    std::vector<Keyed> keyed;
    keyed.reserve(candidates.size());
    for (std::size_t i = 0; i < candidates.size(); ++i) {
        const auto& f = candidates[i];
        const bool penalty = gold_first && !f.is_gold;
        const double cy720 = static_cast<double>(f.cy) * inv_s;
        double along = (450.0 - cy720) / 12.0;
        if (lane.has_value()) {
            if (const auto idx = bank_index_for_fish(f, water_mask, frame_size, *lane, 0.0, 0.0, scale)) {
                along = static_cast<double>(static_cast<std::ptrdiff_t>(*idx) -
                                            static_cast<std::ptrdiff_t>(lane->start_idx));
            }
        }
        keyed.push_back(Keyed{penalty, along, -cy720, i});
    }
    std::sort(keyed.begin(), keyed.end(), [](const Keyed& a, const Keyed& b) {
        if (a.non_gold_penalty != b.non_gold_penalty) return !a.non_gold_penalty;
        if (a.along_key != b.along_key) return a.along_key < b.along_key;
        if (a.neg_cy != b.neg_cy) return a.neg_cy < b.neg_cy;
        return a.orig_idx < b.orig_idx;
    });
    std::vector<FishShadow> out;
    out.reserve(candidates.size());
    for (const auto& k : keyed) {
        out.push_back(candidates[k.orig_idx]);
    }
    return out;
}

std::vector<FishShadow> select_inner_bank_targets(const std::vector<FishShadow>& eligible,
                                                  const ImageView& water_mask,
                                                  Size frame_size,
                                                  int inward_sign,
                                                  std::string_view quality,
                                                  bool tracking,
                                                  double scale) {
    if (water_mask.empty()) return {};
    const double s = std::max(0.25, scale);
    const double inv_s = 1.0 / s;
    const Point feet{
        static_cast<int>(std::lround(640.0 * s)),
        static_cast<int>(std::lround(450.0 * s)),
    };
    std::vector<FishShadow> candidates;
    for (const auto& f : eligible) {
        if (!fish_matches_quality(f, quality)) continue;
        const double dist = fish_dist_720(f, s);
        const double cy720 = static_cast<double>(f.cy) * inv_s;
        if (dist > (tracking ? kInnerBankTrackDistPx720 : kInnerBankFishMaxDistPx720)) continue;
        if (!tracking && ((cy720 < 215.0 && !close_ahead_720(f, s)) || (cy720 < 290.0 && dist > 475.0))) {
            continue;
        }
        if (tracking && cy720 < 165.0) continue;
        if (detail::pond_has_single_shore(water_mask, frame_size, feet, Point{f.cx, f.cy}, s)) {
            candidates.push_back(f);
        }
    }
    return order_fish_along_inner_bank(candidates, water_mask, frame_size, inward_sign, quality, s);
}

bool inner_bank_cast_in_range(const FishShadow& fish,
                              const ImageView& water_mask,
                              Size frame_size,
                              double scale) {
    if (water_mask.empty()) return false;
    const double s = std::max(0.25, scale);
    const double inv_s = 1.0 / s;
    const double cy720 = static_cast<double>(fish.cy) * inv_s;
    const double dist = fish_dist_720(fish, s);
    const Point feet{
        static_cast<int>(std::lround(640.0 * s)),
        static_cast<int>(std::lround(450.0 * s)),
    };
    if (close_ahead_720(fish, s) || (cy720 >= 300.0 && dist <= kInnerBankLowerReadyMaxDistPx720)) {
        return detail::pond_has_single_shore(water_mask, frame_size, feet, Point{fish.cx, fish.cy}, s);
    }
    return cy720 >= 215.0 && dist <= kInnerBankReadyMaxDistPx720 &&
           detail::pond_has_single_shore(water_mask, frame_size, feet, Point{fish.cx, fish.cy}, s);
}

std::optional<BankPosition> compute_inner_bank_position(const FishShadow& fish,
                                                        const ImageView& water_mask,
                                                        Size frame_size,
                                                        int inward_sign,
                                                        double vx_720,
                                                        double vy_720,
                                                        double scale) {
    const auto lane = build_bank_lane(water_mask, inward_sign);
    if (!lane) return std::nullopt;
    const auto idx_opt = bank_index_for_fish(fish, water_mask, frame_size, *lane, vx_720, vy_720, scale);
    if (!idx_opt) return std::nullopt;

    const std::size_t idx = *idx_opt;
    const std::size_t start = lane->start_idx;
    const Point origin = lane->origin_720;
    const Point target_pt = lane->pts_720[idx];
    const double inv_s = 1.0 / std::max(0.25, scale);
    const double fx = static_cast<double>(fish.cx) * inv_s;
    const double fy = static_cast<double>(fish.cy) * inv_s;

    if (idx < start && std::abs(fy - origin.y) <= 60.0 && std::abs(fx - origin.x) >= 145.0 &&
        std::hypot(static_cast<double>(origin.x - lane->pts_720[start].x),
                   static_cast<double>(origin.y - lane->pts_720[start].y)) < 85.0 &&
        inner_bank_cast_in_range(fish, water_mask, frame_size, scale)) {
        BankPosition stay;
        stay.path_720 = {origin, lane->pts_720[start]};
        return stay;
    }

    std::vector<Point> path;
    path.push_back(origin);
    if (idx >= start) {
        for (std::size_t i = start; i <= idx; ++i) path.push_back(lane->pts_720[i]);
    } else {
        for (std::size_t i = start + 1; i-- > idx;) path.push_back(lane->pts_720[i]);
    }

    const std::size_t step_diff = (idx >= start) ? (idx - start) : (start - idx);
    if (step_diff <= 7 && inner_bank_cast_in_range(fish, water_mask, frame_size, scale)) {
        const double d_orig_pt = std::hypot(static_cast<double>(origin.x - target_pt.x),
                                            static_cast<double>(origin.y - target_pt.y));
        const double d_orig_fish = std::hypot(origin.x - fx, origin.y - fy);
        const double d_pt_fish = std::hypot(target_pt.x - fx, target_pt.y - fy);
        if ((step_diff <= 3 && d_orig_pt < 85.0) || (d_orig_fish - d_pt_fish < 10.0)) {
            BankPosition stay;
            stay.path_720 = std::move(path);
            return stay;
        }
    }
    return compute_safe_stride(path, lane->ground_small, &fish, scale);
}

std::optional<BankPosition> plan_inner_bank_scan_behind(const ImageView& water_mask,
                                                        int inward_sign) {
    const auto lane = build_bank_lane(water_mask, inward_sign);
    if (!lane) return std::nullopt;
    std::vector<Point> arc;
    for (std::size_t i = lane->start_idx + 1; i-- > 0 && arc.size() < 13;) {
        arc.push_back(lane->pts_720[i]);
    }
    if (arc.size() < 6) return std::nullopt;
    if (std::hypot(static_cast<double>(arc[0].x - lane->origin_720.x),
                   static_cast<double>(arc[0].y - lane->origin_720.y)) > 100.0) {
        return std::nullopt;
    }

    std::vector<Point> shifted;
    shifted.reserve(arc.size());
    shifted.push_back(lane->origin_720);
    for (std::size_t i = 1; i < arc.size(); ++i) {
        shifted.push_back(Point{
            lane->origin_720.x + arc[i].x - arc[0].x,
            lane->origin_720.y + arc[i].y - arc[0].y,
        });
    }
    BankPosition step = compute_safe_stride(shifted, lane->ground_small, nullptr, 1.0);
    if (step.length_720() < 60.0) {
        std::vector<Point> direct;
        direct.reserve(arc.size() + 1);
        direct.push_back(lane->origin_720);
        direct.insert(direct.end(), arc.begin(), arc.end());
        step = compute_safe_stride(direct, lane->ground_small, nullptr, 1.0);
    }
    if (step.length_720() < 60.0) return std::nullopt;
    return step;
}

std::optional<FishShadow> match_fish_on_inner_bank(const std::vector<FishShadow>& previous,
                                                   const std::vector<FishShadow>& visible,
                                                   int direction,
                                                   double scale) {
    const double inv_s = 1.0 / std::max(0.25, scale);
    for (const auto& old_f : previous) {
        const FishShadow* best = nullptr;
        double best_dist = std::numeric_limits<double>::infinity();
        const double old_x = static_cast<double>(old_f.cx) * inv_s;
        const double old_y = static_cast<double>(old_f.cy) * inv_s;
        for (const auto& cur_f : visible) {
            if (cur_f.is_gold != old_f.is_gold) continue;
            const double cur_x = static_cast<double>(cur_f.cx) * inv_s;
            const double cur_y = static_cast<double>(cur_f.cy) * inv_s;
            if ((old_x - 640.0) * (cur_x - 640.0) < 0.0) continue;
            const double dx = cur_x - old_x;
            const double dy = cur_y - old_y;
            const double dist = std::hypot(dx, dy);
            const bool motion_ok =
                (direction != 0 && -35.0 <= static_cast<double>(direction) * dy &&
                 static_cast<double>(direction) * dy <= 255.0 && std::abs(dx) <= 180.0 &&
                 std::min(old_f.peak_contrast, cur_f.peak_contrast) >= 35.0 &&
                 old_f.area_px_720 > 0 &&
                 static_cast<double>(cur_f.area_px_720) >= 0.28 * old_f.area_px_720 &&
                 static_cast<double>(cur_f.area_px_720) <= 3.5 * old_f.area_px_720);
            if (dist > 95.0 && !motion_ok) continue;
            if (dist < best_dist) {
                best_dist = dist;
                best = &cur_f;
            }
        }
        if (best != nullptr) return *best;
    }
    return std::nullopt;
}

std::optional<FishShadow> select_paired_inner_bank_fish(const std::vector<FishShadow>& hits,
                                                        const FishShadow& current,
                                                        const FishShadow& partner) {
    std::vector<FishShadow> pair;
    for (const auto& f : hits) {
        if (f.is_gold == current.is_gold && f.from_onnx == current.from_onnx) {
            pair.push_back(f);
        }
    }
    if (pair.size() == 1) {
        const auto& fish = pair[0];
        const double gap = std::hypot(static_cast<double>(fish.cx - partner.cx),
                                      static_cast<double>(fish.cy - partner.cy));
        const double span = std::hypot(static_cast<double>(current.cx - partner.cx),
                                       static_cast<double>(current.cy - partner.cy));
        const double dist_cur = std::hypot(static_cast<double>(fish.cx - current.cx),
                                           static_cast<double>(fish.cy - current.cy));
        if (gap < 0.75 * span && gap + 35.0 < dist_cur) {
            return std::nullopt;  // 仅剩邻居鱼影，避免误切
        }
        return fish;
    }
    if (pair.size() != 2) return std::nullopt;

    FishShadow chosen = pair[0];
    FishShadow neighbour = pair[1];
    const double dx = static_cast<double>(current.cx - partner.cx);
    const double dy = static_cast<double>(current.cy - partner.cy);
    if (static_cast<double>(chosen.cx - neighbour.cx) * dx +
            static_cast<double>(chosen.cy - neighbour.cy) * dy <
        0.0) {
        std::swap(chosen, neighbour);
    }
    const double residual = std::hypot(static_cast<double>(chosen.cx - neighbour.cx) - dx,
                                       static_cast<double>(chosen.cy - neighbour.cy) - dy);
    const double span = std::hypot(dx, dy);
    if (span < 50.0 || residual > 0.6 * span) {
        return std::nullopt;
    }
    return chosen;
}

}  // namespace petit
