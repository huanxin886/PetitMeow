#include "patrol_internal.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace petit::patrol_internal {

std::optional<double> compute_deep_sea_line_bearing_deg(const ImageView& raw_deep_mask,
                                                        OceanSide side) {
    if (raw_deep_mask.empty() || raw_deep_mask.channels() != 1 || side == OceanSide::None) {
        return std::nullopt;
    }
    const int w = raw_deep_mask.width();
    const int h = raw_deep_mask.height();
    if (w < 16 || h < 16) {
        return std::nullopt;
    }
    const int y_top = std::clamp(static_cast<int>(h * 0.18), 0, h - 1);
    const int y_mid = std::clamp(static_cast<int>(h * 0.38), y_top + 1, h - 1);
    const int y_bot = std::clamp(static_cast<int>(h * 0.62), y_mid + 1, h - 1);

    double far_x_sum = 0.0, far_y_sum = 0.0;
    int far_cnt = 0;
    double near_x_sum = 0.0, near_y_sum = 0.0;
    int near_cnt = 0;

    for (int y = y_top; y <= y_bot; ++y) {
        const std::uint8_t* row = raw_deep_mask.row(y);
        int run = 0;
        int edge_x = -1;
        if (side == OceanSide::Left) {
            for (int x = 0; x < w; ++x) {
                if (row[x] != 0) {
                    ++run;
                    if (run >= 4) {
                        edge_x = x;
                    }
                } else {
                    run = 0;
                }
            }
        } else {
            for (int x = w - 1; x >= 0; --x) {
                if (row[x] != 0) {
                    ++run;
                    if (run >= 4) {
                        edge_x = x;
                    }
                } else {
                    run = 0;
                }
            }
        }
        if (edge_x < 0) continue;
        if (y < y_mid) {
            far_x_sum += static_cast<double>(edge_x);
            far_y_sum += static_cast<double>(y);
            ++far_cnt;
        } else {
            near_x_sum += static_cast<double>(edge_x);
            near_y_sum += static_cast<double>(y);
            ++near_cnt;
        }
    }
    if (far_cnt < 4 || near_cnt < 4) {
        return std::nullopt;
    }
    const double fx = far_x_sum / static_cast<double>(far_cnt);
    const double fy = far_y_sum / static_cast<double>(far_cnt);
    const double nx = near_x_sum / static_cast<double>(near_cnt);
    const double ny = near_y_sum / static_cast<double>(near_cnt);
    const double dy = ny - fy;
    if (dy < 2.0) {
        return std::nullopt;
    }
    const double dx = fx - nx;
    const double deg = std::atan2(dx, dy) * (180.0 / 3.14159265358979323846);
    return std::clamp(deg, -85.0, 85.0);
}

// R60：纯代码亮度梯度纹理门限（零额外 ONNX 模型）——剔除 coastal_seg.onnx 在夕阳/湿沙滩上产生的低纹理光滑误报，
// 保留具备木板缝/立柱/边缘高梯度纹理的真实木码头与木栈道；受热更新 PierBypassTuningConfig 实时控制。
void filter_pier_mask_by_texture(const ImageView& frame_bgr,
                                 CoastalSceneSegment& sc,
                                 const PierBypassTuningConfig& tuning) {
    if (!tuning.texture_filter_enabled || !sc.used_coastal_seg_onnx ||
        frame_bgr.empty() || frame_bgr.channels() < 3 ||
        sc.pier_mask_small.empty() || sc.pier_mask_small.channels() != 1) {
        return;
    }
    const int mw = sc.pier_mask_small.width();
    const int mh = sc.pier_mask_small.height();
    if (mw < 4 || mh < 4) {
        return;
    }
    const int fw = frame_bgr.width();
    const int fh = frame_bgr.height();
    const int n = mw * mh;

    // 快速检查是否存在非零码头像素，无则零开销返回。
    bool has_any = false;
    for (int y = 0; y < mh && !has_any; ++y) {
        const std::uint8_t* mrow = sc.pier_mask_small.row(y);
        for (int x = 0; x < mw; ++x) {
            if (mrow[x] != 0) {
                has_any = true;
                break;
            }
        }
    }
    if (!has_any) {
        return;
    }

    // 1) 采样与 pier_mask_small 等尺寸的亮度图与海浪白沫/蓝绿水色掩码（320x180），仅耗时 ~0.15ms。
    //    R61：剔除白沫/水色 5x5 邻域假梯度——实测白沫湿沙 clean_g10 跌至 0.068~0.097，而真木码头斜坡/甲板稳居 0.154~0.262。
    std::vector<std::uint8_t> gray(static_cast<std::size_t>(n), 0);
    std::vector<std::uint8_t> bad_raw(static_cast<std::size_t>(n), 0);
    for (int y = 0; y < mh; ++y) {
        const int sy = std::clamp((y * fh) / mh, 0, fh - 1);
        const std::uint8_t* frow = frame_bgr.row(sy);
        const int ch = frame_bgr.channels();
        std::uint8_t* grow = gray.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(mw);
        std::uint8_t* brow = bad_raw.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(mw);
        for (int x = 0; x < mw; ++x) {
            const int sx = std::clamp((x * fw) / mw, 0, fw - 1);
            const std::uint8_t* p = frow + static_cast<std::size_t>(sx) * static_cast<std::size_t>(ch);
            const int b = static_cast<int>(p[0]);
            const int g = static_cast<int>(p[1]);
            const int r = static_cast<int>(p[2]);
            grow[x] = static_cast<std::uint8_t>((29 * b + 150 * g + 77 * r) >> 8);
            const int cmax = std::max(r, std::max(g, b));
            const int cmin = std::min(r, std::min(g, b));
            const bool is_foam = (cmin >= 150 && (cmax - cmin) <= 55);
            // R73：夜晚冷蓝灰木板实测 RGB=[83,90,98](B-R≈15)，严禁再用 B>R+6 把整块夜晚木码头误杀成水面清零；
            // 仅高蓝色差/青绿色差的真实海水才标记为 is_water。
            const bool is_water = (b > r + 28) || (g > r + 22 && b > r + 14);
            brow[x] = (is_foam || is_water) ? 1 : 0;
        }
    }
    // 可分离 5x5 膨胀（水平 r=2 + 垂直 r=2），屏蔽白沫/水岸边缘的高对比度假梯度。
    std::vector<std::uint8_t> bad_h(static_cast<std::size_t>(n), 0);
    for (int y = 0; y < mh; ++y) {
        const std::uint8_t* src = bad_raw.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(mw);
        std::uint8_t* dst = bad_h.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(mw);
        for (int x = 0; x < mw; ++x) {
            const int x0 = std::max(0, x - 2);
            const int x1 = std::min(mw - 1, x + 2);
            std::uint8_t v = 0;
            for (int xx = x0; xx <= x1; ++xx) {
                if (src[xx] != 0) {
                    v = 1;
                    break;
                }
            }
            dst[x] = v;
        }
    }
    std::vector<std::uint8_t> bad_dil(static_cast<std::size_t>(n), 0);
    for (int y = 0; y < mh; ++y) {
        const int y0 = std::max(0, y - 2);
        const int y1 = std::min(mh - 1, y + 2);
        std::uint8_t* dst = bad_dil.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(mw);
        for (int x = 0; x < mw; ++x) {
            std::uint8_t v = 0;
            for (int yy = y0; yy <= y1; ++yy) {
                if (bad_h[static_cast<std::size_t>(yy) * static_cast<std::size_t>(mw) + static_cast<std::size_t>(x)] != 0) {
                    v = 1;
                    break;
                }
            }
            dst[x] = v;
        }
    }

    // 2) 计算 4-连通域内高梯度像素（|dx| + |dy| >= texture_grad_thr）占比与 720p 面积。
    const double area_scale_720 = (1280.0 / static_cast<double>(mw)) * (720.0 / static_cast<double>(mh));
    const int grad_thr = std::clamp(tuning.texture_grad_thr, 2, 60);
    const double min_grad_ratio = std::clamp(tuning.texture_min_grad_ratio, 0.0, 0.80);
    const double min_area_720 = static_cast<double>(std::clamp(tuning.texture_min_comp_area_720, 500, 30000));

    std::vector<std::uint8_t> visited(static_cast<std::size_t>(n), 0);
    std::vector<int> queue;
    std::vector<int> comp;
    queue.reserve(1024);
    comp.reserve(1024);

    for (int y = 0; y < mh; ++y) {
        for (int x = 0; x < mw; ++x) {
            const int idx0 = y * mw + x;
            if (visited[static_cast<std::size_t>(idx0)] != 0 || sc.pier_mask_small.row(y)[x] == 0) {
                continue;
            }
            queue.clear();
            comp.clear();
            visited[static_cast<std::size_t>(idx0)] = 1;
            queue.push_back(idx0);
            int high_grad_px = 0;
            for (std::size_t qi = 0; qi < queue.size(); ++qi) {
                const int idx = queue[qi];
                comp.push_back(idx);
                const int cy = idx / mw;
                const int cx = idx % mw;
                const int g_val = static_cast<int>(gray[static_cast<std::size_t>(idx)]);
                const int dx = (cx > 0) ? std::abs(g_val - static_cast<int>(gray[static_cast<std::size_t>(idx - 1)])) : 0;
                const int dy = (cy > 0) ? std::abs(g_val - static_cast<int>(gray[static_cast<std::size_t>(idx - mw)])) : 0;
                if (bad_dil[static_cast<std::size_t>(idx)] == 0 && (dx + dy >= grad_thr)) {
                    ++high_grad_px;
                }
                constexpr int kDx[4] = {-1, 1, 0, 0};
                constexpr int kDy[4] = {0, 0, -1, 1};
                for (int d = 0; d < 4; ++d) {
                    const int nx = cx + kDx[d];
                    const int ny = cy + kDy[d];
                    if (nx < 0 || nx >= mw || ny < 0 || ny >= mh) continue;
                    const int nidx = ny * mw + nx;
                    if (visited[static_cast<std::size_t>(nidx)] == 0 && sc.pier_mask_small.row(ny)[nx] != 0) {
                        visited[static_cast<std::size_t>(nidx)] = 1;
                        queue.push_back(nidx);
                    }
                }
            }
            const double comp_area_720 = static_cast<double>(comp.size()) * area_scale_720;
            const double grad_ratio = comp.empty() ? 0.0 : (static_cast<double>(high_grad_px) / static_cast<double>(comp.size()));
            if (comp_area_720 < min_area_720 || grad_ratio < min_grad_ratio) {
                for (int idx : comp) {
                    sc.pier_mask_small.row(idx / mw)[idx % mw] = 0;
                }
            }
        }
    }
}

double compute_surf_aware_shore_dist_px(const ImageView& frame_bgr,
                                        const ImageView& ocean_mask,
                                        const ImageView& pier_mask,
                                        const CoordMapper* mapper,
                                        double fallback_dist_px) {
    if (ocean_mask.empty() || ocean_mask.channels() != 1 ||
        frame_bgr.empty() || frame_bgr.channels() < 3) {
        return fallback_dist_px;
    }
    const int w = ocean_mask.width();
    const int h = ocean_mask.height();
    const double scale_x = static_cast<double>(w) / 1280.0;
    const double scale_y = static_cast<double>(h) / 720.0;
    const double scale = 0.5 * (scale_x + scale_y);
    if (w < 16 || h < 16 || scale <= 1e-6) {
        return fallback_dist_px;
    }

    // 仅保留有效海洋主连通域作为扩张种子，防止内陆零星误检点拉低水岸距。
    const int min_oc_s = std::max(20, static_cast<int>(std::lround(4000.0 * scale * scale)));
    const int n_px = w * h;
    Image ocean_seed(w, h, 1, 0);
    std::vector<std::uint8_t> vis(static_cast<std::size_t>(n_px), 0);
    std::vector<int> comp_pts;
    std::vector<int> bfs_q;
    bfs_q.reserve(static_cast<std::size_t>(n_px / 4));
    constexpr int kDx[8] = {-1, 0, 1, -1, 1, -1, 0, 1};
    constexpr int kDy[8] = {-1, -1, -1, 0, 0, 1, 1, 1};
    int seed_nz = 0;

    for (int y = 0; y < h; ++y) {
        const std::uint8_t* orow = ocean_mask.row(y);
        for (int x = 0; x < w; ++x) {
            const int s = y * w + x;
            if (vis[static_cast<std::size_t>(s)] != 0 || orow[x] == 0) continue;
            comp_pts.clear();
            vis[static_cast<std::size_t>(s)] = 1;
            comp_pts.push_back(s);
            for (std::size_t qi = 0; qi < comp_pts.size(); ++qi) {
                const int idx = comp_pts[qi];
                const int cx = idx % w;
                const int cy = idx / w;
                for (int d = 0; d < 8; ++d) {
                    const int nx = cx + kDx[d];
                    const int ny = cy + kDy[d];
                    if (nx < 0 || nx >= w || ny < 0 || ny >= h) continue;
                    const int nidx = ny * w + nx;
                    if (vis[static_cast<std::size_t>(nidx)] == 0 && ocean_mask.row(ny)[nx] != 0) {
                        vis[static_cast<std::size_t>(nidx)] = 1;
                        comp_pts.push_back(nidx);
                    }
                }
            }
            if (static_cast<int>(comp_pts.size()) >= min_oc_s) {
                for (int idx : comp_pts) {
                    ocean_seed.row(idx / w)[idx % w] = 255;
                    bfs_q.push_back(idx);
                }
                seed_nz += static_cast<int>(comp_pts.size());
            }
        }
    }

    constexpr double kMinOceanRatio = 15000.0 / (1280.0 * 720.0);
    if (seed_nz <= 0 || static_cast<double>(seed_nz) < kMinOceanRatio * static_cast<double>(n_px)) {
        return fallback_dist_px;
    }

    const Image bgr24 = to_bgr24(frame_bgr);
    if (bgr24.empty()) {
        return fallback_dist_px;
    }
    const Image bgr_s = (bgr24.width() == w && bgr24.height() == h)
                            ? bgr24.clone()
                            : resize(bgr24.view(), w, h, InterpMode::Area);
    const Image hsv_s = bgr_to_hsv(bgr_s.view());
    const Image hud_valid = build_hud_valid_mask_small(w, h, /*bazaar_layout=*/false, mapper);
    const std::vector<float> dist_to_seed = compute_edt_l2(ocean_seed.view());
    if (dist_to_seed.size() != static_cast<std::size_t>(n_px)) {
        return fallback_dist_px;
    }

    // 0.18*w（320x180 约 57.6px，等效 720p ~230px）覆盖晴天宽白浪与青绿浅水带，且严格要求与海面 8-连通。
    const float max_near_dist = 0.18f * static_cast<float>(w);
    const int ground_y0 = std::clamp(static_cast<int>(std::lround(h * 0.30)), 0, std::max(0, h - 1));
    int far_ground_total = 0;
    int far_ground_white = 0;

    Image surf_white(w, h, 1, 0);
    Image shallow_aqua(w, h, 1, 0);
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* vr = hud_valid.row(y);
        const std::uint8_t* br = bgr_s.row(y);
        const std::uint8_t* hr = hsv_s.row(y);
        const float* dr = dist_to_seed.data() + static_cast<std::size_t>(y * w);
        std::uint8_t* wr = surf_white.row(y);
        std::uint8_t* ar = shallow_aqua.row(y);
        for (int x = 0; x < w; ++x) {
            if (vr[x] == 0) continue;
            const int b = br[x * 3 + 0];
            const int g = br[x * 3 + 1];
            const int r = br[x * 3 + 2];
            const int hh = hr[x * 3 + 0];
            const int s = hr[x * 3 + 1];
            const int v = hr[x * 3 + 2];
            const bool bright_white_surf =
                (v >= 175 && r >= 120 && (b - r) >= -10 && (g - r) >= -5 && (b - g) >= -18);
            // 叠加在浅青水上的浪花（G 略高于 B，仍保持冷中性 B>=R+2、低饱和 S<=95，排除暖沙滩与草地）。
            const bool aqua_foam_surf =
                (v >= 165 && r >= 125 && (b - r) >= 2 && (g - r) >= 12 && s <= 95);
            const bool night_cool_surf =
                (v >= 132 && b >= 120 && r >= 55 && (b - r) >= 18 && (b - g) >= -4 && (g - r) >= -6);
            const bool is_white_surf = bright_white_surf || aqua_foam_surf || night_cool_surf;
            // 与深海相连的日间青绿/浅青水带：B-R>=6 彻底排除 R>B 的内陆草地与暖沙滩，V>=115 排除暗岩阴影。
            const bool is_shallow_aqua =
                (hh >= 62 && hh <= 105 && s >= 70 && v >= 115 &&
                 (b - r) >= 6 && (g - r) >= 35 && r * 100 <= g * 65);
            if (dr[x] <= max_near_dist) {
                if (is_white_surf) wr[x] = 255;
                if (is_shallow_aqua) ar[x] = 255;
            } else if (y >= ground_y0) {
                ++far_ground_total;
                if (is_white_surf) ++far_ground_white;
            }
        }
    }

    const bool snowy_bg =
        (far_ground_total > 0 &&
         static_cast<double>(far_ground_white) >= 0.16 * static_cast<double>(far_ground_total));

    Image cand(w, h, 1, 0);
    int cand_cnt = 0;
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* wr = surf_white.row(y);
        const std::uint8_t* ar = shallow_aqua.row(y);
        std::uint8_t* cr = cand.row(y);
        for (int x = 0; x < w; ++x) {
            if ((!snowy_bg && wr[x] != 0) || ar[x] != 0) {
                cr[x] = 255;
                ++cand_cnt;
            }
        }
    }
    if (cand_cnt <= 0) {
        return fallback_dist_px;
    }

    const bool has_pier = !pier_mask.empty() && pier_mask.channels() == 1;
    Image pier_s;
    if (has_pier) {
        pier_s = (pier_mask.width() == w && pier_mask.height() == h)
                     ? Image::from_view(pier_mask)
                     : resize(pier_mask, w, h, InterpMode::Nearest);
    }
    const int avatar_cx = w / 2;
    const int avatar_cy = static_cast<int>(static_cast<double>(h) * 0.58);
    const int avatar_r = std::max(6, static_cast<int>(static_cast<double>(w) * 0.038));
    const int avatar_r2 = avatar_r * avatar_r;
    auto apply_exclusions = [&](Image& mask) {
        for (int y = 0; y < h; ++y) {
            const std::uint8_t* vr = hud_valid.row(y);
            const std::uint8_t* pr = has_pier ? pier_s.row(y) : nullptr;
            std::uint8_t* mr = mask.row(y);
            for (int x = 0; x < w; ++x) {
                if (vr[x] == 0 || (pr != nullptr && pr[x] != 0)) {
                    mr[x] = 0;
                }
            }
        }
        const int y0 = std::max(0, avatar_cy - avatar_r);
        const int y1 = std::min(h - 1, avatar_cy + avatar_r);
        const int x0 = std::max(0, avatar_cx - avatar_r);
        const int x1 = std::min(w - 1, avatar_cx + avatar_r);
        for (int y = y0; y <= y1; ++y) {
            const int dy = y - avatar_cy;
            std::uint8_t* mr = mask.row(y);
            for (int x = x0; x <= x1; ++x) {
                const int dx = x - avatar_cx;
                if (dx * dx + dy * dy <= avatar_r2) {
                    mr[x] = 0;
                }
            }
        }
    };

    apply_exclusions(cand);
    const Image close_ker = make_ellipse_kernel(3, 3);
    cand = dilate_binary(cand.view(), close_ker.view());
    cand = erode_binary(cand.view(), close_ker.view());
    apply_exclusions(cand);

    // 从 ocean_seed 出发 8-连通扩张，确保仅并入与真实海面物理连通的近岸浪花与浅水带。
    Image ext = std::move(ocean_seed);
    for (std::size_t qi = 0; qi < bfs_q.size(); ++qi) {
        const int idx = bfs_q[qi];
        const int cx = idx % w;
        const int cy = idx / w;
        for (int d = 0; d < 8; ++d) {
            const int nx = cx + kDx[d];
            const int ny = cy + kDy[d];
            if (nx < 0 || nx >= w || ny < 0 || ny >= h) continue;
            if (ext.row(ny)[nx] == 0 && cand.row(ny)[nx] != 0) {
                ext.row(ny)[nx] = 255;
                bfs_q.push_back(ny * w + nx);
            }
        }
    }

    const std::vector<float> ext_dist = compute_edt_l2(ext.view());
    if (ext_dist.size() != static_cast<std::size_t>(n_px)) {
        return fallback_dist_px;
    }
    const int p_ix = std::clamp(static_cast<int>(std::lround(640.0 * scale_x)), 0, w - 1);
    const int p_iy = std::clamp(static_cast<int>(std::lround(420.0 * scale_y)), 0, h - 1);
    const double surf_dist_px =
        static_cast<double>(ext_dist[static_cast<std::size_t>(p_iy * w + p_ix)]) / scale;
    return std::min(fallback_dist_px, surf_dist_px);
}

// 计算 320x180 水域掩膜在 720p 指定近前走廊矩形内的水域像素占比（供巨石端壁检测在黄昏/暗光下复用 ONNX 水侧封堵）。
double compute_corridor_water_ratio(const ImageView& mask_small,
                                    int x0_720,
                                    int x1_720,
                                    int y0_720,
                                    int y1_720) {
    if (mask_small.empty() || mask_small.channels() != 1) return 0.0;
    const int mw = mask_small.width();
    const int mh = mask_small.height();
    const int sx0 = std::clamp(x0_720 * mw / 1280, 0, mw);
    const int sx1 = std::clamp(x1_720 * mw / 1280, sx0, mw);
    const int sy0 = std::clamp(y0_720 * mh / 720, 0, mh);
    const int sy1 = std::clamp(y1_720 * mh / 720, sy0, mh);
    int total = 0;
    int hits = 0;
    for (int y = sy0; y < sy1; ++y) {
        const std::uint8_t* row = mask_small.row(y);
        for (int x = sx0; x < sx1; ++x) {
            ++total;
            if (row[x] != 0) ++hits;
        }
    }
    return (total > 0) ? (static_cast<double>(hits) / static_cast<double>(total)) : 0.0;
}

} // namespace petit::patrol_internal
