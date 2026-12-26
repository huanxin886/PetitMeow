#include "petit/coastal_contour.hpp"
#include "petit/common/math/angle.hpp"
#include "water_internal.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <queue>
#include <unordered_set>
#include <utility>
#include <vector>

namespace petit {

namespace {

constexpr double kPi = common::kPi;
constexpr double kDegToRad = kPi / 180.0;
constexpr double kRadToDeg = 180.0 / kPi;
constexpr float kEdtInf = 1e20f;

// Felzenszwalb & Huttenlocher (2012) 1D 抛物线下包络精确平方距离变换（O(n)）。
void edt_1d_squared(const float* f, float* d, int n, int* v, float* z) {
    int k = -1;
    for (int q = 0; q < n; ++q) {
        if (f[q] >= kEdtInf * 0.5f) {
            continue;
        }
        if (k < 0) {
            k = 0;
            v[0] = q;
            z[0] = -kEdtInf;
            z[1] = kEdtInf;
            continue;
        }
        while (true) {
            const int r = v[k];
            const float fq = f[q] + static_cast<float>(q) * static_cast<float>(q);
            const float fr = f[r] + static_cast<float>(r) * static_cast<float>(r);
            const float s = (fq - fr) / static_cast<float>(2 * (q - r));
            if (s <= z[k]) {
                --k;
                if (k < 0) {
                    k = 0;
                    v[0] = q;
                    z[0] = -kEdtInf;
                    z[1] = kEdtInf;
                    break;
                }
            } else {
                ++k;
                v[k] = q;
                z[k] = s;
                z[k + 1] = kEdtInf;
                break;
            }
        }
    }
    if (k < 0) {
        for (int q = 0; q < n; ++q) {
            d[q] = kEdtInf;
        }
        return;
    }
    int idx = 0;
    for (int q = 0; q < n; ++q) {
        while (z[idx + 1] < static_cast<float>(q)) {
            ++idx;
        }
        const float diff = static_cast<float>(q - v[idx]);
        d[q] = diff * diff + f[v[idx]];
    }
}

struct ContourPoint {
    float x = 0.0f;
    float y = 0.0f;
};

struct ContourChain {
    std::vector<ContourPoint> pts;
    bool is_closed = false;
};

// 8-连通域提取并优先保留接触图像边界的海洋连通域，自动剔除内陆水洼/蓝礁假海面。
Image filter_ocean_border_components(const ImageView& oc_s, int min_area_px) {
    const int sw = oc_s.width();
    const int sh = oc_s.height();
    if (sw <= 0 || sh <= 0) {
        return {};
    }
    std::vector<std::int32_t> labels;
    const auto comps = common::find_connected_components(
        common::GrayView{oc_s.data(), sw, sh, oc_s.stride()},
        common::Connectivity::Eight,
        &labels);
    if (comps.empty() || labels.size() != static_cast<std::size_t>(sw) * static_cast<std::size_t>(sh)) {
        return {};
    }

    std::vector<std::uint8_t> keep_border(comps.size() + 1u, 0u);
    std::vector<std::uint8_t> keep_fallback(comps.size() + 1u, 0u);
    int border_cnt = 0;
    int fallback_cnt = 0;
    for (std::size_t i = 0; i < comps.size(); ++i) {
        const auto& c = comps[i];
        if (c.area < min_area_px) {
            continue;
        }
        keep_fallback[i + 1u] = 1u;
        fallback_cnt += c.area;
        const bool touches_border =
            (c.x <= 1) || (c.y <= 1) || (c.x + c.w >= sw - 1) || (c.y + c.h >= sh - 1);
        if (touches_border) {
            keep_border[i + 1u] = 1u;
            border_cnt += c.area;
        }
    }

    const std::vector<std::uint8_t>* active = nullptr;
    if (border_cnt >= min_area_px) {
        active = &keep_border;
    } else if (fallback_cnt >= min_area_px) {
        active = &keep_fallback;
    } else {
        return {};
    }

    Image out(sw, sh, 1, 0);
    for (int y = 0; y < sh; ++y) {
        std::uint8_t* dst = out.row(y);
        const std::size_t row_base = static_cast<std::size_t>(y) * static_cast<std::size_t>(sw);
        for (int x = 0; x < sw; ++x) {
            const std::int32_t lb = labels[row_base + static_cast<std::size_t>(x)];
            if (lb > 0 && (*active)[static_cast<std::size_t>(lb)] != 0u) {
                dst[x] = 255u;
            }
        }
    }
    return out;
}

// 有向格缝轮廓追踪（替代 OpenCV findContours RETR_LIST + CHAIN_APPROX_NONE）：
// 在对偶格点 (vx, vy) ∈ [0..sw]x[0..sh] 上构建前景安全区与背景的 4-邻接有向边界环，
// 同时覆盖外边界与内部孔洞，且每条格缝至多访问一次，保证 O(W*H) 且永不死循环。
std::vector<ContourChain> extract_shore_chains(const std::vector<float>& dist,
                                               int sw,
                                               int sh,
                                               float d_thr) {
    const int vw = sw + 1;
    const int vh = sh + 1;
    std::vector<std::uint8_t> out_edges(static_cast<std::size_t>(vw * vh), 0);

    auto is_safe = [&](int x, int y) -> bool {
        if (x < 0 || x >= sw || y < 0 || y >= sh) {
            return false;
        }
        return dist[static_cast<std::size_t>(y * sw + x)] >= d_thr + 0.5f;
    };

    // 方向编码：0=Right(+1,0), 1=Down(0,+1), 2=Left(-1,0), 3=Up(0,-1)，保证前景位于有向边右侧。
    for (int y = 0; y < sh; ++y) {
        for (int x = 0; x < sw; ++x) {
            if (!is_safe(x, y)) {
                continue;
            }
            if (!is_safe(x, y - 1)) {
                out_edges[static_cast<std::size_t>(y * vw + x)] |= 1u << 0;
            }
            if (!is_safe(x + 1, y)) {
                out_edges[static_cast<std::size_t>(y * vw + (x + 1))] |= 1u << 1;
            }
            if (!is_safe(x, y + 1)) {
                out_edges[static_cast<std::size_t>((y + 1) * vw + (x + 1))] |= 1u << 2;
            }
            if (!is_safe(x - 1, y)) {
                out_edges[static_cast<std::size_t>((y + 1) * vw + x)] |= 1u << 3;
            }
        }
    }

    constexpr int kStepX[4] = {1, 0, -1, 0};
    constexpr int kStepY[4] = {0, 1, 0, -1};
    constexpr float kMargin = 3.0f;

    std::vector<ContourChain> chains;
    std::vector<ContourPoint> loop;

    for (int sy = 0; sy < vh; ++sy) {
        for (int sx = 0; sx < vw; ++sx) {
            const std::size_t sidx = static_cast<std::size_t>(sy * vw + sx);
            while (out_edges[sidx] != 0) {
                int start_dir = 0;
                while (start_dir < 4 && (out_edges[sidx] & static_cast<std::uint8_t>(1u << start_dir)) == 0) {
                    ++start_dir;
                }
                if (start_dir >= 4) {
                    break;
                }

                loop.clear();
                int vx = sx;
                int vy = sy;
                int dir = start_dir;
                while (true) {
                    const std::size_t vidx = static_cast<std::size_t>(vy * vw + vx);
                    const std::uint8_t bit = static_cast<std::uint8_t>(1u << dir);
                    if ((out_edges[vidx] & bit) == 0) {
                        break;
                    }
                    out_edges[vidx] = static_cast<std::uint8_t>(out_edges[vidx] & ~bit);
                    const float px = std::clamp(static_cast<float>(vx) - 0.5f, 0.0f, static_cast<float>(sw - 1));
                    const float py = std::clamp(static_cast<float>(vy) - 0.5f, 0.0f, static_cast<float>(sh - 1));
                    loop.push_back({px, py});

                    vx += kStepX[dir];
                    vy += kStepY[dir];
                    if (vx == sx && vy == sy) {
                        break;
                    }
                    const std::size_t nidx = static_cast<std::size_t>(vy * vw + vx);
                    const std::uint8_t avail = out_edges[nidx];
                    if (avail == 0) {
                        break;
                    }
                    // 优先右转再直行再左转，在 2x2 鞍点处保持 4-连通前景闭合不交叉。
                    const int prefs[3] = {(dir + 1) & 3, dir, (dir + 3) & 3};
                    int next_dir = -1;
                    for (int cand : prefs) {
                        if ((avail & static_cast<std::uint8_t>(1u << cand)) != 0) {
                            next_dir = cand;
                            break;
                        }
                    }
                    if (next_dir < 0) {
                        break;
                    }
                    dir = next_dir;
                }

                const int n = static_cast<int>(loop.size());
                if (n < 12) {
                    continue;
                }

                std::vector<std::uint8_t> is_shore(static_cast<std::size_t>(n), 0);
                int shore_cnt = 0;
                int first_off = -1;
                for (int i = 0; i < n; ++i) {
                    const bool ok = (loop[static_cast<std::size_t>(i)].x >= kMargin) &&
                                    (loop[static_cast<std::size_t>(i)].x <= static_cast<float>(sw - 1) - kMargin) &&
                                    (loop[static_cast<std::size_t>(i)].y >= kMargin) &&
                                    (loop[static_cast<std::size_t>(i)].y <= static_cast<float>(sh - 1) - kMargin);
                    if (ok) {
                        is_shore[static_cast<std::size_t>(i)] = 1;
                        ++shore_cnt;
                    } else if (first_off < 0) {
                        first_off = i;
                    }
                }
                if (shore_cnt == 0) {
                    continue;
                }
                if (shore_cnt == n) {
                    chains.push_back({loop, true});
                    continue;
                }

                // 从首个屏幕边缘截断点旋开闭合环，按连续岸线段切分为独立开链。
                int i = 0;
                while (i < n) {
                    const int ri = (first_off + i) % n;
                    if (is_shore[static_cast<std::size_t>(ri)] == 0) {
                        ++i;
                        continue;
                    }
                    std::vector<ContourPoint> seg;
                    while (i < n) {
                        const int rj = (first_off + i) % n;
                        if (is_shore[static_cast<std::size_t>(rj)] == 0) {
                            break;
                        }
                        seg.push_back(loop[static_cast<std::size_t>(rj)]);
                        ++i;
                    }
                    if (seg.size() >= 10u) {
                        chains.push_back({std::move(seg), false});
                    }
                }
            }
        }
    }
    return chains;
}

double score_turn_candidate(double ocean_ratio,
                            double ahead_water_ratio,
                            bool has_ahead_coast,
                            std::optional<double> steer_err_x) {
    // 归一化到 1280x720 像素口径（与转向候选评分同尺度）。
    const double oc_px = std::max(0.0, ocean_ratio) * (1280.0 * 720.0);
    const double base = std::min(oc_px, 180000.0);
    const double ahead_bonus = has_ahead_coast ? 60000.0 : 0.0;
    const double err_pen = steer_err_x.has_value() ? (std::abs(*steer_err_x) * 60.0) : 20000.0;
    const double aw = std::max(0.0, ahead_water_ratio);
    const double ahead_pen = 60000.0 * std::min(1.0, aw) + 80000.0 * std::max(0.0, aw - 0.28);
    return base + ahead_bonus - err_pen - ahead_pen;
}

double sample_dist_bilinear(const std::vector<float>& dist, int sw, int sh, double x, double y) {
    const double cx = std::clamp(x, 0.0, static_cast<double>(sw - 1));
    const double cy = std::clamp(y, 0.0, static_cast<double>(sh - 1));
    const int x0 = static_cast<int>(std::floor(cx));
    const int y0 = static_cast<int>(std::floor(cy));
    const int x1 = std::min(sw - 1, x0 + 1);
    const int y1 = std::min(sh - 1, y0 + 1);
    const double fx = cx - static_cast<double>(x0);
    const double fy = cy - static_cast<double>(y0);
    const double d00 = static_cast<double>(dist[static_cast<std::size_t>(y0 * sw + x0)]);
    const double d10 = static_cast<double>(dist[static_cast<std::size_t>(y0 * sw + x1)]);
    const double d01 = static_cast<double>(dist[static_cast<std::size_t>(y1 * sw + x0)]);
    const double d11 = static_cast<double>(dist[static_cast<std::size_t>(y1 * sw + x1)]);
    const double top = d00 * (1.0 - fx) + d10 * fx;
    const double bot = d01 * (1.0 - fx) + d11 * fx;
    return top * (1.0 - fy) + bot * fy;
}

// 补全被移动端左上 HUD 矩形 (x < 335, y < 245 @720p) 截断的木码头坡道掩膜：
// 仅当左上 HUD 内部完全为空且木码头实心主体紧贴其右/下边界时，按贴边包络保守还原被遮挡区域，
// 消除海在右侧时内陆木坡道被左上 HUD 吃掉导致的触发偏晚、侧隙高估与 2D 轮廓穿桥缺口。
Image complete_hud_occluded_pier_mask(const ImageView& pier_mask) {
    if (pier_mask.empty() || pier_mask.channels() != 1) {
        return {};
    }
    const int w = pier_mask.width();
    const int h = pier_mask.height();
    if (w < 64 || h < 48) {
        return {};
    }
    const double sx = static_cast<double>(w) / 1280.0;
    const double sy = static_cast<double>(h) / 720.0;
    const int top_y = std::clamp(static_cast<int>(std::lround(90.0 * sy)), 0, h - 1);
    const int tl_x = std::clamp(static_cast<int>(std::lround(335.0 * sx)), 1, w - 1);
    const int tl_y = std::clamp(static_cast<int>(std::lround(245.0 * sy)), top_y + 1, h - 1);

    // 若左上 HUD 内部已有任意非零码头像素，说明输入未经移动端 HUD 挖空，原样保持零改动。
    if (count_nonzero(pier_mask, Rect{0, top_y, tl_x, tl_y - top_y}) > 0) {
        return {};
    }
    const int raw_total = count_nonzero(pier_mask);
    if (raw_total <= 0) {
        return {};
    }
    const double area_scale = (1280.0 * 720.0) / static_cast<double>(w * h);
    const int raw_total_720 = static_cast<int>(std::lround(static_cast<double>(raw_total) * area_scale));

    int right_hits = 0;
    int ry_min = tl_y;
    int ry_max = -1;
    const int rx_end = std::min(w, tl_x + 3);
    for (int y = top_y; y < tl_y; ++y) {
        const std::uint8_t* row = pier_mask.row(y);
        bool hit = false;
        for (int x = tl_x; x < rx_end; ++x) {
            if (row[x] != 0) {
                hit = true;
                break;
            }
        }
        if (hit) {
            ++right_hits;
            ry_min = std::min(ry_min, y);
            ry_max = std::max(ry_max, y);
        }
    }

    int bottom_hits = 0;
    int bx_min = tl_x;
    int bx_max = -1;
    const int by_end = std::min(h, tl_y + 3);
    for (int x = 0; x < tl_x; ++x) {
        bool hit = false;
        for (int y = tl_y; y < by_end; ++y) {
            if (pier_mask.row(y)[x] != 0) {
                hit = true;
                break;
            }
        }
        if (hit) {
            ++bottom_hits;
            bx_min = std::min(bx_min, x);
            bx_max = std::max(bx_max, x);
        }
    }

    const int min_corner_r = std::max(4, h / 36);
    const int min_corner_b = std::max(4, w / 40);
    // R16-A：放宽右沿单边截断门槛至 >=5 行 (20px @720p) 并补充下沿单边截断分支，
    // 且强制 raw_total_720 >= 4000 防零星噪点误补，消除木码头刚探出左上 HUD 右/下沿时漏补导致的延迟触发。
    const int min_edge_only = std::max(5, h / 36);
    const int min_bottom_only = std::max(10, w / 26);

    int fill_x0 = 0;
    int fill_x1 = 0;
    int fill_y0 = 0;
    int fill_y1 = 0;
    if (right_hits >= min_corner_r && bottom_hits >= min_corner_b) {
        // 码头斜坡同时跨越左上 HUD 的右边界与下边界：按真实贴边区间还原被遮挡坡道包络。
        fill_x0 = (bx_min <= 2) ? 0 : bx_min;
        fill_x1 = tl_x;
        fill_y0 = ry_min;
        fill_y1 = tl_y;
    } else if (right_hits >= min_edge_only && raw_total_720 >= 4000) {
        // 远距接近阶段坡道/甲板刚探出 x=335 右边界截断：向左保守延伸被 HUD 遮挡部分。
        const int ext_w = std::min(tl_x, std::max(right_hits * 3, tl_x / 2));
        fill_x0 = std::max(0, tl_x - ext_w);
        fill_x1 = tl_x;
        fill_y0 = ry_min;
        fill_y1 = std::min(tl_y, ry_max + 1);
    } else if (bottom_hits >= min_bottom_only && raw_total_720 >= 4000) {
        // 码头主体从左上 HUD 下边界 (y=245) 先行探出、尚未越过 x=335 右边界时，向上保守延伸坡道/甲板体。
        const int ext_h = std::min(tl_y - top_y, std::max(bottom_hits / 2, (tl_y - top_y) / 2));
        fill_x0 = (bx_min <= 2) ? 0 : bx_min;
        fill_x1 = std::min(tl_x, bx_max + 1);
        fill_y0 = std::max(top_y, tl_y - ext_h);
        fill_y1 = tl_y;
    } else {
        return {};
    }

    Image completed = Image::from_view(pier_mask);
    for (int y = fill_y0; y < fill_y1; ++y) {
        std::uint8_t* dst = completed.row(y);
        for (int x = fill_x0; x < fill_x1; ++x) {
            dst[x] = 255;
        }
    }
    return completed;
}

// 在 2D 距离场构建前，将完全被海面或木码头包围的移动端 HUD 挖空矩形标回不可通行障碍，
// 防止左上备忘录栏或左下摇杆区在左侧海面内部产生假可通行岛屿与伪等高线链。
void fill_hud_cutouts_in_blocked(Image& blocked_s) {
    const int w = blocked_s.width();
    const int h = blocked_s.height();
    if (w < 64 || h < 48) {
        return;
    }
    const double sx = static_cast<double>(w) / 1280.0;
    const double sy = static_cast<double>(h) / 720.0;
    const int top_y = std::clamp(static_cast<int>(std::lround(90.0 * sy)), 0, h - 1);
    const int tl_x = std::clamp(static_cast<int>(std::lround(335.0 * sx)), 1, w - 1);
    const int tl_y = std::clamp(static_cast<int>(std::lround(245.0 * sy)), top_y + 1, h - 1);
    const int bl_x = std::clamp(static_cast<int>(std::lround(390.0 * sx)), 1, w - 1);
    const int bl_y = std::clamp(static_cast<int>(std::lround(405.0 * sy)), 1, h - 1);
    const int br_x = std::clamp(static_cast<int>(std::lround(960.0 * sx)), 1, w - 1);
    const int br_y = std::clamp(static_cast<int>(std::lround(520.0 * sy)), 1, h - 1);

    auto maybe_fill_rect = [&](int rx0, int ry0, int rx1, int ry1, bool check_left, bool check_right, bool check_top,
                               bool check_bottom) {
        if (rx1 <= rx0 || ry1 <= ry0) {
            return;
        }
        const Rect box{rx0, ry0, rx1 - rx0, ry1 - ry0};
        const int area = box.area();
        if (area <= 0) {
            return;
        }
        const int inside_nz = count_nonzero(blocked_s.view(), box);
        if (inside_nz * 50 > area) {
            return;
        }
        int border_total = 0;
        int border_blocked = 0;
        if (check_right && rx1 < w) {
            const int x_end = std::min(w, rx1 + 2);
            for (int y = ry0; y < ry1; ++y) {
                ++border_total;
                const std::uint8_t* row = blocked_s.row(y);
                for (int x = rx1; x < x_end; ++x) {
                    if (row[x] != 0) {
                        ++border_blocked;
                        break;
                    }
                }
            }
        }
        if (check_left && rx0 > 0) {
            const int x_beg = std::max(0, rx0 - 2);
            for (int y = ry0; y < ry1; ++y) {
                ++border_total;
                const std::uint8_t* row = blocked_s.row(y);
                for (int x = x_beg; x < rx0; ++x) {
                    if (row[x] != 0) {
                        ++border_blocked;
                        break;
                    }
                }
            }
        }
        if (check_bottom && ry1 < h) {
            const int y_end = std::min(h, ry1 + 2);
            for (int x = rx0; x < rx1; ++x) {
                ++border_total;
                for (int y = ry1; y < y_end; ++y) {
                    if (blocked_s.row(y)[x] != 0) {
                        ++border_blocked;
                        break;
                    }
                }
            }
        }
        if (check_top && ry0 > 0) {
            const int y_beg = std::max(0, ry0 - 2);
            for (int x = rx0; x < rx1; ++x) {
                ++border_total;
                for (int y = y_beg; y < ry0; ++y) {
                    if (blocked_s.row(y)[x] != 0) {
                        ++border_blocked;
                        break;
                    }
                }
            }
        }
        if (border_total > 0 && border_blocked * 100 >= border_total * 55) {
            for (int y = ry0; y < ry1; ++y) {
                std::uint8_t* row = blocked_s.row(y);
                for (int x = rx0; x < rx1; ++x) {
                    row[x] = 255;
                }
            }
        }
    };

    maybe_fill_rect(0, top_y, tl_x, tl_y, false, true, false, true);
    maybe_fill_rect(0, bl_y, std::min(w, bl_x + 1), h, false, true, true, false);
    maybe_fill_rect(br_x, br_y, w, h, true, false, true, false);
}

} // namespace

std::vector<float> compute_edt_l2(const ImageView& blocked_mask) {
    if (blocked_mask.empty() || blocked_mask.channels() != 1) {
        return {};
    }
    const int w = blocked_mask.width();
    const int h = blocked_mask.height();
    const int max_dim = std::max(w, h);
    std::vector<float> tmp(static_cast<std::size_t>(w * h), kEdtInf);
    std::vector<float> out(static_cast<std::size_t>(w * h), kEdtInf);

    std::vector<float> col_f(static_cast<std::size_t>(h), kEdtInf);
    std::vector<float> col_d(static_cast<std::size_t>(h), kEdtInf);
    std::vector<int> v(static_cast<std::size_t>(max_dim), 0);
    std::vector<float> z(static_cast<std::size_t>(max_dim + 1), 0.0f);

    // Pass 1：逐列计算 1D 平方距离变换。
    for (int x = 0; x < w; ++x) {
        for (int y = 0; y < h; ++y) {
            col_f[static_cast<std::size_t>(y)] = (blocked_mask.row(y)[x] != 0) ? 0.0f : kEdtInf;
        }
        edt_1d_squared(col_f.data(), col_d.data(), h, v.data(), z.data());
        for (int y = 0; y < h; ++y) {
            tmp[static_cast<std::size_t>(y * w + x)] = col_d[static_cast<std::size_t>(y)];
        }
    }

    // Pass 2：逐行计算 1D 平方距离变换并开方得到精确 L2 欧氏距离。
    std::vector<float> row_d(static_cast<std::size_t>(w), kEdtInf);
    for (int y = 0; y < h; ++y) {
        const float* row_f = tmp.data() + static_cast<std::size_t>(y * w);
        edt_1d_squared(row_f, row_d.data(), w, v.data(), z.data());
        float* dst = out.data() + static_cast<std::size_t>(y * w);
        for (int x = 0; x < w; ++x) {
            const float d2 = row_d[static_cast<std::size_t>(x)];
            dst[x] = (d2 >= kEdtInf * 0.5f) ? kEdtInf : std::sqrt(std::max(0.0f, d2));
        }
    }
    return out;
}

std::optional<Contour2DPlan> plan_coastal_contour_2d(
    const ImageView& ocean_mask,
    OceanSide ocean_side,
    const ImageView& pier_mask,
    double desired_offset_px_720,
    double lookahead_px_720,
    double preview_px_720,
    double player_x_720,
    double player_y_720,
    double pier_extra_pad_px_720,
    bool allow_pier_only) {
    if (ocean_mask.empty() || ocean_mask.channels() != 1 || ocean_side == OceanSide::None) {
        return std::nullopt;
    }

    // 统一在 320x180（1280x720 的 0.25x）工作分辨率运行：已降采样掩膜零额外缩放开销。
    constexpr double kWorkScale = 0.25;
    int sw = 0;
    int sh = 0;
    double scale_x = kWorkScale;
    double scale_y = kWorkScale;
    Image oc_owned;
    ImageView oc_s = ocean_mask;
    if (ocean_mask.width() <= 360 && ocean_mask.height() <= 240) {
        sw = ocean_mask.width();
        sh = ocean_mask.height();
        scale_x = static_cast<double>(sw) / 1280.0;
        scale_y = static_cast<double>(sh) / 720.0;
    } else {
        sw = std::max(32, static_cast<int>(std::lround(static_cast<double>(ocean_mask.width()) * kWorkScale)));
        sh = std::max(24, static_cast<int>(std::lround(static_cast<double>(ocean_mask.height()) * kWorkScale)));
        oc_owned = resize(ocean_mask, sw, sh, InterpMode::Nearest);
        oc_s = oc_owned.view();
        scale_x = static_cast<double>(sw) / 1280.0;
        scale_y = static_cast<double>(sh) / 720.0;
    }
    const double scale = 0.5 * (scale_x + scale_y);
    if (sw < 16 || sh < 16 || scale <= 1e-6) {
        return std::nullopt;
    }

    // 1. 仅保留面积 >= max(20, 4000*scale^2) 且优先接触屏边的海洋连通域，自动屏蔽内陆孤立水洼。
    const int min_oc_s = std::max(20, static_cast<int>(std::lround(4000.0 * scale * scale)));
    Image blocked_s = filter_ocean_border_components(oc_s, min_oc_s);
    const bool has_ocean = !blocked_s.empty();
    if (!has_ocean) {
        if (!allow_pier_only) {
            return std::nullopt;
        }
        blocked_s = Image(sw, sh, PixelFormat::Gray8, 0);
    }

    // 2. 可选合并木码头障碍并按 pier_extra_pad_px_720（#382 默认 52px@720）按分辨率缩放整体均匀外扩，
    //    使等高线自然沿码头内陆侧安全外缘平滑弧线绕过；先还原左上 HUD 截断坡道再回填 HUD 挖空区保持左右对称。
    bool has_pier = false;
    if (!pier_mask.empty() && pier_mask.channels() == 1) {
        Image pr_s = (pier_mask.width() == sw && pier_mask.height() == sh)
                         ? Image::from_view(pier_mask)
                         : resize(pier_mask, sw, sh, InterpMode::Nearest);
        if (Image completed = complete_hud_occluded_pier_mask(pr_s.view()); !completed.empty()) {
            pr_s = std::move(completed);
        }
        const int min_pr_s = std::max(12, static_cast<int>(std::lround(1200.0 * scale * scale)));
        pr_s = filter_components_by_area(pr_s.view(), min_pr_s);
        if (count_nonzero(pr_s.view()) > 0) {
            has_pier = true;
            if (std::isfinite(pier_extra_pad_px_720) && pier_extra_pad_px_720 > 0.0) {
                const int pad_r = std::max(1, static_cast<int>(std::lround(pier_extra_pad_px_720 * scale)));
                const int k_sz = pad_r * 2 + 1;
                pr_s = dilate_binary(pr_s.view(), make_ellipse_kernel(k_sz, k_sz).view());
            }
            blocked_s = water_detail::or_binary(blocked_s.view(), pr_s.view());
        }
    }
    if (!has_ocean && !has_pier) {
        return std::nullopt;
    }
    fill_hud_cutouts_in_blocked(blocked_s);

    // 3. 精确 2D 欧氏距离场与等高线链提取。
    const std::vector<float> dist = compute_edt_l2(blocked_s.view());
    if (dist.empty()) {
        return std::nullopt;
    }

    const double px_s = player_x_720 * scale_x - 0.5;
    const double py_s = player_y_720 * scale_y - 0.5;
    const int p_ix_lo = std::clamp(static_cast<int>(std::floor(px_s)), 0, sw - 1);
    const int p_ix_hi = std::clamp(static_cast<int>(std::ceil(px_s)), 0, sw - 1);
    const double player_ocean_dist_px =
        std::max(0.0, sample_dist_bilinear(dist, sw, sh, px_s, py_s) - 0.5) / scale;

    const float d_target = static_cast<float>(std::max(6.0, desired_offset_px_720 * scale));
    bool used_fallback_offset = false;
    std::vector<ContourChain> chains = extract_shore_chains(dist, sw, sh, d_target);
    if (chains.empty()) {
        used_fallback_offset = true;
        chains = extract_shore_chains(dist, sw, sh, std::max(4.0f, d_target * 0.55f));
    }
    if (chains.empty()) {
        return std::nullopt;
    }

    std::vector<ContourChain> long_chains;
    for (const auto& ch : chains) {
        if (ch.pts.size() >= 16u) {
            long_chains.push_back(ch);
        }
    }
    if (!long_chains.empty()) {
        chains = std::move(long_chains);
    }

    // 4. 沿等高线采样最多 12 个点做法向距离场梯度投票，确保前行方向始终把深海保持在 ocean_side。
    for (auto& ch : chains) {
        const int n = static_cast<int>(ch.pts.size());
        const int step = std::max(2, std::min(6, n / 4));
        const int stride = std::max(1, n / 12);
        double votes = 0.0;
        for (int i = 0; i < n; i += stride) {
            const int i_prev = ch.is_closed ? ((i - step + n) % n) : std::max(0, i - step);
            const int i_next = ch.is_closed ? ((i + step) % n) : std::min(n - 1, i + step);
            const auto& p0 = ch.pts[static_cast<std::size_t>(i_prev)];
            const auto& p1 = ch.pts[static_cast<std::size_t>(i_next)];
            double tx = static_cast<double>(p1.x - p0.x);
            double ty = static_cast<double>(p1.y - p0.y);
            const double norm = std::hypot(tx, ty);
            if (norm < 1e-3) {
                continue;
            }
            tx /= norm;
            ty /= norm;
            // 画面坐标系 (+x 右, +y 下) 下切线右侧法向为 (-ty, tx)。
            const double rx = -ty;
            const double ry = tx;
            const double cx = static_cast<double>(ch.pts[static_cast<std::size_t>(i)].x);
            const double cy = static_cast<double>(ch.pts[static_cast<std::size_t>(i)].y);
            constexpr double kProbe = 3.0;
            const double diff = sample_dist_bilinear(dist, sw, sh, cx - rx * kProbe, cy - ry * kProbe) -
                                sample_dist_bilinear(dist, sw, sh, cx + rx * kProbe, cy + ry * kProbe);
            votes += (ocean_side == OceanSide::Right) ? diff : -diff;
        }
        if (votes < 0.0) {
            std::reverse(ch.pts.begin(), ch.pts.end());
        }
    }

    // 5. 选取距角色最近的等高线轨道及垂足点 i0。
    //    在 L 型/折角海岸线处，对落在角色脚跟后方 (dy > 4.0) 的水平旧段施加温和后滞惩罚 (1.45x)，
    //    使垂足平滑吸附到正前方出弯海岸段，避免被身后横岸拉住产生 ~85° 原地打转。
    std::size_t best_chain_idx = 0;
    int best_i0 = 0;
    double best_score_d2 = std::numeric_limits<double>::infinity();
    double best_d2 = std::numeric_limits<double>::infinity();
    for (std::size_t ci = 0; ci < chains.size(); ++ci) {
        const auto& pts = chains[ci].pts;
        for (int i = 0; i < static_cast<int>(pts.size()); ++i) {
            const double dx = static_cast<double>(pts[static_cast<std::size_t>(i)].x) - px_s;
            const double dy = static_cast<double>(pts[static_cast<std::size_t>(i)].y) - py_s;
            const double true_d2 = dx * dx + dy * dy;
            const double eff_dy = (dy > 4.0) ? (4.0 + (dy - 4.0) * 1.45) : dy;
            const double score_d2 = dx * dx + eff_dy * eff_dy;
            if (score_d2 < best_score_d2) {
                best_score_d2 = score_d2;
                best_d2 = true_d2;
                best_chain_idx = ci;
                best_i0 = i;
            }
        }
    }

    const ContourChain& chosen = chains[best_chain_idx];
    const double dist_to_lane_px = std::sqrt(best_d2) / scale;
    const double eff_look_px =
        std::max(95.0, lookahead_px_720 - 0.35 * std::max(0.0, dist_to_lane_px - 100.0));

    auto march_arc = [&](double arc_px, double& out_x_720, double& out_y_720) -> double {
        const auto& pts = chosen.pts;
        const int n = static_cast<int>(pts.size());
        const double target_s = std::max(8.0, arc_px * scale);
        double acc = 0.0;
        int cur = best_i0;
        int steps = 0;
        while (acc < target_s && steps < n - 1) {
            const int nxt = chosen.is_closed ? ((cur + 1) % n) : (cur + 1);
            if (nxt >= n) {
                break;
            }
            const auto& p_cur = pts[static_cast<std::size_t>(cur)];
            const auto& p_nxt = pts[static_cast<std::size_t>(nxt)];
            acc += std::hypot(static_cast<double>(p_nxt.x - p_cur.x),
                              static_cast<double>(p_nxt.y - p_cur.y));
            cur = nxt;
            ++steps;
        }
        double end_x = static_cast<double>(pts[static_cast<std::size_t>(cur)].x);
        double end_y = static_cast<double>(pts[static_cast<std::size_t>(cur)].y);
        // 若角色逼近开链末端（贴近画面边缘），沿末端切线外推，防止夹角塌缩或反转。
        if (!chosen.is_closed && acc < 7.5 && n >= 4) {
            const int back = std::max(0, cur - std::min(8, n - 1));
            const double tx = static_cast<double>(pts[static_cast<std::size_t>(cur)].x -
                                                  pts[static_cast<std::size_t>(back)].x);
            const double ty = static_cast<double>(pts[static_cast<std::size_t>(cur)].y -
                                                  pts[static_cast<std::size_t>(back)].y);
            const double norm = std::hypot(tx, ty);
            if (norm > 1e-3) {
                const double rem = std::max(0.0, 28.0 - acc);
                end_x += (tx / norm) * rem;
                end_y += (ty / norm) * rem;
            }
        }
        out_x_720 = (end_x + 0.5) / scale_x;
        out_y_720 = (end_y + 0.5) / scale_y;
        return acc / scale;
    };

    // 复用同一精确距离场计算角色脚前走廊（y in [player_y-160, player_y-20]）的最近安全余量宽度（25% 分位，抗单点毛刺）。
    const int corr_y0 = std::clamp(static_cast<int>(std::lround((player_y_720 - 160.0) * scale_y - 0.5)), 0, sh - 1);
    const int corr_y1 = std::clamp(static_cast<int>(std::lround((player_y_720 - 20.0) * scale_y - 0.5)), 0, sh - 1);
    std::vector<double> corr_dists;
    if (corr_y1 >= corr_y0) {
        corr_dists.reserve(static_cast<std::size_t>(corr_y1 - corr_y0 + 1));
        for (int y = corr_y0; y <= corr_y1; ++y) {
            const float d_lo = dist[static_cast<std::size_t>(y * sw + p_ix_lo)];
            const float d_hi = dist[static_cast<std::size_t>(y * sw + p_ix_hi)];
            const float d_px = 0.5f * (d_lo + d_hi);
            corr_dists.push_back((d_px >= kEdtInf * 0.5f) ? 0.0
                                                          : (std::max(0.0, static_cast<double>(d_px) - 0.5) / scale));
        }
    }
    double ahead_walkable_width_px_720 = 0.0;
    if (!corr_dists.empty()) {
        std::sort(corr_dists.begin(), corr_dists.end());
        const std::size_t q25 = corr_dists.size() / 4u;
        ahead_walkable_width_px_720 = corr_dists[q25];
    }

    Contour2DPlan plan{};
    plan.ocean_side = ocean_side;
    plan.dist_to_lane_px = dist_to_lane_px;
    plan.player_ocean_dist_px = player_ocean_dist_px;
    plan.desired_offset_px_720 = desired_offset_px_720;
    plan.signed_offset_err_px_720 = player_ocean_dist_px - desired_offset_px_720;
    plan.ahead_walkable_width_px_720 = ahead_walkable_width_px_720;
    plan.too_close_to_water = (player_ocean_dist_px < 26.0);
    plan.drifted_inland = (player_ocean_dist_px > std::max(95.0, desired_offset_px_720 + 40.0));
    plan.used_fallback_offset = used_fallback_offset;
    plan.nearest_x_720 = (static_cast<double>(chosen.pts[static_cast<std::size_t>(best_i0)].x) + 0.5) / scale_x;
    plan.nearest_y_720 = (static_cast<double>(chosen.pts[static_cast<std::size_t>(best_i0)].y) + 0.5) / scale_y;
    plan.arc_ahead_px = march_arc(eff_look_px, plan.target_x_720, plan.target_y_720);
    (void)march_arc(std::max(eff_look_px, preview_px_720), plan.preview_x_720, plan.preview_y_720);

    plan.bearing_deg = std::atan2(plan.target_x_720 - player_x_720,
                                  player_y_720 - plan.target_y_720) * kRadToDeg;
    plan.preview_bearing_deg = std::atan2(plan.preview_x_720 - player_x_720,
                                          player_y_720 - plan.preview_y_720) * kRadToDeg;
    return plan;
}

Contour2DSteerStep contour_2d_steer_step(OceanSide ocean_side,
                                         double bearing_deg,
                                         double last_bearing_deg) {
    const bool turning_seaward =
        (ocean_side == OceanSide::Left && bearing_deg < -55.0) ||
        (ocean_side == OceanSide::Right && bearing_deg > 55.0);
    if (std::abs(bearing_deg) > 55.0) {
        const int dx = std::clamp(static_cast<int>(std::lround(bearing_deg * 4.5)), -260, 260);
        return {true, turning_seaward, dx};
    }
    if (std::abs(bearing_deg) <= 5.5) {
        return {false, false, 0};
    }
    double gain = 2.6;
    int cap = 155;
    if (last_bearing_deg * bearing_deg < 0.0 && std::abs(last_bearing_deg) < 35.0) {
        gain = 2.0;
        cap = 155;
    } else if (std::abs(bearing_deg) >= 16.0 && last_bearing_deg * bearing_deg > 0.0) {
        gain = 3.6;
        cap = 195;
    }
    const int dx = std::clamp(static_cast<int>(std::lround(bearing_deg * gain)), -cap, cap);
    return {false, false, (std::abs(dx) >= 12) ? dx : 0};
}

Contour2DSteerStep legacy_1d_steer_step(OceanSide ocean_side,
                                        double err_x,
                                        double last_err_x) {
    const double seaward_err = (ocean_side == OceanSide::Left) ? -err_x : err_x;
    const bool turning_seaward = seaward_err > 165.0;
    if (turning_seaward || std::abs(err_x) > 215.0) {
        const int dx = std::clamp(static_cast<int>(std::lround(err_x * 0.50)), -260, 260);
        return {true, turning_seaward, dx};
    }
    if (std::abs(err_x) <= 38.0) {
        return {false, false, 0};
    }
    double gain = 0.28;
    int cap = 145;
    if (last_err_x * err_x < 0.0 && std::abs(last_err_x) < 180.0) {
        gain = 0.20;
        cap = 145;
    } else if (std::abs(err_x) >= 95.0 && last_err_x * err_x > 0.0) {
        gain = 0.42;
        cap = 165;
    }
    const int dx = std::clamp(static_cast<int>(std::lround(err_x * gain)), -cap, cap);
    return {false, false, (std::abs(dx) >= 12) ? dx : 0};
}

double apply_concave_bay_steering(OceanSide ocean_side,
                                  double err_x,
                                  double front_ocean_ratio,
                                  double ahead_corridor_water_ratio,
                                  double inward_bend_px) {
    if (ocean_side == OceanSide::None) {
        return err_x;
    }
    const double inland_sign = (ocean_side == OceanSide::Left) ? 1.0 : -1.0;
    if ((ahead_corridor_water_ratio >= 0.45 && front_ocean_ratio >= 0.58) ||
        (ahead_corridor_water_ratio >= 0.35 && front_ocean_ratio >= 0.58 && inward_bend_px >= 240.0)) {
        if (err_x * inland_sign < 230.0) {
            return inland_sign * std::max(std::abs(err_x), 230.0);
        }
    }
    if (front_ocean_ratio >= 0.68 && err_x * inland_sign < 145.0) {
        // 远海铺满视野顶端但脚前走廊通畅时仅温和偏航 165px（<215px 不中断步行）。
        return inland_sign * std::max(std::abs(err_x), 165.0);
    }
    return err_x;
}

double curved_forward_progress_px(double dx_px, double dy_px, double angle_deg) {
    const double half_rad = angle_deg * 0.5 * kDegToRad;
    return dy_px * std::cos(half_rad) - dx_px * std::sin(half_rad);
}

// ---- SmoothTurnServo ----

SmoothTurnServo::SmoothTurnServo(OceanSide old_ocean_side,
                                 SmoothTurnConfig cfg,
                                 bool close_to_rock)
    : old_side_(old_ocean_side),
      new_side_((old_ocean_side == OceanSide::Left) ? OceanSide::Right : OceanSide::Left),
      turn_sign_((old_ocean_side == OceanSide::Left) ? -1 : 1),
      cfg_(cfg),
      stage_(close_to_rock ? SmoothTurnAction::Backoff : SmoothTurnAction::Yaw) {}

void SmoothTurnServo::revert_unapplied_yaw(int failed_dx) noexcept {
    if (failed_dx == 0) {
        return;
    }
    net_yaw_dx_ -= failed_dx;
    total_abs_dx_ = std::max(0, total_abs_dx_ - std::abs(failed_dx));
    if (stage_ == SmoothTurnAction::Yaw && (failed_dx * turn_sign_) < 0 && reverse_adjusts_ > 0) {
        --reverse_adjusts_;
    }
}

SmoothTurnStep SmoothTurnServo::enter_rollback() {
    if (has_best_target_ && best_target_side_ != old_side_ && best_target_side_ != OceanSide::None) {
        rollback_goal_yaw_ = best_target_yaw_;
        rollback_goal_side_ = best_target_side_;
        stage_ = SmoothTurnAction::Rollback;
        return step_rollback();
    }
    stage_ = SmoothTurnAction::Fallback;
    locked_side_ = OceanSide::None;
    return {SmoothTurnAction::Fallback, 0, 0.0, OceanSide::None, net_yaw_dx_};
}

SmoothTurnStep SmoothTurnServo::step_rollback() {
    const int delta = rollback_goal_yaw_ - net_yaw_dx_;
    if (delta == 0) {
        stage_ = SmoothTurnAction::Locked;
        locked_side_ = rollback_goal_side_;
        return {SmoothTurnAction::Locked, 0, 0.0, locked_side_, net_yaw_dx_};
    }
    const int max_step = std::max(1, cfg_.rollback_max_step_dx);
    const int mag = std::min(std::abs(delta), max_step);
    const int dx = (delta > 0) ? mag : -mag;
    net_yaw_dx_ += dx;
    total_abs_dx_ += mag;
    return {SmoothTurnAction::Rollback, dx, 0.0, rollback_goal_side_, net_yaw_dx_};
}

std::optional<int> SmoothTurnServo::compute_s_curve_dx(OceanSide obs_side,
                                                       bool has_ahead_coast,
                                                       std::optional<double> steer_err_x) {
    const int prog = std::max(0, net_yaw_dx_ * turn_sign_);
    const bool in_converge = (prog >= cfg_.converge_start_dx) || (reverse_adjusts_ > 0);
    if (in_converge && (obs_side == new_side_ || has_ahead_coast) && steer_err_x.has_value()) {
        const double err = *steer_err_x;
        if (err * static_cast<double>(turn_sign_) < 0.0) {
            if (reverse_adjusts_ >= cfg_.max_reverse_adjusts) {
                return std::nullopt;
            }
            ++reverse_adjusts_;
            int mag = static_cast<int>(std::lround(std::abs(err) * cfg_.fine_kp));
            mag = std::clamp(mag, cfg_.reverse_min_dx, cfg_.reverse_max_dx);
            return -turn_sign_ * mag;
        }
        int mag = static_cast<int>(std::lround(std::abs(err) * cfg_.fine_kp));
        mag = std::clamp(mag, cfg_.fine_min_dx, cfg_.fine_max_dx);
        const int rem = cfg_.max_total_dx - prog;
        if (rem > 0) {
            mag = std::min(mag, std::max(1, rem));
        }
        return turn_sign_ * mag;
    }

    int mag = cfg_.late_search_dx;
    if (prog < cfg_.ramp_end_dx) {
        const double ratio = static_cast<double>(prog) / static_cast<double>(std::max(1, cfg_.ramp_end_dx));
        mag = static_cast<int>(std::lround(cfg_.ramp_min_dx + (cfg_.ramp_max_dx - cfg_.ramp_min_dx) * ratio));
    } else if (prog < cfg_.cruise_end_dx) {
        mag = cfg_.cruise_dx;
    }
    const int rem = cfg_.max_total_dx - prog;
    if (rem > 0) {
        mag = std::min(mag, rem);
    }
    return turn_sign_ * std::max(1, mag);
}

SmoothTurnStep SmoothTurnServo::step(double now_s,
                                     OceanSide obs_side,
                                     double ocean_ratio,
                                     bool has_ahead_coast,
                                     std::optional<double> steer_err_x,
                                     double ahead_water_ratio) {
    if (stage_ == SmoothTurnAction::Locked) {
        return {SmoothTurnAction::Locked, 0, 0.0, locked_side_, net_yaw_dx_};
    }
    if (stage_ == SmoothTurnAction::Fallback) {
        return {SmoothTurnAction::Fallback, 0, 0.0, OceanSide::None, net_yaw_dx_};
    }
    if (stage_ == SmoothTurnAction::Backoff) {
        stage_ = SmoothTurnAction::Yaw;
        return {SmoothTurnAction::Backoff, 0, cfg_.backoff_s, new_side_, 0};
    }
    if (stage_ == SmoothTurnAction::Rollback) {
        return step_rollback();
    }

    if (!start_s_.has_value()) {
        start_s_ = now_s;
    }
    const double elapsed = now_s - *start_s_;
    const int prog = net_yaw_dx_ * turn_sign_;
    max_progress_dx_ = std::max(max_progress_dx_, prog);

    if (prog >= cfg_.min_turn_dx || (max_progress_dx_ >= cfg_.min_turn_dx && reverse_adjusts_ > 0)) {
        if (ocean_ratio >= cfg_.min_ocean_ratio && obs_side == new_side_) {
            // 对明显越过 180° 的过转候选按最大偏航预算比例施加惩罚（兼容桌面 2000px 与移动端多指 874px 标定），
            // 使回拉优先锁定接近 180° 的对岸线而非 210°+ 内陆雪/草过冲朝向。
            const int soft_overshoot_dx = std::min(cfg_.max_total_dx, (cfg_.max_total_dx * 88) / 100);
            const double overshoot_pen =
                (prog > soft_overshoot_dx) ? (static_cast<double>(prog - soft_overshoot_dx) * 180.0) : 0.0;
            const double sc = score_turn_candidate(ocean_ratio, ahead_water_ratio, has_ahead_coast, steer_err_x) -
                              overshoot_pen;
            if (!has_best_target_ || sc > best_target_score_) {
                has_best_target_ = true;
                best_target_score_ = sc;
                best_target_yaw_ = net_yaw_dx_;
                best_target_side_ = obs_side;
            }
        }
        const bool basic_ok = (obs_side == new_side_) &&
                              has_ahead_coast &&
                              steer_err_x.has_value() &&
                              (ocean_ratio >= cfg_.min_ocean_ratio) &&
                              (ahead_water_ratio <= cfg_.max_ahead_water);
        if (basic_ok) {
            const double abs_err = std::abs(*steer_err_x);
            if (abs_err <= cfg_.tight_err_px) {
                stage_ = SmoothTurnAction::Locked;
                locked_side_ = new_side_;
                return {SmoothTurnAction::Locked, 0, 0.0, new_side_, net_yaw_dx_};
            }
            if (abs_err <= cfg_.edge_err_px) {
                if (++edge_confirm_streak_ >= std::max(1, cfg_.edge_confirm_frames)) {
                    stage_ = SmoothTurnAction::Locked;
                    locked_side_ = new_side_;
                    return {SmoothTurnAction::Locked, 0, 0.0, new_side_, net_yaw_dx_};
                }
                return {SmoothTurnAction::Yaw, 0, 0.0, new_side_, net_yaw_dx_};
            }
        }
        edge_confirm_streak_ = 0;
    }

    const int max_abs_budget = static_cast<int>(std::lround(static_cast<double>(cfg_.max_total_dx) * 1.35));
    if (prog >= cfg_.max_total_dx || elapsed >= cfg_.max_duration_s || total_abs_dx_ >= max_abs_budget) {
        return enter_rollback();
    }

    const auto cmd = compute_s_curve_dx(obs_side, has_ahead_coast, steer_err_x);
    if (!cmd.has_value()) {
        return enter_rollback();
    }
    net_yaw_dx_ += *cmd;
    total_abs_dx_ += std::abs(*cmd);
    return {SmoothTurnAction::Yaw, *cmd, 0.0, new_side_, net_yaw_dx_};
}

// ---- 360° 抬头扫海与步数回退 ----

double compute_ocean_scan_ratio(const ImageView& bgr_frame,
                                const ImageView& ocean_mask,
                                double exclude_top_frac,
                                bool filter_sky) {
    if (ocean_mask.empty() || ocean_mask.channels() != 1) {
        return 0.0;
    }
    const int ow = ocean_mask.width();
    const int oh = ocean_mask.height();
    const double frac = std::clamp(exclude_top_frac, 0.0, 0.95);
    const int y0 = std::clamp(
        static_cast<int>(std::lround(static_cast<double>(oh) * frac)), 0, oh - 1);
    const int total_px = ow * (oh - y0);
    if (total_px <= 0) {
        return 0.0;
    }

    const bool do_filter_sky = filter_sky && !bgr_frame.empty() && bgr_frame.channels() >= 3;
    if (!do_filter_sky) {
        const int cnt = count_nonzero(ocean_mask, {0, y0, ow, oh - y0});
        return static_cast<double>(cnt) / static_cast<double>(total_px);
    }

    // 按最近邻坐标直接采样源帧底部区域，避免为抬头天空过滤分配整帧临时缓冲。
    const int fw = bgr_frame.width();
    const int fh = bgr_frame.height();
    const int fch = bgr_frame.channels();
    std::vector<int> fx_map(static_cast<std::size_t>(ow), 0);
    for (int x = 0; x < ow; ++x) {
        fx_map[static_cast<std::size_t>(x)] = std::clamp(
            static_cast<int>((static_cast<double>(x) + 0.5) * static_cast<double>(fw) /
                             static_cast<double>(ow)),
            0, fw - 1);
    }

    int valid_ocean_cnt = 0;
    for (int y = y0; y < oh; ++y) {
        const std::uint8_t* mr = ocean_mask.row(y);
        const int fy = std::clamp(
            static_cast<int>((static_cast<double>(y) + 0.5) * static_cast<double>(fh) /
                             static_cast<double>(oh)),
            0, fh - 1);
        const std::uint8_t* fr = bgr_frame.row(fy);
        for (int x = 0; x < ow; ++x) {
            if (mr[x] == 0) {
                continue;
            }
            const std::uint8_t* p =
                fr + static_cast<std::size_t>(fx_map[static_cast<std::size_t>(x)]) *
                         static_cast<std::size_t>(fch);
            std::uint8_t h = 0;
            std::uint8_t s = 0;
            std::uint8_t v = 0;
            bgr_to_hsv_pixel(p[0], p[1], p[2], h, s, v);
            const bool sky_like = (h >= 92 && h <= 122 && s <= 115 && v >= 210);
            if (!sky_like) {
                ++valid_ocean_cnt;
            }
        }
    }
    return static_cast<double>(valid_ocean_cnt) / static_cast<double>(total_px);
}

int compute_rewind_scan_steps(int best_step, int total_steps) {
    if (total_steps <= 0) {
        return 0;
    }
    return std::max(0, total_steps - std::clamp(best_step, 1, total_steps));
}

LostCoastStopRetryResult run_lost_coast_stop_retry(
    bool& retry_used,
    const std::function<bool()>& should_abort_fn,
    const std::function<bool(double backoff_s)>& backoff_fn,
    const std::function<OceanSide(bool raised)>& scan_fn,
    double backoff_s) {
    LostCoastStopRetryResult res{};
    if (retry_used || (should_abort_fn && should_abort_fn())) {
        return res;
    }
    retry_used = true;
    res.attempted = true;

    const double safe_backoff = (std::isfinite(backoff_s) && backoff_s > 0.0) ? backoff_s : 0.0;
    if (safe_backoff > 0.0 && backoff_fn) {
        if (!backoff_fn(safe_backoff) || (should_abort_fn && should_abort_fn())) {
            return res;
        }
    }
    for (const bool raised : {false, true}) {
        if (should_abort_fn && should_abort_fn()) {
            return res;
        }
        const OceanSide found = scan_fn ? scan_fn(raised) : OceanSide::None;
        if (should_abort_fn && should_abort_fn()) {
            return res;
        }
        if (found != OceanSide::None) {
            res.recovered = true;
            res.side = found;
            res.used_raised_scan = raised;
            return res;
        }
    }
    return res;
}

// ---- Tier-1 / Tier-2 防死循环内陆轻绕预算决策 ----

InlandNudgeBudget select_inland_nudge_budget(
    bool use_contour_2d,
    int quick_stall_streak,
    double ocean_ratio,
    double walk_time_s,
    double last_inland_nudge_walk_s,
    double ahead_corridor_water_ratio,
    std::optional<double> player_ocean_dist_px_720,
    double cooldown_s) {
    if (quick_stall_streak != 0 || (walk_time_s - last_inland_nudge_walk_s) < cooldown_s) {
        return {0, 0.12};
    }
    if (use_contour_2d) {
        // ocean_ratio 低只说明镜头/biasing 偏内陆，不等于前方真过不去：
        // 浅滩边缘这个值天然就低。给 1 阶轻绕只要 4s，而贸然掉头要 20s+ 并
        // 重新找海，所以门槛放到 0.05。真正的实心死角由下方
        // ahead_corridor + player_ocean_dist 那条兜住。
        if (ocean_ratio < 0.05) {
            return {0, 0.14};
        }
        // 前方走廊无水且角色已远离海面 >= 95px：属实心陆地死角，禁止继续内陆绕行以免死循环。
        if (ahead_corridor_water_ratio < 0.15 &&
            player_ocean_dist_px_720.has_value() &&
            *player_ocean_dist_px_720 >= 95.0) {
            return {0, 0.14};
        }
        return {1, 0.14};
    }
    if (ocean_ratio < 0.05) {
        return {0, 0.12};
    }
    return {3, 0.12};
}

namespace detail {

InlandNudgeBudget select_inland_nudge_budget_for_terrain(
    bool use_contour_2d,
    int quick_stall_streak,
    double ocean_ratio,
    double walk_time_s,
    double last_inland_nudge_walk_s,
    double ahead_corridor_water_ratio,
    std::optional<double> player_ocean_dist_px_720,
    bool on_tidal_flat,
    bool boulder_deadend_stall,
    double inland_grass_ratio,
    double cooldown_s) {
    const InlandNudgeBudget base = select_inland_nudge_budget(
        use_contour_2d, quick_stall_streak, ocean_ratio, walk_time_s,
        last_inland_nudge_walk_s, ahead_corridor_water_ratio,
        player_ocean_dist_px_720, cooldown_s);
    if (base.max_stages > 0) {
        return base;
    }
    // 开阔海葵浅滩（非巨石死角、非草坪内陆、首次卡滞且冷却已过）在深水凹湾边缘因海面占比瞬低或离水 >=95px 卡滞时，
    // 放行 1 阶内陆轻绕绕开凹湾，绝不直接 191° 中途折返；真实端点巨石/草坪死角仍保持 max_stages=0 立即掉头。
    const bool cooldown_ok = (walk_time_s - last_inland_nudge_walk_s) >= cooldown_s;
    if (use_contour_2d && cooldown_ok && on_tidal_flat && !boulder_deadend_stall &&
        quick_stall_streak == 0 && inland_grass_ratio < 0.15) {
        return {1, 0.14};
    }
    return base;
}

double compute_deep_bay_inland_carve_rad(OceanSide side,
                                         double eff_bearing_deg,
                                         double ahead_corridor_water_ratio) {
    if (side == OceanSide::None || ahead_corridor_water_ratio < 0.30) {
        return 0.0;
    }
    // 严格 L/R 对称：Left 海在左、向内陆（右）弯折为 bearing>0；Right 海在右、向内陆（左）弯折为 bearing<0。
    const double inland_bearing = (side == OceanSide::Left) ? eff_bearing_deg : (-eff_bearing_deg);
    if (inland_bearing < 35.0) {
        return 0.0;
    }
    const double mag = std::clamp(
        0.36 + (ahead_corridor_water_ratio - 0.30) * 0.80 + (inland_bearing - 35.0) * 0.008,
        0.38, 0.88);
    // 屏幕坐标系正前为 -pi/2：Left 向内陆（右）切为 +mag，Right 向内陆（左）切为 -mag。
    return (side == OceanSide::Left) ? mag : (-mag);
}

} // namespace detail

// ---- 纯 C++20 木码头视觉分割、障碍分析与归岸移交判定 ----

Image segment_wooden_pier(const ImageView& bgr_frame, const ImageView& ocean_mask_small) {
    constexpr int kW = water_detail::kWorkW;
    constexpr int kH = water_detail::kWorkH;
    Image empty_mask(kW, kH, 1, 0);
    if (bgr_frame.empty() || bgr_frame.channels() < 3 ||
        ocean_mask_small.empty() || ocean_mask_small.channels() != 1) {
        return empty_mask;
    }

    Image oc_owned;
    ImageView oc_s = ocean_mask_small;
    if (ocean_mask_small.width() != kW || ocean_mask_small.height() != kH) {
        oc_owned = resize(ocean_mask_small, kW, kH, InterpMode::Nearest);
        oc_s = oc_owned.view();
    }

    // 仅在画面确认存在足够海面（>= 3%）时触发木码头检测，杜绝内陆木屋/木地板误报。
    const int ocean_px = count_nonzero(oc_s);
    if (static_cast<double>(ocean_px) / static_cast<double>(kW * kH) < 0.03) {
        return empty_mask;
    }

    const Image small = water_detail::downsample_work(bgr_frame);
    if (small.empty()) {
        return empty_mask;
    }
    const Image valid = build_hud_valid_mask_small(kW, kH, /*bazaar_layout=*/false);

    const int avatar_cx = kW / 2;
    const int avatar_cy = static_cast<int>(static_cast<double>(kH) * 0.58);
    const int avatar_r = std::max(6, static_cast<int>(static_cast<double>(kW) * 0.045));
    const int avatar_r2 = avatar_r * avatar_r;

    Image raw(kW, kH, 1, 0);
    int valid_land_px = 0;
    for (int y = 0; y < kH; ++y) {
        const std::uint8_t* vr = valid.row(y);
        const std::uint8_t* orow = oc_s.row(y);
        const std::uint8_t* br = small.row(y);
        std::uint8_t* dst = raw.row(y);
        const int dy = y - avatar_cy;
        for (int x = 0; x < kW; ++x) {
            if (vr[x] == 0 || orow[x] != 0) {
                continue;
            }
            ++valid_land_px;
            const int dx = x - avatar_cx;
            if (dx * dx + dy * dy <= avatar_r2) {
                continue;
            }
            const int b = br[x * 3 + 0];
            const int g = br[x * 3 + 1];
            const int r = br[x * 3 + 2];
            if (r <= g || g < b + 3 || (r - b) < 18) {
                continue;
            }
            std::uint8_t h = 0;
            std::uint8_t s = 0;
            std::uint8_t v = 0;
            bgr_to_hsv_pixel(static_cast<std::uint8_t>(b),
                             static_cast<std::uint8_t>(g),
                             static_cast<std::uint8_t>(r), h, s, v);
            // 暖棕/暗夜棕木板颜色门限：兼容夜间极低画质暗木桥（V>=42, R-B>=18），同时严格排除夜沙滩(B>R)、浅白干沙滩与深蓝灰礁石(B>R)。
            const bool day_wood = (h >= 8 && h <= 25 && s >= 62 && s <= 205 && v >= 65 && v <= 205 && (r - b) >= 30);
            const bool night_dark_wood = (h >= 6 && h <= 28 && s >= 45 && s <= 215 && v >= 42 && v <= 125 && (r - b) >= 18);
            if (day_wood || night_dark_wood) {
                dst[x] = 255;
            }
        }
    }
    if (valid_land_px <= 0 || count_nonzero(raw.view()) == 0) {
        return empty_mask;
    }

    Image clean = morph_open_binary(raw.view(), 3);
    clean = morph_close_binary(clean.view(), 5);
    for (int y = 0; y < kH; ++y) {
        const std::uint8_t* vr = valid.row(y);
        const std::uint8_t* orow = oc_s.row(y);
        std::uint8_t* cr = clean.row(y);
        const int dy = y - avatar_cy;
        for (int x = 0; x < kW; ++x) {
            const int dx = x - avatar_cx;
            if (vr[x] == 0 || orow[x] != 0 || (dx * dx + dy * dy <= avatar_r2)) {
                cr[x] = 0;
            }
        }
    }

    const std::vector<float> dist_to_ocean = compute_edt_l2(oc_s);
    if (dist_to_ocean.size() != static_cast<std::size_t>(kW * kH)) {
        return empty_mask;
    }

    const double max_land_wood_px = 0.45 * static_cast<double>(valid_land_px);
    const int full_beach_w = static_cast<int>(static_cast<double>(kW) * 0.80);
    const int full_beach_h = static_cast<int>(static_cast<double>(kH) * 0.65);

    Image out = water_detail::filter_components_custom(
        clean.view(), [&](const ComponentStat& st, const std::vector<int>& pts) {
            const int area_720 =
                static_cast<int>(std::lround(static_cast<double>(st.area) * water_detail::kAreaTo720));
            if (area_720 < 3500) {
                return false;
            }
            // 排除夕阳暖光染红整片沙滩的巨型连通块。
            if (static_cast<double>(st.area) > max_land_wood_px) {
                return false;
            }
            if (st.w >= full_beach_w && st.h >= full_beach_h) {
                return false;
            }
            // 真正探入或紧贴海面的码头木结构必须在工作分辨率 <= 6px 内邻接海面。
            for (int idx : pts) {
                if (dist_to_ocean[static_cast<std::size_t>(idx)] <= 6.0f) {
                    return true;
                }
            }
            return false;
        });

    if (static_cast<double>(count_nonzero(out.view())) > max_land_wood_px) {
        return empty_mask;
    }
    return out;
}

PierObstacleState analyze_pier_obstacle(const ImageView& pier_mask, int ahead_min_px_720) {
    PierObstacleState st{};
    if (pier_mask.empty() || pier_mask.channels() != 1) {
        return st;
    }
    Image completed_owned = complete_hud_occluded_pier_mask(pier_mask);
    const ImageView eff_mask = completed_owned.empty() ? pier_mask : completed_owned.view();

    const int w = eff_mask.width();
    const int h = eff_mask.height();
    const double area_scale = (1280.0 * 720.0) / static_cast<double>(w * h);
    const double sx_720 = 1280.0 / static_cast<double>(w);
    const double sy_720 = 720.0 / static_cast<double>(h);

    const int raw_total = count_nonzero(eff_mask);
    st.total_px = static_cast<int>(std::lround(static_cast<double>(raw_total) * area_scale));
    if (raw_total <= 0 || st.total_px < 4000) {
        st.side_front_px = 0;
        st.in_no_go_zone = false;
        st.under_feet_px = 0;
        return st;
    }

    // 所有水平 ROI 严格满足 x0 + x1 == w，消除 1 列奇偶截断导致的左右不对称。
    const int ay0 = static_cast<int>(static_cast<double>(h) * 0.10);
    const int ay1 = static_cast<int>(static_cast<double>(h) * 0.61);
    const int ax0 = std::clamp(static_cast<int>(std::lround(static_cast<double>(w) * 0.18)), 0, w / 2);
    const int ax1 = w - ax0;
    const Rect ahead_roi{ax0, ay0, std::max(0, ax1 - ax0), std::max(0, ay1 - ay0)};

    const int fy0 = static_cast<int>(static_cast<double>(h) * 0.40);
    const int fy1 = static_cast<int>(static_cast<double>(h) * 0.65);
    const int fx0 = std::clamp(static_cast<int>(std::lround(static_cast<double>(w) * 0.37)), 0, w / 2);
    const int fx1 = w - fx0;
    const Rect feet_roi{fx0, fy0, std::max(0, fx1 - fx0), std::max(0, fy1 - fy0)};

    // 真实角色脚底中线区：覆盖 y ∈ [0.55h, 0.75h] (396..540@720p), x ∈ [0.40w, 0.60w] (512..768@720p)，
    // 补齐原 feet_roi (y<=468) 下界盲区，且严格满足 ux0 + ux1 == w 左右镜像对称，不误拦屏底侧角桥尾。
    const int uy0 = static_cast<int>(static_cast<double>(h) * 0.55);
    const int uy1 = std::clamp(static_cast<int>(std::lround(static_cast<double>(h) * 0.75)), uy0, h);
    const int ux0 = std::clamp(static_cast<int>(std::lround(static_cast<double>(w) * 0.40)), 0, w / 2);
    const int ux1 = w - ux0;
    const Rect under_feet_roi{ux0, uy0, std::max(0, ux1 - ux0), std::max(0, uy1 - uy0)};

    const int cy0 = static_cast<int>(static_cast<double>(h) * 0.16);
    const int cy1 = static_cast<int>(static_cast<double>(h) * 0.61);
    const int cx0 = std::clamp(static_cast<int>(std::lround(static_cast<double>(w) * 0.34)), 0, w / 2);
    const int cx1 = w - cx0;
    const Rect center_roi{cx0, cy0, std::max(0, cx1 - cx0), std::max(0, cy1 - cy0)};

    // 统计脚前/侧前方 (y < 0.64h) 码头像素，同时左右镜像排除脚旁远侧边角 (y >= 405, x < 390 || x >= 890 @720p)，
    // 与左下摇杆 HUD 遮挡区对称，避免海在右侧绕过码头后右下角残片持续锁死 side_front。
    const int sf_y1 = std::clamp(static_cast<int>(static_cast<double>(h) * 0.64), 0, h);
    const int sf_corner_y = std::clamp(static_cast<int>(std::lround(static_cast<double>(h) * (405.0 / 720.0))), 0, sf_y1);
    const int sf_corner_w = std::clamp(static_cast<int>(std::lround(static_cast<double>(w) * (390.0 / 1280.0))), 0, w / 2);

    const int ahead_raw = count_nonzero(eff_mask, ahead_roi);
    const int feet_raw = count_nonzero(eff_mask, feet_roi);
    const int under_feet_raw = count_nonzero(eff_mask, under_feet_roi);
    const int center_raw = count_nonzero(eff_mask, center_roi);

    std::vector<double> all_xs;
    std::vector<double> all_ys;
    std::vector<double> front_xs;
    all_xs.reserve(static_cast<std::size_t>(raw_total));
    all_ys.reserve(static_cast<std::size_t>(raw_total));
    front_xs.reserve(static_cast<std::size_t>(raw_total));
    double all_x_sum = 0.0;
    double ahead_x_sum = 0.0;
    int ahead_x_cnt = 0;
    int side_front_raw = 0;

    for (int y = 0; y < h; ++y) {
        const std::uint8_t* row = eff_mask.row(y);
        const bool in_ay = (y >= ay0 && y < ay1);
        const bool in_sf = (y < sf_y1);
        const bool in_sf_corner_y = (y >= sf_corner_y);
        const double y_720 = (static_cast<double>(y) + 0.5) * sy_720;
        for (int x = 0; x < w; ++x) {
            if (row[x] == 0) {
                continue;
            }
            const double x_720 = (static_cast<double>(x) + 0.5) * sx_720;
            all_xs.push_back(x_720);
            all_ys.push_back(y_720);
            all_x_sum += x_720;
            if (in_ay && x >= ax0 && x < ax1) {
                ahead_x_sum += x_720;
                ++ahead_x_cnt;
            }
            if (in_sf) {
                front_xs.push_back(x_720);
                if (!(in_sf_corner_y && (x < sf_corner_w || x >= w - sf_corner_w))) {
                    ++side_front_raw;
                }
            }
        }
    }

    st.ahead_px = static_cast<int>(std::lround(static_cast<double>(ahead_raw) * area_scale));
    st.near_feet_px = static_cast<int>(std::lround(static_cast<double>(feet_raw) * area_scale));
    st.under_feet_px = static_cast<int>(std::lround(static_cast<double>(under_feet_raw) * area_scale));
    st.side_front_px = static_cast<int>(std::lround(static_cast<double>(side_front_raw) * area_scale));
    const int center_px = static_cast<int>(std::lround(static_cast<double>(center_raw) * area_scale));

    // 收紧至 0.5%/99.5% 并联合前半屏 (y < 0.64h) 1%/99% 包络，避免海侧巨型主甲板把细窄坡道尖端边界向海拉偏，
    // 且在水平镜像下严格保持 pier_left(orig) + pier_right(mirror) == 1280.0。
    double left_x = percentile(all_xs, 0.5);
    double right_x = percentile(all_xs, 99.5);
    if (front_xs.size() >= 16) {
        left_x = std::min(left_x, percentile(front_xs, 1.0));
        right_x = std::max(right_x, percentile(front_xs, 99.0));
    }
    st.pier_left_x_720 = left_x;
    st.pier_right_x_720 = right_x;
    st.pier_top_y_720 = percentile(all_ys, 2.0);
    st.pier_bottom_y_720 = percentile(all_ys, 98.0);
    st.pier_cx_720 = (ahead_x_cnt > 0)
                         ? (ahead_x_sum / static_cast<double>(ahead_x_cnt))
                         : (all_x_sum / static_cast<double>(all_xs.size()));

    st.blocking_center = (center_px >= 6000) || (st.near_feet_px >= 2500) || (st.under_feet_px >= 2500);
    st.detected = (st.ahead_px >= ahead_min_px_720) && (st.blocking_center || st.ahead_px >= 32000);
    st.in_no_go_zone = st.detected || st.blocking_center || (st.near_feet_px >= 2500) || (st.under_feet_px >= 2500);
    return st;
}

bool is_pier_in_side_front(const PierObstacleState& pier, double player_feet_y_720) {
    if (pier.under_feet_px >= 2500) {
        return true;
    }
    if (pier.total_px < 3500) {
        return false;
    }
    if (pier.blocking_center || pier.ahead_px >= 4000 || pier.near_feet_px >= 2500) {
        return true;
    }
    if (pier.side_front_px >= 0) {
        return pier.side_front_px >= 2000;
    }
    return pier.pier_top_y_720.has_value() && (*pier.pier_top_y_720 < player_feet_y_720 + 40.0);
}

bool pier_return_shoreline_reacquired(const CoastlineAnalysis& coast,
                                      OceanSide ocean_side,
                                      bool pier_in_side_front,
                                      int pier_total_px,
                                      double lane_tol_px_720) {
    if (pier_in_side_front) {
        return false;
    }
    if (coast.front_ocean_ratio >= 0.28) {
        return true;
    }
    const double tol = std::max(0.0, lane_tol_px_720);
    const bool on_lane =
        coast.steer_err_x_720.has_value() &&
        ((ocean_side == OceanSide::Left && *coast.steer_err_x_720 >= -tol) ||
         (ocean_side == OceanSide::Right && *coast.steer_err_x_720 <= tol));
    if (coast.ocean_ratio >= 0.14 && on_lane) {
        return true;
    }
    // 晴天浅水透明区下码头已退出视野且海面占比充足时直接安全移交巡逻。
    if (pier_total_px < 3500 && coast.ocean_ratio >= 0.18) {
        return true;
    }
    return false;
}

bool pier_phase2_allow_surf_extension(const PierObstacleState& pier, bool pier_in_side_front) {
    if (pier.under_feet_px >= 2500) {
        return false;
    }
    // analyze_pier_obstacle 在 total_px < 4000 时提前返回（pier_top_y_720 为空），此时无近前码头可直接扩展；
    // 当 total_px >= 4000 但码头主体已落至脚后屏底（top_y >= 380 且非禁区/非侧前）时同样允许扩展。
    if (pier.total_px < 4000) {
        return true;
    }
    return !pier_in_side_front && !pier.in_no_go_zone && (pier.pier_top_y_720.value_or(0.0) >= 380.0);
}

bool pier_phase2_should_handoff(const CoastlineAnalysis& coast,
                                OceanSide ocean_side,
                                const PierObstacleState& pier,
                                bool pier_in_side_front,
                                double raw_deep_ocean_ratio,
                                double seg_ocean_ratio,
                                double beach_sand_ratio,
                                bool allow_open_beach_handoff) {
    if (pier_in_side_front || pier.in_no_go_zone || pier.near_feet_px >= 2000 ||
        pier.under_feet_px >= 2500 || pier.ahead_px >= 4000) {
        return false;
    }
    const bool real_ocean_visible = (raw_deep_ocean_ratio >= 0.030 || seg_ocean_ratio >= 0.075);
    if (!real_ocean_visible) {
        return false;
    }
    if (pier_return_shoreline_reacquired(coast, ocean_side, pier_in_side_front, pier.total_px)) {
        return true;
    }
    if (coast.ahead_corridor_water_ratio >= 0.22) {
        return true;
    }
    if (!allow_open_beach_handoff) {
        return false;
    }
    const bool open_beach_handoff =
        (beach_sand_ratio >= 0.30) &&
        (pier.pier_top_y_720.value_or(999.0) >= 380.0) &&
        (coast.ocean_ratio >= 0.075 || (seg_ocean_ratio >= 0.075 && raw_deep_ocean_ratio >= 0.050));
    return open_beach_handoff;
}

bool pier_phase2_should_handoff_on_exit(const PierObstacleState& pier,
                                        bool pier_in_side_front,
                                        double coast_ocean_ratio,
                                        double seg_ocean_ratio,
                                        double raw_deep_ocean_ratio) {
    if (pier_in_side_front || pier.in_no_go_zone || pier.near_feet_px >= 2000 ||
        pier.under_feet_px >= 2500 || pier.ahead_px >= 4000) {
        return false;
    }
    return (coast_ocean_ratio >= 0.04) || (seg_ocean_ratio >= 0.05) || (raw_deep_ocean_ratio >= 0.030);
}

bool is_pier_clear_for_inland_bypass_success(const PierObstacleState& pier) {
    return !pier.in_no_go_zone &&
           (pier.near_feet_px < 2000) &&
           (pier.under_feet_px < 2500) &&
           !pier.blocking_center &&
           !is_pier_in_side_front(pier) &&
           (pier.ahead_px < 4000);
}

bool is_pier_guarded_walk_blocked(const PierObstacleState& pier) {
    if (pier.in_no_go_zone || pier.near_feet_px >= 2000 || pier.under_feet_px >= 2500 || pier.blocking_center) {
        return true;
    }
    // 甲板白绿遮阳伞可能遮蔽脚下木板使 near_feet_px < 2000，但左右/中前仍存在大片纵跨脚侧的木平台（实机 t0221s）。
    const bool umbrella_occluded_deck =
        (pier.ahead_px >= 12000) &&
        (pier.side_front_px >= 12000) &&
        (pier.pier_bottom_y_720.value_or(0.0) >= 360.0);
    return umbrella_occluded_deck;
}

bool is_pier_close_before_uturn(const PierObstacleState& pier) {
    return pier.in_no_go_zone || (pier.total_px >= 3500) || (pier.ahead_px >= 3000) ||
           (pier.near_feet_px >= 1500) || (pier.under_feet_px >= 2500);
}

PierPhase1MoveDecision evaluate_pier_phase1_step(
    OceanSide ocean_side,
    const PierObstacleState& p_st,
    bool prev_shifting_inland,
    bool seen_pier_beside,
    double forward_s,
    int stall_cnt) {
    PierPhase1MoveDecision out{};
    if (ocean_side == OceanSide::Left && p_st.pier_right_x_720.has_value()) {
        out.clearance_px = 640.0 - *p_st.pier_right_x_720;
    } else if (ocean_side == OceanSide::Right && p_st.pier_left_x_720.has_value()) {
        out.clearance_px = *p_st.pier_left_x_720 - 640.0;
    }

    const bool under_feet_blocked = (p_st.under_feet_px >= 2500);
    const bool pier_sf = is_pier_in_side_front(p_st);
    const bool wide_side_cleared =
        (!under_feet_blocked && p_st.total_px >= 3500 && out.clearance_px >= 140.0 &&
         !p_st.blocking_center && p_st.ahead_px < 4000 && p_st.near_feet_px < 2000 &&
         p_st.pier_top_y_720.value_or(0.0) >= 360.0);
    out.pier_visibly_behind =
        (!under_feet_blocked && p_st.total_px >= 3500 && !pier_sf &&
         p_st.pier_top_y_720.value_or(0.0) >= 420.0) ||
        wide_side_cleared;
    out.exited_after_pass =
        (!under_feet_blocked && !pier_sf &&
         (seen_pier_beside || forward_s >= 0.22 || p_st.total_px < 3500));
    out.cleared_pier = out.pier_visibly_behind || out.exited_after_pass;
    if (out.cleared_pier) {
        return out;
    }

    // 提前在侧隙 <70px（滞回 79px）启动内陆避让，兼容侧隙 >=80px 且脚底无板时的纯直行契约；
    // 一旦脚底中线区踩板 (under_feet_px >= 2500) 强制保持内陆脱板。
    out.shifting_inland =
        (out.clearance_px < 70.0) ||
        (prev_shifting_inland && out.clearance_px < 79.0) ||
        under_feet_blocked;

    // 坡道探过中线 (clearance <= -40) 或封锁中线且下缘逼近躯干/脚前 (bot_y >= 290，与 seen_pier_beside 同界)，
    // 或远距大跨度横坡道 (clearance <= -190 && bot_y >= 175，覆盖 R16 t0216s/t0666s 及提前 1 拍高入场态且保留 8a -178px 契约)，
    // 或脚前/脚底近板时，强制纯 inland_angle 横移，彻底避免 45° 斜前走正面踩上木坡道；
    // 高远窄目标 (clearance > -190 && bot_y < 290 && near_feet == 0) 保留斜前逼近兼容 8a 契约。
    const double bot_y = p_st.pier_bottom_y_720.value_or(0.0);
    out.wide_wall_ahead =
        (out.clearance_px <= -190.0 && bot_y >= 175.0) ||
        ((out.clearance_px <= -40.0 || p_st.blocking_center) && bot_y >= 290.0) ||
        under_feet_blocked ||
        (p_st.near_feet_px >= 600 && out.clearance_px < 40.0);
    const bool stalled_against_pier = (stall_cnt >= 2 && out.clearance_px < 65.0);
    out.pure_inland_step = out.shifting_inland && (out.wide_wall_ahead || stalled_against_pier);
    return out;
}

bool is_pier_phase1_truly_clear(
    const PierPhase1MoveDecision& decision,
    const PierObstacleState& pier,
    int clear_side_max_px,
    int clear_total_max_px) noexcept {
    if (!decision.cleared_pier) {
        return false;
    }
    if (pier.near_feet_px >= 1200 || pier.under_feet_px >= 800 ||
        pier.ahead_px >= 3000 || pier.side_front_px >= clear_side_max_px) {
        return false;
    }
    if (pier.total_px < clear_total_max_px) {
        return true;
    }
    // 桥体整体已落于角色脚后屏底且前方/侧前/脚下全部干净，允许脚后残余桥尾像素直接清桥转入 Phase 2 归岸。
    const bool tail_behind_feet =
        decision.pier_visibly_behind &&
        !is_pier_in_side_front(pier) &&
        (pier.ahead_px < 2000) &&
        (pier.pier_top_y_720.value_or(0.0) >= 420.0);
    return tail_behind_feet && (pier.total_px < std::max(clear_total_max_px, 14000));
}

double compute_pier_phase1_max_blind_inland_s(
    bool saw_wide_pier,
    bool saw_giant_dock,
    double base_blind_inland_s,
    double configured_wide_blind_s,
    int pier_total_px,
    double beach_sand_ratio,
    double inland_grass_ratio,
    double inland_snow_ratio) noexcept {
    const double safe_base = std::isfinite(base_blind_inland_s) ? std::max(0.5, base_blind_inland_s) : 2.4;
    const double safe_wide = std::isfinite(configured_wide_blind_s) ? std::clamp(configured_wide_blind_s, 1.0, 15.0) : 5.5;
    const bool terrain_safe = (inland_grass_ratio < 0.25 && inland_snow_ratio < 0.25);
    const bool open_sand_giant_active =
        saw_giant_dock && (pier_total_px >= 60000) &&
        (inland_grass_ratio < 0.12 && inland_snow_ratio < 0.16);
    if (open_sand_giant_active) {
        return std::max(safe_wide, 12.0);
    }
    if (saw_giant_dock && terrain_safe && (beach_sand_ratio >= 0.08 || pier_total_px >= 3500)) {
        return std::max(safe_wide, 8.0);
    }
    if (saw_wide_pier &&
        (beach_sand_ratio >= 0.10 || pier_total_px >= 12000 || (terrain_safe && pier_total_px >= 3500))) {
        return safe_wide;
    }
    if (pier_total_px >= 3500 || saw_wide_pier) {
        return 2.8;
    }
    return std::min(safe_base, 2.2);
}

bool has_pier_phase1_moved_past(
    bool saw_wide_pier,
    double forward_s,
    double inland_moved_s,
    int phase1_step_count,
    int pier_total_px,
    bool pier_visibly_behind) noexcept {
    if (!saw_wide_pier) {
        return (forward_s >= 0.55) || (inland_moved_s >= 0.50 && phase1_step_count >= 3);
    }
    if (forward_s >= 1.10 && inland_moved_s >= 0.60) {
        return true;
    }
    const bool pier_gone_or_far_behind =
        (pier_total_px < 1500) || (pier_visibly_behind && pier_total_px < 3500);
    return (forward_s >= 1.60) && pier_gone_or_far_behind && (phase1_step_count >= 4);
}

bool should_trigger_completely_inland_uturn(
    bool s3_inland_no_water,
    double raw_deep_ocean_ratio,
    double ocean_ratio,
    double horizon_ocean_ratio,
    double beach_sand_ratio,
    double inland_grass_ratio,
    double inland_snow_ratio,
    bool on_tidal_flat,
    double tidal_ratio) {
    // 1) 0 草/0 雪的浅滩、浪花水线或湿暗沙滩（实机 720P R14 t0282s: gr=0, sn=0, sand=0.16..0.22, oc≈0.01）：
    //    人仍在海岸水线上而非内陆草地村庄，禁止误判 completely_inland 触发无端中段 180° 折返，交给后续平视扫海重锁。
    const bool near_tidal_or_surf_waterline =
        (inland_grass_ratio < 0.05 && inland_snow_ratio < 0.05) &&
        (on_tidal_flat || tidal_ratio >= 0.08 ||
         (beach_sand_ratio >= 0.12 &&
          (raw_deep_ocean_ratio >= 0.004 || ocean_ratio >= 0.004 || horizon_ocean_ratio >= 0.015)));
    if (near_tidal_or_surf_waterline) {
        return false;
    }

    // 2) 常规开阔昼/夜沙滩或连通赶海浅滩豁免。
    const bool on_sandy_beach =
        (beach_sand_ratio >= 0.28 && inland_grass_ratio < 0.16 && inland_snow_ratio < 0.25);
    const bool on_coastal_surface =
        on_sandy_beach ||
        ((on_tidal_flat || tidal_ratio >= 0.05) &&
         inland_grass_ratio < 0.20 && inland_snow_ratio < 0.25);
    if (on_coastal_surface) {
        return false;
    }

    // 3) 仅当确有真实内陆地面特征（草地/星草 >=8% 或雪地 >=12%），或彻底无水且无沙滩无浅滩（纯内陆硬质地面）
    //    时才允许直接触发 completely_inland 180° 折返；湿暗沙滩瞬态交给平视扫海复核。
    const bool has_inland_ground_feature =
        (inland_grass_ratio >= 0.08 || inland_snow_ratio >= 0.12);
    const bool pure_non_beach_inland =
        !on_tidal_flat && (tidal_ratio < 0.05) && (beach_sand_ratio < 0.10) &&
        (raw_deep_ocean_ratio < 0.005) && (ocean_ratio < 0.005) && (horizon_ocean_ratio < 0.015);
    if (!has_inland_ground_feature && !pure_non_beach_inland) {
        return false;
    }

    return s3_inland_no_water ||
           (raw_deep_ocean_ratio < 0.015 && ocean_ratio < 0.015 && horizon_ocean_ratio < 0.03);
}

// ---- R14 宽海葵滩空气墙上界、平视扫海锁侧校验与归岸早停纯几何判定 ----

TidalDeepWallGuardDecision evaluate_tidal_deep_wall_guard(
    bool on_tidal_flat,
    double raw_ocean_dist_px,
    double guard_ocean_dist_px,
    double ocean_ratio,
    bool pier_any_nearby,
    bool boulder_ahead,
    OceanSide side) {
    TidalDeepWallGuardDecision out{};
    const double min_dist = std::min(raw_ocean_dist_px, guard_ocean_dist_px);
    if (!on_tidal_flat) {
        out.effective_water_dist_px = min_dist;
        out.surf_shore_close = (min_dist <= 76.0);
        return out;
    }

    // 宽海葵湾腹地远离真深水时，脚下浅滩使 gdist 恒贴角色圆 (~44..48px)，但深水线已快滚出视野，
    // 必须立刻解除浅滩禁向海压制，避免把角色反推 5° 推离深海视野。
    out.far_from_deep_ocean = (raw_ocean_dist_px >= 250.0) || (ocean_ratio < 0.12);
    if (out.far_from_deep_ocean) {
        out.effective_water_dist_px = raw_ocean_dist_px;
        out.surf_shore_close = (raw_ocean_dist_px <= 76.0);
        out.tidal_deep_wall_close = false;
        return out;
    }

    // 真贴海葵浅滩深水空气墙（R10 实测 raw=114..214px, oc>=14%, gdist<=50px）：保持完整防撞保护。
    const bool near_deep_wall = (raw_ocean_dist_px <= 230.0) && (ocean_ratio >= 0.14);
    out.effective_water_dist_px = min_dist;
    out.surf_shore_close = (min_dist <= 84.0);
    out.tidal_deep_wall_close =
        near_deep_wall && (min_dist <= 50.0) && !pier_any_nearby && !boulder_ahead && (side != OceanSide::None);
    return out;
}

ScanLockOceanValidity evaluate_scan_lock_ocean_validity(
    const ImageView& deep_mask_hud,
    const ImageView& ext_mask_hud,
    double raw_deep_ocean_ratio,
    double seg_ocean_ratio,
    bool on_tidal_flat,
    double tidal_ratio,
    double beach_sand_ratio,
    double inland_grass_ratio,
    double inland_snow_ratio,
    double deep_confirm_min,
    bool allow_seg_ratio_boost) {
    ScanLockOceanValidity out{};
    const bool strong_tidal = on_tidal_flat || (tidal_ratio >= 0.35);

    if (strong_tidal) {
        // 强浅滩下（如 tr=78%）拒绝仅凭 3%..8% 边角碎片海面误锁海岸方向。
        const double min_deep = std::max(deep_confirm_min, 0.10);
        const double min_seg = 0.09;
        if (raw_deep_ocean_ratio < min_deep || seg_ocean_ratio < min_seg) {
            out.rejected_weak_tidal_sliver = true;
            return out;
        }
        if (beach_sand_ratio >= 0.35 && raw_deep_ocean_ratio < 0.12) {
            out.rejected_weak_tidal_sliver = true;
            return out;
        }
    } else {
        const double confirm_r =
            allow_seg_ratio_boost ? std::max(raw_deep_ocean_ratio, seg_ocean_ratio) : raw_deep_ocean_ratio;
        if (confirm_r < deep_confirm_min) {
            return out;
        }
    }

    if ((inland_grass_ratio >= 0.30 || inland_snow_ratio >= 0.35) && raw_deep_ocean_ratio < 0.08) {
        out.rejected_inland_facing = true;
        return out;
    }

    const ImageView primary_v = !deep_mask_hud.empty() ? deep_mask_hud : ext_mask_hud;
    if (!primary_v.empty() && primary_v.channels() == 1 && primary_v.width() > 2 && primary_v.height() > 2) {
        const int w = primary_v.width();
        const int h = primary_v.height();
        const int upper_h = std::max(1, (h * 58) / 100);
        int total_cnt = 0;
        int upper_cnt = 0;
        double sum_y = 0.0;
        for (int y = 0; y < h; ++y) {
            const std::uint8_t* r = primary_v.row(y);
            for (int x = 0; x < w; ++x) {
                if (r[x] > 127) {
                    ++total_cnt;
                    sum_y += static_cast<double>(y);
                    if (y < upper_h) {
                        ++upper_cnt;
                    }
                }
            }
        }
        if (total_cnt > 0) {
            out.ocean_cy_norm = (sum_y / static_cast<double>(total_cnt)) / static_cast<double>(h);
            out.upper_ocean_ratio = static_cast<double>(upper_cnt) / static_cast<double>(w * upper_h);
            // 海面完全落在画面底端（角色背后）而中上前方几乎无海时，角色实际面朝干沙滩/内陆，严禁锁侧。
            if (out.ocean_cy_norm > 0.72 && out.upper_ocean_ratio < 0.025) {
                out.rejected_ocean_behind_back = true;
                return out;
            }
        }
    }

    if (strong_tidal) {
        // 强浅滩下优先以纯深海掩膜判侧，防止白浪/浅水扩张扭曲海侧；双掩膜均无法定侧时严禁瞎猜。
        OceanSide det = detect_ocean_side(deep_mask_hud);
        if (det == OceanSide::None) {
            det = detect_ocean_side(ext_mask_hud);
        }
        if (det == OceanSide::None) {
            out.rejected_weak_tidal_sliver = true;
            return out;
        }
        out.confirmed_side = det;
    } else {
        OceanSide det = detect_ocean_side(ext_mask_hud);
        if (det == OceanSide::None) {
            det = detect_ocean_side(deep_mask_hud);
        }
        out.confirmed_side = det;
    }

    out.valid = true;
    return out;
}

SeawardReturnStepDecision evaluate_seaward_return_step(
    bool on_tidal_flat,
    double coast_ocean_ratio,
    double raw_deep_ocean_ratio,
    double front_ocean_ratio,
    double ahead_corridor_water_ratio,
    double beach_sand_ratio,
    double effective_grass_ratio,
    double inland_snow_ratio,
    double initial_grass_ratio,
    int step_idx,
    bool has_contour_plan,
    double raw_dist_px,
    double surf_dist_px,
    double target_max_ocean_dist_px,
    bool has_steer_err,
    bool on_1d_lane,
    bool terrain_abort_hint) {
    SeawardReturnStepDecision out{};
    if (has_contour_plan) {
        const bool tidal_far_or_weak =
            on_tidal_flat &&
            (raw_dist_px >= 250.0 || coast_ocean_ratio < 0.12 || raw_deep_ocean_ratio < 0.10);
        out.effective_dist_px = tidal_far_or_weak ? raw_dist_px : std::min(raw_dist_px, surf_dist_px);
    }

    // 若向海归岸行走期间海面未现且草地/雪地持续高企或上升（如锁错侧冲入干沙滩/星草），立即止步防深入内陆；
    // 从草地边缘正确向海回拉时草地会递减，不误触发早停。
    const bool no_real_ocean = (raw_deep_ocean_ratio < 0.04 && coast_ocean_ratio < 0.05);
    if (!on_tidal_flat && no_real_ocean) {
        const bool grass_not_dropping = (effective_grass_ratio + 0.06 > initial_grass_ratio);
        const bool grass_rising =
            (effective_grass_ratio >= initial_grass_ratio + 0.06) && (effective_grass_ratio >= 0.16);
        const bool deep_inland_stuck =
            (step_idx >= 1) && (effective_grass_ratio >= 0.40 || inland_snow_ratio >= 0.35) && grass_not_dropping;
        const bool sand_to_grass_drift =
            (step_idx >= 2) && (beach_sand_ratio >= 0.40) && (effective_grass_ratio >= 0.18) &&
            grass_not_dropping && (coast_ocean_ratio < 0.02);
        const bool terrain_worsening =
            (step_idx >= 1) && (grass_rising || (terrain_abort_hint && step_idx >= 2 && grass_not_dropping));
        if (deep_inland_stuck || sand_to_grass_drift || terrain_worsening) {
            out.abort_inland = true;
            return out;
        }
    }

    // 宽浅滩严禁仅凭 on_tidal_flat && oc>=3% 假判归岸，必须实测足够清晰的真实深海。
    const bool tidal_real_ocean_ok = (coast_ocean_ratio >= 0.12 && raw_deep_ocean_ratio >= 0.10);
    if (target_max_ocean_dist_px > 0.0) {
        const bool dist_ok =
            has_contour_plan && (out.effective_dist_px <= target_max_ocean_dist_px) &&
            (!on_tidal_flat || tidal_real_ocean_ok);
        const bool front_ok =
            (front_ocean_ratio >= 0.28 || ahead_corridor_water_ratio >= 0.20) &&
            (!on_tidal_flat || raw_deep_ocean_ratio >= 0.08);
        out.reached_lane = dist_ok || front_ok;
    } else {
        const bool lane_ok =
            has_steer_err && on_1d_lane && (coast_ocean_ratio >= 0.14) &&
            (!on_tidal_flat || raw_deep_ocean_ratio >= 0.10);
        const bool front_ok =
            (front_ocean_ratio >= 0.28 || ahead_corridor_water_ratio >= 0.22) &&
            (!on_tidal_flat || raw_deep_ocean_ratio >= 0.08);
        out.reached_lane = lane_ok || front_ok;
    }
    return out;
}

// ---- 无依赖 3-DOF 码头几何控制数学 ----

int pier_yaw_align_dx(double yaw_deg,
                      OceanSide ocean_side,
                      double px_per_deg,
                      double deadband_deg,
                      double max_err_deg) {
    if (ocean_side == OceanSide::None || px_per_deg <= 0.0) {
        return 0;
    }
    const double target = (ocean_side == OceanSide::Right) ? 0.0 : 180.0;
    const double err = common::angle_diff_deg(target, yaw_deg);
    if (std::abs(err) <= deadband_deg || std::abs(err) > max_err_deg) {
        return 0;
    }
    return std::clamp(static_cast<int>(std::lround(err * px_per_deg * 0.65)), -180, 180);
}

bool is_pose_on_pier_deck(double x, double y) {
    return (x >= -10.0) && (y >= -115.0) && (y <= 145.0);
}

std::vector<PierWaypoint> plan_pier_bypass_waypoints(double x, double y, OceanSide ocean_side) {
    std::vector<PierWaypoint> wps;
    if (ocean_side == OceanSide::None) {
        return wps;
    }
    double ref_y = y;
    if (is_pose_on_pier_deck(x, y)) {
        // 已站在高架木甲板上时须先沿内陆坡道退回沙滩 (-50, 10)，再进入内陆绕行通道。
        wps.push_back({-50.0, 10.0});
        ref_y = 10.0;
    }
    if (ocean_side == OceanSide::Right) {
        if (ref_y < -90.0) {
            wps.push_back({-32.0, -90.0});
        }
        if (ref_y < 105.0) {
            wps.push_back({-32.0, 105.0});
        }
        wps.push_back({185.0, 210.0});
    } else {
        if (ref_y > 115.0) {
            wps.push_back({-32.0, 115.0});
        }
        if (ref_y > -95.0) {
            wps.push_back({-32.0, -95.0});
        }
        wps.push_back({210.0, -280.0});
    }
    return wps;
}

double pier_world_delta_to_joystick_angle(double dx_w,
                                          double dy_w,
                                          double yaw_deg,
                                          bool keep_forward) {
    const double rad = yaw_deg * kDegToRad;
    const double c = std::cos(rad);
    const double s = std::sin(rad);
    const double mr = dx_w * c - dy_w * s;
    const double mf = dx_w * s + dy_w * c;
    if (std::hypot(mr, mf) < 1e-6) {
        return -kPi * 0.5;
    }

    const double ang_deg = std::atan2(mr, mf) * kRadToDeg;
    const double diag_max = keep_forward ? 82.0 : 67.5;

    if (std::abs(ang_deg) <= 22.5) {
        return -kPi * 0.5;
    }
    if (ang_deg > 22.5 && ang_deg <= diag_max) {
        return -kPi * 0.25;
    }
    if (ang_deg < -22.5 && ang_deg >= -diag_max) {
        return -kPi * 0.75;
    }
    if (ang_deg > diag_max && ang_deg <= 112.5) {
        return 0.0;
    }
    if (ang_deg < -diag_max && ang_deg >= -112.5) {
        return kPi;
    }
    if (ang_deg > 112.5 && ang_deg <= 157.5) {
        return kPi * 0.25;
    }
    if (ang_deg < -112.5 && ang_deg >= -157.5) {
        return kPi * 0.75;
    }
    return kPi * 0.5;
}

// ============================================================================
// 抗旋转/抗侧滑 4-DOF 海岸陆地地标里程计（纯 C++20 零 OpenCV）
// ============================================================================

namespace {

constexpr int kShoreW = 640;
constexpr int kShoreH = 360;

struct BriefPair {
    std::int8_t x1;
    std::int8_t y1;
    std::int8_t x2;
    std::int8_t y2;
};

const std::array<BriefPair, 256>& shore_brief_pattern() {
    static const std::array<BriefPair, 256> kPattern = [] {
        std::array<BriefPair, 256> pat{};
        std::uint64_t rng = 0x9E3779B97F4A7C15ULL;
        auto next_coord = [&]() -> std::int8_t {
            rng ^= rng >> 12;
            rng ^= rng << 25;
            rng ^= rng >> 27;
            const std::uint64_t v = rng * 0x2545F4914F6CDD1DULL;
            const int u1 = static_cast<int>((v >> 16) % 23) - 11;
            const int u2 = static_cast<int>((v >> 28) % 23) - 11;
            const int u3 = static_cast<int>((v >> 40) % 23) - 11;
            return static_cast<std::int8_t>((u1 + u2 + u3) / 3);
        };
        for (std::size_t i = 0; i < pat.size(); ++i) {
            std::int8_t x1 = next_coord();
            std::int8_t y1 = next_coord();
            std::int8_t x2 = next_coord();
            std::int8_t y2 = next_coord();
            if (x1 == x2 && y1 == y2) {
                x2 = static_cast<std::int8_t>(std::clamp<int>(x1 + 4, -11, 11));
            }
            pat[i] = {x1, y1, x2, y2};
        }
        return pat;
    }();
    return kPattern;
}

inline int hamming_256(const std::array<std::uint64_t, 4>& a,
                       const std::array<std::uint64_t, 4>& b) noexcept {
    return std::popcount(a[0] ^ b[0]) + std::popcount(a[1] ^ b[1]) +
           std::popcount(a[2] ^ b[2]) + std::popcount(a[3] ^ b[3]);
}

} // namespace

ShoreFeatures extract_shore_features(const ImageView& frame_bgr,
                                     const ImageView& ocean_mask) {
    ShoreFeatures out{};
    if (frame_bgr.empty() || frame_bgr.channels() < 3) {
        return out;
    }

    const Image small = resize(to_bgr24(frame_bgr).view(), kShoreW, kShoreH, InterpMode::Area);
    const Image gray = to_gray8(small.view());
    if (gray.empty()) {
        return out;
    }

    // 1. 构建静态陆地有效掩膜（屏蔽 HUD、手机端左摇杆/右侧动作键、角色圆与膨胀 25x25 的海面/近岸白浪）。
    Image valid(kShoreW, kShoreH, 1, 255);
    if (!ocean_mask.empty() && ocean_mask.channels() == 1) {
        Image oc_half = (ocean_mask.width() == 320 && ocean_mask.height() == 180)
                            ? Image::from_view(ocean_mask)
                            : resize(ocean_mask, 320, 180, InterpMode::Nearest);
        if (count_nonzero(oc_half.view()) > 0) {
            Image oc_dil = dilate_binary(oc_half.view(), make_ellipse_kernel(13, 13).view());
            Image oc_640 = resize(oc_dil.view(), kShoreW, kShoreH, InterpMode::Nearest);
            for (int y = 0; y < kShoreH; ++y) {
                const std::uint8_t* orow = oc_640.row(y);
                std::uint8_t* vrow = valid.row(y);
                for (int x = 0; x < kShoreW; ++x) {
                    if (orow[x] != 0) vrow[x] = 0;
                }
            }
        }
    }

    for (int y = 0; y < kShoreH; ++y) {
        std::uint8_t* vrow = valid.row(y);
        if (y < 65 || y >= 300) {
            std::fill_n(vrow, kShoreW, std::uint8_t{0});
            continue;
        }
        const int dy_p = y - 205;
        const int dy_j = y - 261;
        for (int x = 0; x < kShoreW; ++x) {
            if (x < 16 || x >= kShoreW - 16) {
                vrow[x] = 0;
                continue;
            }
            if ((y < 185 && x < 200) || (y >= 155 && x >= 520)) {
                vrow[x] = 0;
                continue;
            }
            const int dx_j = x - 130;
            if (dx_j * dx_j + dy_j * dy_j <= 80 * 80) {
                vrow[x] = 0;
                continue;
            }
            const int dx_p = x - 320;
            if (dx_p * dx_p + dy_p * dy_p <= 75 * 75) {
                vrow[x] = 0;
                continue;
            }
        }
    }

    // 2. 3x3 盒式平滑灰度图（提升描述子抗噪稳定性）。
    Image smooth(kShoreW, kShoreH, 1, 0);
    for (int y = 1; y < kShoreH - 1; ++y) {
        const std::uint8_t* r0 = gray.row(y - 1);
        const std::uint8_t* r1 = gray.row(y);
        const std::uint8_t* r2 = gray.row(y + 1);
        std::uint8_t* dst = smooth.row(y);
        for (int x = 1; x < kShoreW - 1; ++x) {
            const int sum = r0[x - 1] + r0[x] + r0[x + 1] +
                            r1[x - 1] + r1[x] + r1[x + 1] +
                            r2[x - 1] + r2[x] + r2[x + 1];
            dst[x] = static_cast<std::uint8_t>((sum + 4) / 9);
        }
    }

    // 3. 在有效陆地区域计算 2px 步长 Harris 角点响应（带 32x32 空间分桶，每格至多保留 3 个最强点）。
    constexpr int kHalfW = kShoreW / 2;
    constexpr int kHalfH = kShoreH / 2;
    std::vector<float> harris(static_cast<std::size_t>(kHalfW * kHalfH), 0.0f);

    for (int hy = 33; hy < 149; ++hy) {
        const int y = hy * 2;
        const std::uint8_t* vrow = valid.row(y);
        for (int hx = 8; hx < kHalfW - 8; ++hx) {
            const int x = hx * 2;
            if (vrow[x] == 0) continue;
            float sxx = 0.0f, syy = 0.0f, sxy = 0.0f;
            for (int dy = -2; dy <= 2; dy += 2) {
                const std::uint8_t* ru = smooth.row(y + dy - 1);
                const std::uint8_t* rc = smooth.row(y + dy);
                const std::uint8_t* rd = smooth.row(y + dy + 1);
                for (int dx = -2; dx <= 2; dx += 2) {
                    const float gx = static_cast<float>(rc[x + dx + 1]) - static_cast<float>(rc[x + dx - 1]);
                    const float gy = static_cast<float>(rd[x + dx]) - static_cast<float>(ru[x + dx]);
                    sxx += gx * gx;
                    syy += gy * gy;
                    sxy += gx * gy;
                }
            }
            const float det = sxx * syy - sxy * sxy;
            const float tr = sxx + syy;
            const float resp = det - 0.04f * tr * tr;
            if (resp > 12000.0f) {
                harris[static_cast<std::size_t>(hy * kHalfW + hx)] = resp;
            }
        }
    }

    struct RawCorner {
        int x;
        int y;
        float resp;
    };
    constexpr int kCellCols = (kShoreW + 31) / 32;
    constexpr int kCellRows = (kShoreH + 31) / 32;
    std::vector<std::vector<RawCorner>> buckets(static_cast<std::size_t>(kCellCols * kCellRows));

    for (int hy = 34; hy < 148; ++hy) {
        for (int hx = 9; hx < kHalfW - 9; ++hx) {
            const float r = harris[static_cast<std::size_t>(hy * kHalfW + hx)];
            if (r <= 0.0f) continue;
            bool is_max = true;
            for (int dy = -1; dy <= 1 && is_max; ++dy) {
                for (int dx = -1; dx <= 1; ++dx) {
                    if (dx == 0 && dy == 0) continue;
                    if (harris[static_cast<std::size_t>((hy + dy) * kHalfW + (hx + dx))] > r) {
                        is_max = false;
                        break;
                    }
                }
            }
            if (!is_max) continue;
            const int x = hx * 2;
            const int y = hy * 2;
            const int cell = (y / 32) * kCellCols + (x / 32);
            buckets[static_cast<std::size_t>(cell)].push_back({x, y, r});
        }
    }

    std::vector<RawCorner> kept;
    kept.reserve(240);
    for (auto& cell_pts : buckets) {
        if (cell_pts.empty()) continue;
        std::sort(cell_pts.begin(), cell_pts.end(), [](const RawCorner& a, const RawCorner& b) {
            return a.resp > b.resp;
        });
        const std::size_t take = std::min<std::size_t>(3u, cell_pts.size());
        for (std::size_t i = 0; i < take; ++i) {
            kept.push_back(cell_pts[i]);
        }
    }
    if (kept.size() > 220u) {
        std::nth_element(kept.begin(), kept.begin() + 220, kept.end(),
                         [](const RawCorner& a, const RawCorner& b) { return a.resp > b.resp; });
        kept.resize(220u);
    }

    // 4. 计算主方向（r=7 灰度质心）与 256-bit 旋转不变 rBRIEF 描述子。
    const auto& pat = shore_brief_pattern();
    out.keypoints.reserve(kept.size());
    for (const auto& c : kept) {
        double m10 = 0.0;
        double m01 = 0.0;
        for (int dy = -7; dy <= 7; ++dy) {
            const std::uint8_t* row = smooth.row(c.y + dy);
            const int max_dx = static_cast<int>(std::sqrt(std::max(0, 49 - dy * dy)));
            for (int dx = -max_dx; dx <= max_dx; ++dx) {
                const double w = static_cast<double>(row[c.x + dx]);
                m10 += static_cast<double>(dx) * w;
                m01 += static_cast<double>(dy) * w;
            }
        }
        const double ang = std::atan2(m01, m10);
        const double ca = std::cos(ang);
        const double sa = std::sin(ang);

        ShoreKeypoint kp{};
        kp.x = static_cast<float>(c.x);
        kp.y = static_cast<float>(c.y);
        kp.response = c.resp;
        for (std::size_t i = 0; i < 256u; ++i) {
            const auto& p = pat[i];
            const int rx1 = std::clamp(c.x + static_cast<int>(std::lround(p.x1 * ca - p.y1 * sa)), 1, kShoreW - 2);
            const int ry1 = std::clamp(c.y + static_cast<int>(std::lround(p.x1 * sa + p.y1 * ca)), 1, kShoreH - 2);
            const int rx2 = std::clamp(c.x + static_cast<int>(std::lround(p.x2 * ca - p.y2 * sa)), 1, kShoreW - 2);
            const int ry2 = std::clamp(c.y + static_cast<int>(std::lround(p.x2 * sa + p.y2 * ca)), 1, kShoreH - 2);
            if (smooth.row(ry1)[rx1] < smooth.row(ry2)[rx2]) {
                kp.desc[i >> 6] |= (std::uint64_t{1} << (i & 63u));
            }
        }
        out.keypoints.push_back(kp);
    }
    return out;
}

ShoreMatchResult match_shore_progress(const ShoreFeatures& old_feat,
                                      const ShoreFeatures& curr_feat) {
    ShoreMatchResult res{};
    if (old_feat.keypoints.size() < 12u || curr_feat.keypoints.size() < 12u) {
        return res;
    }

    struct MatchPair {
        double x1, y1;
        double x2, y2;
    };
    std::vector<MatchPair> good;
    good.reserve(old_feat.keypoints.size());

    for (const auto& okp : old_feat.keypoints) {
        int best1 = 999;
        int best2 = 999;
        std::size_t best_j = 0;
        for (std::size_t j = 0; j < curr_feat.keypoints.size(); ++j) {
            const int d = hamming_256(okp.desc, curr_feat.keypoints[j].desc);
            if (d < best1) {
                best2 = best1;
                best1 = d;
                best_j = j;
            } else if (d < best2) {
                best2 = d;
            }
        }
        if (best1 <= 72 && static_cast<double>(best1) < 0.78 * static_cast<double>(best2)) {
            const auto& ckp = curr_feat.keypoints[best_j];
            good.push_back({okp.x, okp.y, ckp.x, ckp.y});
        }
    }
    if (good.size() < 10u) {
        return res;
    }

    // 确定性 2 点 RANSAC 估计 4-DOF 刚体相似变换（平移 + 旋转 + 缩放，250 轮）。
    const std::size_t n = good.size();
    std::uint64_t rng = 0xD1B54A32D192ED03ULL ^ (static_cast<std::uint64_t>(n) * 0x9E3779B97F4A7C15ULL);
    auto next_idx = [&]() -> std::size_t {
        rng ^= rng >> 12;
        rng ^= rng << 25;
        rng ^= rng >> 27;
        return static_cast<std::size_t>((rng * 0x2545F4914F6CDD1DULL) % n);
    };

    int best_inliers = 0;
    double best_a = 1.0, best_b = 0.0, best_tx = 0.0, best_ty = 0.0;
    constexpr double kThresh2 = 16.0;

    for (int iter = 0; iter < 250; ++iter) {
        const std::size_t i1 = next_idx();
        const std::size_t i2 = next_idx();
        if (i1 == i2) continue;
        const auto& m1 = good[i1];
        const auto& m2 = good[i2];
        const double dpx = m2.x1 - m1.x1;
        const double dpy = m2.y1 - m1.y1;
        const double d2 = dpx * dpx + dpy * dpy;
        if (d2 < 24.0 * 24.0) continue;

        const double dqx = m2.x2 - m1.x2;
        const double dqy = m2.y2 - m1.y2;
        const double a = (dpx * dqx + dpy * dqy) / d2;
        const double b = (dpx * dqy - dpy * dqx) / d2;
        const double scale = std::hypot(a, b);
        if (scale < 0.85 || scale > 1.18) continue;

        const double tx = m1.x2 - (a * m1.x1 - b * m1.y1);
        const double ty = m1.y2 - (b * m1.x1 + a * m1.y1);

        int cnt = 0;
        for (const auto& m : good) {
            const double ex = (a * m.x1 - b * m.y1 + tx) - m.x2;
            const double ey = (b * m.x1 + a * m.y1 + ty) - m.y2;
            if (ex * ex + ey * ey <= kThresh2) {
                ++cnt;
            }
        }
        if (cnt > best_inliers) {
            best_inliers = cnt;
            best_a = a;
            best_b = b;
            best_tx = tx;
            best_ty = ty;
        }
    }

    if (best_inliers < 14) {
        res.inliers = best_inliers;
        return res;
    }

    std::vector<const MatchPair*> inlier_list;
    inlier_list.reserve(static_cast<std::size_t>(best_inliers));
    double mx1 = 0.0, my1 = 0.0, mx2 = 0.0, my2 = 0.0;
    double min_x = 1e9, max_x = -1e9, min_y = 1e9, max_y = -1e9;
    std::unordered_set<int> cells;
    for (const auto& m : good) {
        const double ex = (best_a * m.x1 - best_b * m.y1 + best_tx) - m.x2;
        const double ey = (best_b * m.x1 + best_a * m.y1 + best_ty) - m.y2;
        if (ex * ex + ey * ey <= kThresh2) {
            inlier_list.push_back(&m);
            mx1 += m.x1;
            my1 += m.y1;
            mx2 += m.x2;
            my2 += m.y2;
            min_x = std::min(min_x, m.x1);
            max_x = std::max(max_x, m.x1);
            min_y = std::min(min_y, m.y1);
            max_y = std::max(max_y, m.y1);
            cells.insert((static_cast<int>(m.y1) / 48) * 64 + (static_cast<int>(m.x1) / 48));
        }
    }
    const int n_in = static_cast<int>(inlier_list.size());
    const double span_px = std::hypot(max_x - min_x, max_y - min_y);
    res.inliers = n_in;
    if (n_in < 14 || cells.size() < 4u || span_px < 120.0) {
        return res;
    }

    const double inv_n = 1.0 / static_cast<double>(n_in);
    mx1 *= inv_n;
    my1 *= inv_n;
    mx2 *= inv_n;
    my2 *= inv_n;
    double num_a = 0.0, num_b = 0.0, den = 0.0;
    for (const MatchPair* mp : inlier_list) {
        const double px = mp->x1 - mx1;
        const double py = mp->y1 - my1;
        const double qx = mp->x2 - mx2;
        const double qy = mp->y2 - my2;
        num_a += px * qx + py * qy;
        num_b += px * qy - py * qx;
        den += px * px + py * py;
    }
    if (den < 1e-6) {
        return res;
    }
    const double ref_a = num_a / den;
    const double ref_b = num_b / den;
    const double scale = std::hypot(ref_a, ref_b);
    const double angle_deg = std::atan2(ref_b, ref_a) * kRadToDeg;
    if (scale < 0.85 || scale > 1.18) {
        res.angle_deg = angle_deg;
        return res;
    }
    const double ref_tx = mx2 - (ref_a * mx1 - ref_b * my1);
    const double ref_ty = my2 - (ref_b * mx1 + ref_a * my1);

    const double px2 = ref_a * 320.0 - ref_b * 210.0 + ref_tx;
    const double py2 = ref_b * 320.0 + ref_a * 210.0 + ref_ty;
    res.matched = true;
    res.dx_1280 = (px2 - 320.0) * 2.0;
    res.dy_1280 = (py2 - 210.0) * 2.0;
    res.angle_deg = angle_deg;
    return res;
}

} // namespace petit
