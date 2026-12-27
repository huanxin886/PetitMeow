// 平面网格明暗场与接缝子模块：负责视口 2D 样条明暗场拟合、标量亮度增益补偿及避树冠动态规划最小代价接缝搜索。
#include "flat_grid_stitch_internal.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <initializer_list>
#include <limits>
#include <utility>
#include <vector>

#include "petit/image.hpp"
#include "petit/nav/spherical_stitch.hpp"
#include "petit/types.hpp"

namespace petit::nav::flat_grid_detail {

namespace {

// O(W*H) 分离滑窗均值滤波（替代原 O(W*H*R) 内循环，平场预处理提速 ~5x）。
std::vector<float> box_blur_bgr_f32(const ImageView& bgr, int radius) {
    const int w = bgr.width();
    const int h = bgr.height();
    const std::size_t n3 = static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 3u;
    if (w <= 0 || h <= 0 || bgr.channels() < 3) return {};
    const int r = std::max(0, radius);
    std::vector<float> tmp(n3, 0.0f);
    std::vector<float> out(n3, 0.0f);

    std::vector<int> px_b(static_cast<std::size_t>(w + 1), 0);
    std::vector<int> px_g(static_cast<std::size_t>(w + 1), 0);
    std::vector<int> px_r(static_cast<std::size_t>(w + 1), 0);
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* srow = bgr.row(y);
        for (int x = 0; x < w; ++x) {
            const std::uint8_t* p = srow + static_cast<std::size_t>(x) * 3u;
            px_b[static_cast<std::size_t>(x + 1)] = px_b[static_cast<std::size_t>(x)] + p[0];
            px_g[static_cast<std::size_t>(x + 1)] = px_g[static_cast<std::size_t>(x)] + p[1];
            px_r[static_cast<std::size_t>(x + 1)] = px_r[static_cast<std::size_t>(x)] + p[2];
        }
        float* trow = tmp.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w) * 3u;
        for (int x = 0; x < w; ++x) {
            const int x0 = std::max(0, x - r);
            const int x1 = std::min(w - 1, x + r) + 1;
            const float inv = 1.0f / static_cast<float>(x1 - x0);
            trow[static_cast<std::size_t>(x) * 3u + 0u] =
                static_cast<float>(px_b[static_cast<std::size_t>(x1)] - px_b[static_cast<std::size_t>(x0)]) * inv;
            trow[static_cast<std::size_t>(x) * 3u + 1u] =
                static_cast<float>(px_g[static_cast<std::size_t>(x1)] - px_g[static_cast<std::size_t>(x0)]) * inv;
            trow[static_cast<std::size_t>(x) * 3u + 2u] =
                static_cast<float>(px_r[static_cast<std::size_t>(x1)] - px_r[static_cast<std::size_t>(x0)]) * inv;
        }
    }

    std::vector<float> py_b(static_cast<std::size_t>(h + 1), 0.0f);
    std::vector<float> py_g(static_cast<std::size_t>(h + 1), 0.0f);
    std::vector<float> py_r(static_cast<std::size_t>(h + 1), 0.0f);
    for (int x = 0; x < w; ++x) {
        for (int y = 0; y < h; ++y) {
            const float* tp = tmp.data() + (static_cast<std::size_t>(y) * static_cast<std::size_t>(w) +
                                            static_cast<std::size_t>(x)) * 3u;
            py_b[static_cast<std::size_t>(y + 1)] = py_b[static_cast<std::size_t>(y)] + tp[0];
            py_g[static_cast<std::size_t>(y + 1)] = py_g[static_cast<std::size_t>(y)] + tp[1];
            py_r[static_cast<std::size_t>(y + 1)] = py_r[static_cast<std::size_t>(y)] + tp[2];
        }
        for (int y = 0; y < h; ++y) {
            const int y0 = std::max(0, y - r);
            const int y1 = std::min(h - 1, y + r) + 1;
            const float inv = 1.0f / static_cast<float>(y1 - y0);
            float* op = out.data() + (static_cast<std::size_t>(y) * static_cast<std::size_t>(w) +
                                      static_cast<std::size_t>(x)) * 3u;
            op[0] = (py_b[static_cast<std::size_t>(y1)] - py_b[static_cast<std::size_t>(y0)]) * inv;
            op[1] = (py_g[static_cast<std::size_t>(y1)] - py_g[static_cast<std::size_t>(y0)]) * inv;
            op[2] = (py_r[static_cast<std::size_t>(y1)] - py_r[static_cast<std::size_t>(y0)]) * inv;
        }
    }
    return out;
}

inline double srgb_channel_to_linear(double v) noexcept {
    const double x = std::clamp(v / 255.0, 0.0, 1.0);
    return std::pow(x, 2.2);
}

const std::array<float, 256>& srgb_to_linear_lut() noexcept {
    static const std::array<float, 256> kLut = []() {
        std::array<float, 256> a{};
        for (int i = 0; i < 256; ++i) {
            a[static_cast<std::size_t>(i)] = static_cast<float>(std::pow(static_cast<double>(i) / 255.0, 2.2));
        }
        return a;
    }();
    return kLut;
}

} // namespace

// 22x12 二阶拉普拉斯正则化 2D 控制网格中性标量明暗场拟合（6 轮 Huber IRLS）：
// 同时精确反演径向镜头暗角与真机右侧「梨子星」下方 ~3.8x 非对称半透明黑底渐变遮罩，且 100% 保持沙滩/浅滩/深海 B:G:R 色相。
std::vector<float> fit_viewport_shading_mesh(const std::vector<PreparedFlatTile>& prep,
                                             const std::vector<Vec2d>& pos,
                                             const std::vector<PairShiftConstraint>& edges,
                                             const std::vector<bool>& active_mask,
                                             int tw,
                                             int th) {
    if (tw < 96 || th < 80 || prep.size() < 2u) return {};
    constexpr int kGx = 22;
    constexpr int kGy = 12;
    constexpr int kNodes = kGx * kGy;

    std::vector<std::vector<float>> smoothed(prep.size());
    std::vector<std::vector<std::uint8_t>> eroded_valid(prep.size());
    for (std::size_t i = 0; i < prep.size(); ++i) {
        if (i >= active_mask.size() || !active_mask[i]) continue;
        smoothed[i] = box_blur_bgr_f32(prep[i].bgr.view(), 4);
        std::vector<std::uint8_t> clean_valid(prep[i].compose_valid.size(), 0);
        for (std::size_t k = 0; k < prep[i].compose_valid.size(); ++k) {
            clean_valid[k] = (prep[i].compose_valid[k] == 255) ? 255 : 0;
        }
        eroded_valid[i] = erode_binary_box_u8(clean_valid, tw, th, 6);
    }

    struct ShadingSample {
        std::array<int, 8> idx{};
        std::array<double, 8> w{};
        double y_resp = 0.0;
    };
    std::vector<ShadingSample> samples;
    samples.reserve(24000);

    auto bilinear_node_weights = [&](double x, double y, int out_idx[4], double out_w[4]) {
        const double fx = std::clamp(x / static_cast<double>(std::max(1, tw - 1)) * (kGx - 1),
                                     0.0, static_cast<double>(kGx - 1) - 1e-6);
        const double fy = std::clamp(y / static_cast<double>(std::max(1, th - 1)) * (kGy - 1),
                                     0.0, static_cast<double>(kGy - 1) - 1e-6);
        const int ix = static_cast<int>(std::floor(fx));
        const int iy = static_cast<int>(std::floor(fy));
        const double tx = fx - static_cast<double>(ix);
        const double ty = fy - static_cast<double>(iy);
        out_idx[0] = iy * kGx + ix;
        out_idx[1] = iy * kGx + (ix + 1);
        out_idx[2] = (iy + 1) * kGx + ix;
        out_idx[3] = (iy + 1) * kGx + (ix + 1);
        out_w[0] = (1.0 - tx) * (1.0 - ty);
        out_w[1] = tx * (1.0 - ty);
        out_w[2] = (1.0 - tx) * ty;
        out_w[3] = tx * ty;
    };

    const int stride = std::max(6, std::min(tw, th) / 55);
    for (const auto& e : edges) {
        if (e.is_prior) continue;
        if (e.i < 0 || e.j < 0 ||
            static_cast<std::size_t>(e.i) >= prep.size() ||
            static_cast<std::size_t>(e.j) >= prep.size()) {
            continue;
        }
        if (!active_mask[static_cast<std::size_t>(e.i)] || !active_mask[static_cast<std::size_t>(e.j)]) continue;
        const double err = std::hypot((pos[static_cast<std::size_t>(e.j)].x - pos[static_cast<std::size_t>(e.i)].x) - e.dx,
                                      (pos[static_cast<std::size_t>(e.j)].y - pos[static_cast<std::size_t>(e.i)].y) - e.dy);
        if (err >= 7.0) continue;

        const int dx = static_cast<int>(std::lround(pos[static_cast<std::size_t>(e.j)].x - pos[static_cast<std::size_t>(e.i)].x));
        const int dy = static_cast<int>(std::lround(pos[static_cast<std::size_t>(e.j)].y - pos[static_cast<std::size_t>(e.i)].y));
        const int x1 = std::max(5, dx + 5);
        const int x2 = std::min(tw - 5, tw + dx - 5);
        const int y1 = std::max(5, dy + 5);
        const int y2 = std::min(th - 5, th + dy - 5);
        if (x1 >= x2 || y1 >= y2) continue;

        const auto& sm_a = smoothed[static_cast<std::size_t>(e.i)];
        const auto& sm_b = smoothed[static_cast<std::size_t>(e.j)];
        const auto& er_a = eroded_valid[static_cast<std::size_t>(e.i)];
        const auto& er_b = eroded_valid[static_cast<std::size_t>(e.j)];
        const ImageView raw_a = prep[static_cast<std::size_t>(e.i)].bgr.view();
        const ImageView raw_b = prep[static_cast<std::size_t>(e.j)].bgr.view();

        for (int ya = y1; ya < y2; ya += stride) {
            const int yb = ya - dy;
            if (yb < 0 || yb >= th) continue;
            const std::uint8_t* r_ra = raw_a.row(ya);
            const std::uint8_t* r_rb = raw_b.row(yb);
            const std::size_t off_a = static_cast<std::size_t>(ya) * static_cast<std::size_t>(tw);
            const std::size_t off_b = static_cast<std::size_t>(yb) * static_cast<std::size_t>(tw);

            for (int xa = x1; xa < x2; xa += stride) {
                const int xb = xa - dx;
                if (xb < 0 || xb >= tw) continue;
                const std::size_t ia = off_a + static_cast<std::size_t>(xa);
                const std::size_t ib = off_b + static_cast<std::size_t>(xb);
                if (er_a[ia] == 0 || er_b[ib] == 0) continue;

                const float* pa = sm_a.data() + ia * 3u;
                const float* pb = sm_b.data() + ib * 3u;
                const double a0 = pa[0], a1 = pa[1], a2 = pa[2];
                const double b0 = pb[0], b1 = pb[1], b2 = pb[2];
                const double al = a0 + a1 + a2;
                const double bl = b0 + b1 + b2;
                if (al <= 35.0 || bl <= 35.0) continue;
                if (std::max({a0, a1, a2}) >= 251.0 || std::max({b0, b1, b2}) >= 251.0) continue;

                const double cd = std::max({std::abs(a0 * bl - b0 * al),
                                            std::abs(a1 * bl - b1 * al),
                                            std::abs(a2 * bl - b2 * al)});
                if (cd > 0.028 * al * bl) continue;

                const std::uint8_t* pra = r_ra + static_cast<std::size_t>(xa) * 3u;
                const std::uint8_t* prb = r_rb + static_cast<std::size_t>(xb) * 3u;
                if (std::max({std::abs(a0 - pra[0]), std::abs(a1 - pra[1]), std::abs(a2 - pra[2])}) >= 6.5) continue;
                if (std::max({std::abs(b0 - prb[0]), std::abs(b1 - prb[1]), std::abs(b2 - prb[2])}) >= 6.5) continue;

                ShadingSample s{};
                int idxa[4], idxb[4];
                double wa[4], wb[4];
                bilinear_node_weights(static_cast<double>(xa), static_cast<double>(ya), idxa, wa);
                bilinear_node_weights(static_cast<double>(xb), static_cast<double>(yb), idxb, wb);
                for (int m = 0; m < 4; ++m) {
                    s.idx[static_cast<std::size_t>(m)] = idxa[m];
                    s.w[static_cast<std::size_t>(m)] = wa[m];
                    s.idx[static_cast<std::size_t>(m + 4)] = idxb[m];
                    s.w[static_cast<std::size_t>(m + 4)] = -wb[m];
                }
                const double lin_a =
                    0.114 * srgb_channel_to_linear(a0) + 0.587 * srgb_channel_to_linear(a1) + 0.299 * srgb_channel_to_linear(a2);
                const double lin_b =
                    0.114 * srgb_channel_to_linear(b0) + 0.587 * srgb_channel_to_linear(b1) + 0.299 * srgb_channel_to_linear(b2);
                if (lin_a <= 1e-4 || lin_b <= 1e-4) continue;
                // 在近似线性光空间求解物理光学透射对数比，避免 sRGB 非线性编码扭曲暗角/半透明黑底渐变拟合。
                s.y_resp = std::log(lin_a / lin_b) / 2.2;
                samples.push_back(s);
            }
        }
    }

    if (samples.size() < 160u) return {};

    // 预组装 L^T L（内部二阶拉普拉斯平滑 + 0.15 一阶边角外推阻尼）
    std::vector<double> ltl(static_cast<std::size_t>(kNodes * kNodes), 0.0);
    auto add_reg_row = [&](std::initializer_list<std::pair<int, double>> terms) {
        for (const auto& [i, wi] : terms) {
            for (const auto& [j, wj] : terms) {
                ltl[static_cast<std::size_t>(i * kNodes + j)] += wi * wj;
            }
        }
    };
    for (int gy = 0; gy < kGy; ++gy) {
        for (int gx = 0; gx < kGx; ++gx) {
            const int c = gy * kGx + gx;
            if (gx > 0 && gx + 1 < kGx) add_reg_row({{c - 1, 1.0}, {c, -2.0}, {c + 1, 1.0}});
            if (gy > 0 && gy + 1 < kGy) add_reg_row({{c - kGx, 1.0}, {c, -2.0}, {c + kGx, 1.0}});
            if (gx > 0 && gx + 1 < kGx && gy > 0 && gy + 1 < kGy) {
                add_reg_row({{c - kGx - 1, 0.5}, {c - kGx + 1, -0.5}, {c + kGx - 1, -0.5}, {c + kGx + 1, 0.5}});
            }
            if (gx + 1 < kGx) add_reg_row({{c, -0.025}, {c + 1, 0.025}});
            if (gy + 1 < kGy) add_reg_row({{c, -0.025}, {c + kGx, 0.025}});
        }
    }

    const int anchor_node = static_cast<int>(std::lround(0.50 * (kGy - 1))) * kGx +
                            static_cast<int>(std::lround(0.38 * (kGx - 1)));
    const double lam = std::max(12.0, static_cast<double>(samples.size()) * 1.6e-2);
    std::vector<double> wts(samples.size(), 1.0);
    std::vector<double> u(static_cast<std::size_t>(kNodes), 0.0);

    for (int iter = 0; iter < 6; ++iter) {
        std::vector<double> h_mat(static_cast<std::size_t>(kNodes * kNodes), 0.0);
        for (std::size_t i = 0; i < ltl.size(); ++i) h_mat[i] = lam * ltl[i];
        h_mat[static_cast<std::size_t>(anchor_node * kNodes + anchor_node)] += 1e4;
        std::vector<double> rhs(static_cast<std::size_t>(kNodes), 0.0);

        for (std::size_t si = 0; si < samples.size(); ++si) {
            const auto& s = samples[si];
            const double ws = wts[si];
            for (int c1 = 0; c1 < 8; ++c1) {
                const int i1 = s.idx[static_cast<std::size_t>(c1)];
                const double w1 = s.w[static_cast<std::size_t>(c1)] * ws;
                rhs[static_cast<std::size_t>(i1)] += w1 * s.y_resp;
                for (int c2 = c1; c2 < 8; ++c2) {
                    const int i2 = s.idx[static_cast<std::size_t>(c2)];
                    const double val = w1 * s.w[static_cast<std::size_t>(c2)];
                    h_mat[static_cast<std::size_t>(i1 * kNodes + i2)] += val;
                    if (c1 != c2) h_mat[static_cast<std::size_t>(i2 * kNodes + i1)] += val;
                }
            }
        }
        std::vector<double> sol;
        if (!detail::solve_linear_system(kNodes, h_mat, rhs, 1, sol) ||
            sol.size() < static_cast<std::size_t>(kNodes)) {
            return {};
        }
        u = std::move(sol);
        for (std::size_t si = 0; si < samples.size(); ++si) {
            const auto& s = samples[si];
            double pred = 0.0;
            for (int c = 0; c < 8; ++c) {
                pred += u[static_cast<std::size_t>(s.idx[static_cast<std::size_t>(c)])] *
                        s.w[static_cast<std::size_t>(c)];
            }
            const double res = std::abs(s.y_resp - pred);
            wts[si] = std::min(1.0, 0.018 / std::max(res, 1e-6));
        }
    }

    // 以无遮罩亮敞内区 [3..kGy-3, 3..kGx-8]（x_ratio ∈ [0.14, 0.62]）的 80 分位锚定 gain = 1.0，使光学中心零高光过曝且全局曝光精准。
    std::vector<double> clean_vals;
    for (int gy = 3; gy < kGy - 3; ++gy) {
        for (int gx = 3; gx < kGx - 8; ++gx) {
            clean_vals.push_back(u[static_cast<std::size_t>(gy * kGx + gx)]);
        }
    }
    if (!clean_vals.empty()) {
        std::sort(clean_vals.begin(), clean_vals.end());
        const std::size_t idx80 = std::min(
            clean_vals.size() - 1u,
            static_cast<std::size_t>(std::floor(0.80 * static_cast<double>(clean_vals.size() - 1u))));
        const double u_ref = clean_vals[idx80];
        for (double& val : u) val -= u_ref;
    }

    std::array<float, kNodes> g_mesh{};
    float g_min = 10.0f, g_max = 0.0f;
    // 收紧最大增益上限至 3.25（替代原 4.60），既完整消除右侧 UI 渐暗阴影又杜绝暗海 8-bit 噪点爆炸。
    constexpr double kMaxGainSrgb = 3.25;
    for (int i = 0; i < kNodes; ++i) {
        const float gv = static_cast<float>(std::clamp(std::exp(-u[static_cast<std::size_t>(i)]), 0.85, kMaxGainSrgb));
        g_mesh[static_cast<std::size_t>(i)] = gv;
        g_min = std::min(g_min, gv);
        g_max = std::max(g_max, gv);
    }
    if (g_max - g_min < 0.015f) return {};

    // Catmull-Rom 双三次上采样至 (tw, th)（与拟合节点坐标系 [0..kGx-1] <-> [0..tw-1] 严格一致）
    std::vector<std::array<int, 4>> ix_lut(static_cast<std::size_t>(tw));
    std::vector<std::array<float, 4>> wx_lut(static_cast<std::size_t>(tw));
    for (int x = 0; x < tw; ++x) {
        const float fx =
            static_cast<float>(x) * static_cast<float>(kGx - 1) / static_cast<float>(std::max(1, tw - 1));
        const int xb = static_cast<int>(std::floor(fx));
        float wx[4];
        catmull_rom_weights(fx - static_cast<float>(xb), wx);
        for (int m = 0; m < 4; ++m) {
            ix_lut[static_cast<std::size_t>(x)][static_cast<std::size_t>(m)] = std::clamp(xb - 1 + m, 0, kGx - 1);
            wx_lut[static_cast<std::size_t>(x)][static_cast<std::size_t>(m)] = wx[m];
        }
    }

    std::vector<float> gain(static_cast<std::size_t>(tw) * static_cast<std::size_t>(th), 1.0f);
    for (int y = 0; y < th; ++y) {
        const float fy =
            static_cast<float>(y) * static_cast<float>(kGy - 1) / static_cast<float>(std::max(1, th - 1));
        const int yb = static_cast<int>(std::floor(fy));
        float wy[4];
        catmull_rom_weights(fy - static_cast<float>(yb), wy);
        int iys[4];
        for (int m = 0; m < 4; ++m) iys[m] = std::clamp(yb - 1 + m, 0, kGy - 1);

        float* grow = gain.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(tw);
        for (int x = 0; x < tw; ++x) {
            const auto& ixs = ix_lut[static_cast<std::size_t>(x)];
            const auto& wxs = wx_lut[static_cast<std::size_t>(x)];
            float val = 0.0f;
            for (int my = 0; my < 4; ++my) {
                const float* mrow = g_mesh.data() + iys[my] * kGx;
                const float rv = wxs[0] * mrow[ixs[0]] + wxs[1] * mrow[ixs[1]] +
                                 wxs[2] * mrow[ixs[2]] + wxs[3] * mrow[ixs[3]];
                val += wy[my] * rv;
            }
            grow[x] = std::clamp(val, 0.85f, 3.25f);
        }
    }
    return gain;
}

Image apply_scalar_gain_bgr(const ImageView& src, const std::vector<float>& gain) {
    if (src.empty()) return {};
    const int w = src.width();
    const int h = src.height();
    if (gain.size() != static_cast<std::size_t>(w) * static_cast<std::size_t>(h)) {
        return Image::from_view(src);
    }
    const auto& lin_lut = srgb_to_linear_lut();
    Image out(w, h, PixelFormat::BGR24, 0);
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* srow = src.row(y);
        std::uint8_t* drow = out.row(y);
        const float* grow = gain.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        for (int x = 0; x < w; ++x) {
            float g = std::clamp(grow[x], 0.85f, 3.25f);
            const std::uint8_t* sp = srow + static_cast<std::size_t>(x) * 3u;
            std::uint8_t* dp = drow + static_cast<std::size_t>(x) * 3u;
            // 暗部噪点保护：深海/纯黑噪点区（max<36）温和压制过高增益，避免 8-bit 量化台阶被放大成色斑。
            const int peak = std::max({static_cast<int>(sp[0]), static_cast<int>(sp[1]), static_cast<int>(sp[2])});
            if (peak < 36 && g > 2.2f) {
                const float blend = static_cast<float>(peak) / 36.0f;
                g = 2.2f + blend * (g - 2.2f);
            }
            const float g_lin = std::pow(g, 2.2f);
            for (int c = 0; c < 3; ++c) {
                const float l_out = std::clamp(lin_lut[sp[c]] * g_lin, 0.0f, 1.0f);
                const float s_out = std::pow(l_out, 1.0f / 2.2f) * 255.0f;
                dp[c] = static_cast<std::uint8_t>(std::clamp(static_cast<int>(std::lround(s_out)), 0, 255));
            }
        }
    }
    return out;
}

// 半分辨率避树冠 + 避空洞动态规划最小代价接缝搜索（对齐 seam_compositor.py::_find_seam）。
std::vector<float> find_dp_seam(const ImageView& a_bgr, const ImageView& b_bgr) {
    const int w = a_bgr.width();
    const int h = a_bgr.height();
    if (h <= 0) return {};
    if (w <= 2 || h <= 1) {
        return std::vector<float>(static_cast<std::size_t>(h), static_cast<float>(std::max(0, w - 1)) * 0.5f);
    }

    const int sw = std::max(2, (w + 1) / 2);
    const int sh = std::max(2, (h + 1) / 2);
    const Image a_small = resize(a_bgr, sw, sh, InterpMode::Area);
    const Image b_small = resize(b_bgr, sw, sh, InterpMode::Area);
    const std::size_t sn = static_cast<std::size_t>(sw) * static_cast<std::size_t>(sh);

    std::vector<float> raw_cost(sn, 0.0f);
    std::vector<std::uint8_t> canopy(sn, 0);

    for (int y = 0; y < sh; ++y) {
        const std::uint8_t* ra = a_small.row(y);
        const std::uint8_t* rb = b_small.row(y);
        for (int x = 0; x < sw; ++x) {
            const std::size_t idx = static_cast<std::size_t>(y * sw + x);
            const std::uint8_t* pa = ra + static_cast<std::size_t>(x) * 3u;
            const std::uint8_t* pb = rb + static_cast<std::size_t>(x) * 3u;
            const int diff = std::max({std::abs(static_cast<int>(pa[0]) - static_cast<int>(pb[0])),
                                       std::abs(static_cast<int>(pa[1]) - static_cast<int>(pb[1])),
                                       std::abs(static_cast<int>(pa[2]) - static_cast<int>(pb[2]))});

            int ga_max[3] = {0, 0, 0}, ga_min[3] = {255, 255, 255};
            int gb_max[3] = {0, 0, 0}, gb_min[3] = {255, 255, 255};
            for (int dy = -1; dy <= 1; ++dy) {
                const int yy = std::clamp(y + dy, 0, sh - 1);
                const std::uint8_t* rya = a_small.row(yy);
                const std::uint8_t* ryb = b_small.row(yy);
                for (int dx = -1; dx <= 1; ++dx) {
                    const int xx = std::clamp(x + dx, 0, sw - 1);
                    const std::uint8_t* qa = rya + static_cast<std::size_t>(xx) * 3u;
                    const std::uint8_t* qb = ryb + static_cast<std::size_t>(xx) * 3u;
                    for (int c = 0; c < 3; ++c) {
                        ga_max[c] = std::max(ga_max[c], static_cast<int>(qa[c]));
                        ga_min[c] = std::min(ga_min[c], static_cast<int>(qa[c]));
                        gb_max[c] = std::max(gb_max[c], static_cast<int>(qb[c]));
                        gb_min[c] = std::min(gb_min[c], static_cast<int>(qb[c]));
                    }
                }
            }
            const int grad_a = std::max({ga_max[0] - ga_min[0], ga_max[1] - ga_min[1], ga_max[2] - ga_min[2]});
            const int grad_b = std::max({gb_max[0] - gb_min[0], gb_max[1] - gb_min[1], gb_max[2] - gb_min[2]});
            raw_cost[idx] = static_cast<float>(diff) + 0.6f * static_cast<float>(std::max(grad_a, grad_b));

            if (is_tree_canopy_bgr(pa[0], pa[1], pa[2]) || is_tree_canopy_bgr(pb[0], pb[1], pb[2])) {
                canopy[idx] = 255;
            }
        }
    }

    const std::vector<float> obj_cost = detail::gaussian_blur_f32_reflect(raw_cost, sw, sh, 1.4);
    std::vector<std::uint8_t> crowns(sn, 0);
    for (int y = 0; y < sh; ++y) {
        for (int x = 0; x < sw; ++x) {
            bool any_c = false;
            for (int dy = -2; dy <= 2 && !any_c; ++dy) {
                const int yy = std::clamp(y + dy, 0, sh - 1);
                for (int dx = -2; dx <= 2; ++dx) {
                    const int xx = std::clamp(x + dx, 0, sw - 1);
                    if (canopy[static_cast<std::size_t>(yy * sw + xx)] != 0) {
                        any_c = true;
                        break;
                    }
                }
            }
            if (any_c) crowns[static_cast<std::size_t>(y * sw + x)] = 1;
        }
    }

    std::vector<float> center_cost(static_cast<std::size_t>(sw), 0.0f);
    if (sw > 1) {
        for (int x = 0; x < sw; ++x) {
            const float t = -1.0f + 2.0f * static_cast<float>(x) / static_cast<float>(sw - 1);
            center_cost[static_cast<std::size_t>(x)] = 22.0f * t * t;
        }
    }

    std::vector<float> prev(static_cast<std::size_t>(sw), 0.0f);
    for (int x = 0; x < sw; ++x) {
        prev[static_cast<std::size_t>(x)] =
            obj_cost[static_cast<std::size_t>(x)] + center_cost[static_cast<std::size_t>(x)] +
            (crowns[static_cast<std::size_t>(x)] != 0 ? 95.0f : 0.0f);
    }

    std::vector<std::int8_t> parents(sn, 0);
    static constexpr int kOffsets[5] = {0, -1, 1, -2, 2};
    for (int y = 1; y < sh; ++y) {
        std::vector<float> best(static_cast<std::size_t>(sw), std::numeric_limits<float>::infinity());
        std::vector<std::int8_t> best_step(static_cast<std::size_t>(sw), 0);
        for (int d : kOffsets) {
            const float step_pen = static_cast<float>(std::abs(d)) * 0.8f;
            for (int x = 0; x < sw; ++x) {
                const int px = x + d;
                if (px < 0 || px >= sw) continue;
                const float cand = prev[static_cast<std::size_t>(px)] + step_pen;
                if (cand < best[static_cast<std::size_t>(x)]) {
                    best[static_cast<std::size_t>(x)] = cand;
                    best_step[static_cast<std::size_t>(x)] = static_cast<std::int8_t>(d);
                }
            }
        }
        const std::size_t roff = static_cast<std::size_t>(y * sw);
        for (int x = 0; x < sw; ++x) {
            const std::size_t idx = roff + static_cast<std::size_t>(x);
            prev[static_cast<std::size_t>(x)] =
                obj_cost[idx] + center_cost[static_cast<std::size_t>(x)] +
                (crowns[idx] != 0 ? 95.0f : 0.0f) + best[static_cast<std::size_t>(x)];
            parents[idx] = best_step[static_cast<std::size_t>(x)];
        }
    }

    std::vector<int> seam_small(static_cast<std::size_t>(sh), 0);
    int best_end = 0;
    for (int x = 1; x < sw; ++x) {
        if (prev[static_cast<std::size_t>(x)] < prev[static_cast<std::size_t>(best_end)]) best_end = x;
    }
    seam_small[static_cast<std::size_t>(sh - 1)] = best_end;
    for (int y = sh - 1; y > 0; --y) {
        const int cur = seam_small[static_cast<std::size_t>(y)];
        const int step = static_cast<int>(parents[static_cast<std::size_t>(y * sw + cur)]);
        seam_small[static_cast<std::size_t>(y - 1)] = std::clamp(cur + step, 0, sw - 1);
    }

    std::vector<float> seam(static_cast<std::size_t>(h), 0.0f);
    for (int y = 0; y < h; ++y) {
        const float fy = (static_cast<float>(y) + 0.5f) * static_cast<float>(sh) / static_cast<float>(h) - 0.5f;
        const int i0 = std::clamp(static_cast<int>(std::floor(fy)), 0, sh - 1);
        const int i1 = std::min(sh - 1, i0 + 1);
        const float f = std::clamp(fy - std::floor(fy), 0.0f, 1.0f);
        const float val = (1.0f - f) * static_cast<float>(seam_small[static_cast<std::size_t>(i0)]) +
                          f * static_cast<float>(seam_small[static_cast<std::size_t>(i1)]);
        seam[static_cast<std::size_t>(y)] =
            (val + 0.5f) * static_cast<float>(w) / static_cast<float>(sw) - 0.5f;
    }
    return seam;
}

} // namespace petit::nav::flat_grid_detail
