// 平面网格 9-patch 配准与相位锁子模块：负责粗到细 9 补丁纹理加权投票匹配、周期折返与绿色区块网格相位估计。
#include "flat_grid_stitch_internal.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <utility>
#include <vector>

#include "petit/nav/spherical_stitch.hpp"

namespace petit::nav::flat_grid_detail {

namespace {

std::vector<int> unique_linspace_int(int start, int stop, int num) {
    if (stop <= start || num <= 1) return {start};
    std::vector<int> vals;
    vals.reserve(static_cast<std::size_t>(num));
    for (int i = 0; i < num; ++i) {
        const int v = start + static_cast<int>((stop - start) * (static_cast<double>(i) / static_cast<double>(num - 1)));
        if (vals.empty() || vals.back() != v) vals.push_back(v);
    }
    return vals;
}

} // namespace

// 对齐 PC PR #54 bundle_stitcher.py::match_overlap：9 补丁纹理加权投票模板匹配 + 抛物线亚像素精化。
// 自动跳过纯白中央广场/纯外海无纹理子块（std < 0.008 同态高通域，等价线性域 0.85），由上下侧有纹理草地/礁石/建筑子块主导投票！
bool match_overlap_9patch(const FeaturePlane& prev,
                          const FeaturePlane& curr,
                          int min_x_1x,
                          int max_x_1x,
                          int min_y_1x,
                          int max_y_1x,
                          int scale,
                          bool prefer_consistent,
                          double min_score,
                          double& out_dx,
                          double& out_dy,
                          double& out_score) {
    if (prev.w <= 0 || prev.h <= 0 || curr.w != prev.w || curr.h != prev.h) return false;
    const int min_x = static_cast<int>(std::lround(static_cast<double>(min_x_1x) / static_cast<double>(scale)));
    const int max_x = static_cast<int>(std::lround(static_cast<double>(max_x_1x) / static_cast<double>(scale)));
    const int min_y = static_cast<int>(std::lround(static_cast<double>(min_y_1x) / static_cast<double>(scale)));
    const int max_y = static_cast<int>(std::lround(static_cast<double>(max_y_1x) / static_cast<double>(scale)));
    if (max_x < min_x || max_y < min_y) return false;

    const int w = curr.w;
    const int h = curr.h;
    const int pad = std::max(4, 20 / std::max(1, scale));
    const int x1 = pad - std::min(0, min_x);
    const int x2 = w - pad - std::max(0, max_x);
    const int y1 = pad - std::min(0, min_y);
    const int y2 = h - pad - std::max(0, max_y);
    const int patch_w = std::min(w / 4, (x2 - x1) / 2);
    const int patch_h = std::min(h / 3, (y2 - y1) / 2);
    if (patch_w < 16 || patch_h < 12) return false;

    const auto ys = unique_linspace_int(y1, y2 - patch_h, 3);
    const auto xs = unique_linspace_int(x1, x2 - patch_w, 3);

    const int sh = (max_y - min_y) + 1;
    const int sw = (max_x - min_x) + 1;
    std::vector<std::vector<float>> votes;
    std::vector<double> strengths;

    for (int py : ys) {
        for (int px : xs) {
            std::vector<float> patch(static_cast<std::size_t>(patch_w * patch_h));
            double v_cnt = 0.0;
            for (int r = 0; r < patch_h; ++r) {
                const auto off = static_cast<std::size_t>(py + r) * static_cast<std::size_t>(w) +
                                 static_cast<std::size_t>(px);
                std::copy_n(curr.feat.data() + off, static_cast<std::size_t>(patch_w),
                            patch.data() + static_cast<std::size_t>(r * patch_w));
                for (int c = 0; c < patch_w; ++c) v_cnt += curr.valid[off + static_cast<std::size_t>(c)];
            }
            if (v_cnt < 0.92 * static_cast<double>(patch_w * patch_h)) continue;
            // 线性高通特征已在 [0..255] 灰度尺度，直接跳过平坦纯白广场/纯海子块 (std < 0.85)。
            const double tex_lin = detail::buf_std_f32(patch.data(), patch.size());
            if (tex_lin < 0.85) continue;

            const int roi_x = px + min_x;
            const int roi_y = py + min_y;
            const int roi_w = patch_w + (max_x - min_x);
            const int roi_h = patch_h + (max_y - min_y);
            if (roi_x < 0 || roi_y < 0 || roi_x + roi_w > prev.w || roi_y + roi_h > prev.h) continue;

            std::vector<float> roi(static_cast<std::size_t>(roi_w * roi_h));
            double rv_cnt = 0.0;
            for (int r = 0; r < roi_h; ++r) {
                const auto off = static_cast<std::size_t>(roi_y + r) * static_cast<std::size_t>(prev.w) +
                                 static_cast<std::size_t>(roi_x);
                std::copy_n(prev.feat.data() + off, static_cast<std::size_t>(roi_w),
                            roi.data() + static_cast<std::size_t>(r * roi_w));
                for (int c = 0; c < roi_w; ++c) rv_cnt += prev.valid[off + static_cast<std::size_t>(c)];
            }
            if (rv_cnt < 0.88 * static_cast<double>(roi_w * roi_h)) continue;

            int rw = 0, rh = 0;
            auto resp = detail::match_template_ccoeff_normed_f32(
                roi.data(), roi_w, roi_h, patch.data(), patch_w, patch_h, &rw, &rh);
            if (rw != sw || rh != sh || resp.size() != static_cast<std::size_t>(sw * sh)) continue;
            for (float& val : resp) {
                if (!std::isfinite(val)) val = 0.0f;
            }
            votes.push_back(std::move(resp));
            strengths.push_back(std::pow(std::min(10.0, tex_lin), 1.5));
        }
    }

    if (votes.empty()) return false;
    std::vector<float> score_map(static_cast<std::size_t>(sw * sh), 0.0f);
    if (prefer_consistent && votes.size() >= 3u) {
        const std::size_t cut = votes.size() / 2u;
        std::vector<float> col_vals(votes.size());
        for (std::size_t idx = 0; idx < score_map.size(); ++idx) {
            for (std::size_t vi = 0; vi < votes.size(); ++vi) col_vals[vi] = votes[vi][idx];
            std::sort(col_vals.begin(), col_vals.end());
            double s = 0.0;
            for (std::size_t vi = cut; vi < col_vals.size(); ++vi) s += col_vals[vi];
            score_map[idx] = static_cast<float>(s / static_cast<double>(col_vals.size() - cut));
        }
    } else {
        double tot = 0.0;
        for (double s : strengths) tot += s;
        if (tot <= 1e-9) return false;
        for (std::size_t vi = 0; vi < votes.size(); ++vi) {
            const float wf = static_cast<float>(strengths[vi] / tot);
            for (std::size_t idx = 0; idx < score_map.size(); ++idx) {
                score_map[idx] += votes[vi][idx] * wf;
            }
        }
    }

    int mx = 0, my = 0;
    double best = -2.0;
    for (int y = 0; y < sh; ++y) {
        for (int x = 0; x < sw; ++x) {
            const double v = static_cast<double>(score_map[static_cast<std::size_t>(y * sw + x)]);
            if (v > best) {
                best = v;
                mx = x;
                my = y;
            }
        }
    }
    if (best < min_score) return false;

    double dx = static_cast<double>(mx + min_x);
    double dy = static_cast<double>(my + min_y);
    if (mx > 0 && mx + 1 < sw) {
        const double l = score_map[static_cast<std::size_t>(my * sw + mx - 1)];
        const double c = score_map[static_cast<std::size_t>(my * sw + mx)];
        const double r = score_map[static_cast<std::size_t>(my * sw + mx + 1)];
        if (l + r < 2.0 * c - 1e-6) dx += std::clamp(0.5 * (l - r) / (l + r - 2.0 * c), -0.5, 0.5);
    }
    if (my > 0 && my + 1 < sh) {
        const double u = score_map[static_cast<std::size_t>((my - 1) * sw + mx)];
        const double c = score_map[static_cast<std::size_t>(my * sw + mx)];
        const double d = score_map[static_cast<std::size_t>((my + 1) * sw + mx)];
        if (u + d < 2.0 * c - 1e-6) dy += std::clamp(0.5 * (u - d) / (u + d - 2.0 * c), -0.5, 0.5);
    }

    out_dx = dx * static_cast<double>(scale);
    out_dy = dy * static_cast<double>(scale);
    out_score = best;
    return true;
}

bool measure_9patch_coarse_to_fine(const PreparedFlatTile& prev,
                                   const PreparedFlatTile& curr,
                                   int min_x,
                                   int max_x,
                                   int min_y,
                                   int max_y,
                                   double min_score,
                                   double& out_dx,
                                   double& out_dy,
                                   double& out_score) {
    if (prev.p2.w >= 96 && prev.p2.h >= 64) {
        double cdx = 0.0, cdy = 0.0, csc = 0.0;
        if (!match_overlap_9patch(prev.p2, curr.p2, min_x, max_x, min_y, max_y, 2, false,
                                  std::max(0.18, min_score - 0.10), cdx, cdy, csc)) {
            return false;
        }
        const int rx = static_cast<int>(std::lround(cdx));
        const int ry = static_cast<int>(std::lround(cdy));
        return match_overlap_9patch(prev.p1, curr.p1,
                                    std::max(min_x, rx - 5), std::min(max_x, rx + 5),
                                    std::max(min_y, ry - 5), std::min(max_y, ry + 5),
                                    1, false, min_score, out_dx, out_dy, out_score);
    }
    return match_overlap_9patch(prev.p1, curr.p1, min_x, max_x, min_y, max_y, 1, false,
                                min_score, out_dx, out_dy, out_score);
}

double wrap_signed_period(double delta, double period) noexcept {
    if (period <= 1.0) return delta;
    double r = std::fmod(delta, period);
    if (r > 0.5 * period) r -= period;
    if (r < -0.5 * period) r += period;
    return r;
}

// 估计所有瓦片共享的 16x16 绿色网格线周期 (Tx, Ty) 及每张瓦片的亚像素 1D 相位 (phi_x, phi_y)，
// 从物理几何上彻底锁死无纹理中央白色广场与东海岸的跨瓦片位移 (dx ≡ phi_x[a] - phi_x[b] mod Tx)，杜绝半区块 (+131px) 错位！
void estimate_tiles_green_grid_phases(std::vector<PreparedFlatTile>& prep,
                                      double& out_tx,
                                      double& out_ty) {
    out_tx = 0.0;
    out_ty = 0.0;
    if (prep.empty()) return;
    const int tw = prep[0].p1.w;
    const int th = prep[0].p1.h;
    if (tw < 64 || th < 64) return;

    std::vector<double> txs, tys;
    const int max_px = std::min(480, std::max(40, (tw * 7) / 10));
    const int max_py = std::min(480, std::max(40, (th * 7) / 10));
    for (const auto& t : prep) {
        const auto px = estimate_1d_grid_period(t.gcol_prof, 28, max_px);
        if (px.ok && px.corr >= 0.22) txs.push_back(px.period);
        const auto py = estimate_1d_grid_period(t.grow_prof, 28, max_py);
        if (py.ok && py.corr >= 0.22) tys.push_back(py.period);
    }
    if (txs.size() >= std::max<std::size_t>(2u, prep.size() / 5u)) {
        out_tx = median_double(txs, 0.0);
    }
    if (tys.size() >= std::max<std::size_t>(2u, prep.size() / 5u)) {
        out_ty = median_double(tys, 0.0);
    }

    auto lock_1d_phase = [](const std::vector<double>& prof_in, double period, double& out_phi) -> bool {
        const int n = static_cast<int>(prof_in.size());
        if (period <= 16.0 || n < static_cast<int>(std::ceil(period * 0.85))) return false;
        std::vector<double> prof(static_cast<std::size_t>(n), 0.0);
        constexpr int kWin = 12;
        double mean_p = 0.0;
        for (int i = 0; i < n; ++i) {
            const int a = std::max(0, i - kWin);
            const int b = std::min(n - 1, i + kWin);
            double sum = 0.0;
            for (int j = a; j <= b; ++j) sum += prof_in[static_cast<std::size_t>(j)];
            prof[static_cast<std::size_t>(i)] =
                std::max(0.0, prof_in[static_cast<std::size_t>(i)] - sum / static_cast<double>(b - a + 1));
            mean_p += prof[static_cast<std::size_t>(i)];
        }
        mean_p /= static_cast<double>(std::max(1, n));
        if (mean_p <= 1e-4) return false;

        // 3 点平滑后做亚像素梳状积分响应求峰值相位
        std::vector<double> sm(static_cast<std::size_t>(n), 0.0);
        for (int i = 0; i < n; ++i) {
            const double l = prof[static_cast<std::size_t>(std::max(0, i - 1))];
            const double c = prof[static_cast<std::size_t>(i)];
            const double r = prof[static_cast<std::size_t>(std::min(n - 1, i + 1))];
            sm[static_cast<std::size_t>(i)] = 0.25 * l + 0.50 * c + 0.25 * r;
        }
        const int steps = std::max(64, static_cast<int>(std::lround(period * 2.0)));
        std::vector<double> comb(static_cast<std::size_t>(steps), 0.0);
        int best_s = 0;
        double best_v = -1.0;
        double sum_v = 0.0;
        for (int s = 0; s < steps; ++s) {
            const double ph = (static_cast<double>(s) / static_cast<double>(steps)) * period;
            double acc = 0.0;
            int cnt = 0;
            for (double pos = ph; pos < static_cast<double>(n - 1); pos += period) {
                const int i0 = std::clamp(static_cast<int>(std::floor(pos)), 0, n - 2);
                const double f = pos - static_cast<double>(i0);
                acc += (1.0 - f) * sm[static_cast<std::size_t>(i0)] + f * sm[static_cast<std::size_t>(i0 + 1)];
                ++cnt;
            }
            const double val = (cnt > 0) ? (acc / static_cast<double>(cnt)) : 0.0;
            comb[static_cast<std::size_t>(s)] = val;
            sum_v += val;
            if (val > best_v) {
                best_v = val;
                best_s = s;
            }
        }
        const double avg_comb = sum_v / static_cast<double>(steps);
        if (best_v < std::max(18.0, avg_comb * 2.6)) return false;

        const double lv = comb[static_cast<std::size_t>((best_s + steps - 1) % steps)];
        const double cv = comb[static_cast<std::size_t>(best_s)];
        const double rv = comb[static_cast<std::size_t>((best_s + 1) % steps)];
        double sub = 0.0;
        if (lv + rv < 2.0 * cv - 1e-6) {
            sub = std::clamp(0.5 * (lv - rv) / (lv + rv - 2.0 * cv), -0.5, 0.5);
        }
        double phi = ((static_cast<double>(best_s) + sub) / static_cast<double>(steps)) * period;
        phi = std::fmod(phi, period);
        if (phi < 0.0) phi += period;
        out_phi = phi;
        return true;
    };

    for (auto& t : prep) {
        if (out_tx > 16.0) t.has_phi_x = lock_1d_phase(t.gcol_prof, out_tx, t.phi_x);
        if (out_ty > 16.0) t.has_phi_y = lock_1d_phase(t.grow_prof, out_ty, t.phi_y);
    }
}

} // namespace petit::nav::flat_grid_detail
