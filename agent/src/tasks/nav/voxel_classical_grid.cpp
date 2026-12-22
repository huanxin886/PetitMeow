// 经典体素对象检测主入口与栅格分类阶段：对象像素掩膜、外海核与地形分层、逐格投票、白堤隔断、孤立陆地剪枝与结果组装。
#include "petit/nav/voxel_detector.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

#include "petit/image.hpp"
#include "petit/nav/nav_types.hpp"
#include "petit/nav/route_planner.hpp"
#include "petit/types.hpp"
#include "voxel_detector_internal.hpp"

namespace petit::nav {

Result<VoxelDetectionResult> ClassicalVoxelObjectDetector::detect(const ImageView& pano_bgr,
                                                                  const IslandMeta& meta) const {
    if (pano_bgr.empty()) {
        return Result<VoxelDetectionResult>::failure("ClassicalVoxelObjectDetector: 全景图为空");
    }
    Image bgr_owned;
    ImageView view = pano_bgr;
    if (pano_bgr.channels() != 3) {
        bgr_owned = to_bgr24(pano_bgr);
        view = bgr_owned.view();
    }

    const voxel_detail::ClassicalObjectsStage stage =
        voxel_detail::detect_classical_objects_stage(view, meta, cfg_);
    const int w = view.width();
    const int h = view.height();
    const std::size_t n = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    const double tile_px = stage.tile_px;
    const int gw = stage.gw;
    const int gh = stage.gh;
    const double canopy_px = stage.canopy_px;
    const voxel_detail::ColorField& f = stage.f;
    const std::vector<std::uint8_t>& exterior_ocean_mask = stage.exterior_ocean_mask;
    const std::vector<voxel_detail::TreeCand>& trees = stage.trees;
    const std::vector<voxel_detail::BldgCand>& buildings = stage.buildings;

    // 构建对象像素掩膜（建筑掩膜先于水域检测生成，避免河东青屋被纳入 NarrowRiver 或瀑布生长）。
    std::vector<std::uint8_t> bldg_mask(n, 0);
    std::vector<std::uint8_t> trunk_mask(n, 0);
    std::vector<std::uint8_t> obj_exclude(n, 0);

    auto mark_rect = [&](std::vector<std::uint8_t>& m, int rx0, int ry0, int rx1, int ry1) {
        rx0 = std::clamp(rx0, 0, w);
        rx1 = std::clamp(rx1, 0, w);
        ry0 = std::clamp(ry0, 0, h);
        ry1 = std::clamp(ry1, 0, h);
        for (int y = ry0; y < ry1; ++y) {
            std::fill_n(m.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + rx0,
                        rx1 - rx0, std::uint8_t{1});
        }
    };

    for (const auto& b : buildings) {
        const int x0 = std::max(0, b.bbox.x - 2);
        const int y0 = std::max(0, b.bbox.y - 2);
        const int x1 = std::min(w, b.bbox.right() + 2);
        const int y1 = std::min(h, b.bbox.bottom() + 2);
        const bool has_mask = (b.bbox.w > 0 && b.bbox.h > 0 &&
                               b.local_mask.size() == static_cast<std::size_t>(b.bbox.w) * static_cast<std::size_t>(b.bbox.h));
        // 优先按真实连通域像素掩膜（+2px 膨胀）写入 bldg_mask，绝不把 L/U 形建筑或广场边框的空心外接矩形涂死成实心建筑；
        // 且绝不覆盖环岛外海像素。
        if (has_mask) {
            for (int r = 0; r < b.bbox.h; ++r) {
                const auto moff = static_cast<std::size_t>(r) * static_cast<std::size_t>(b.bbox.w);
                for (int c = 0; c < b.bbox.w; ++c) {
                    if (b.local_mask[moff + static_cast<std::size_t>(c)] == 0) continue;
                    const int py0 = std::max(0, b.bbox.y + r - 2);
                    const int py1 = std::min(h, b.bbox.y + r + 3);
                    const int px0 = std::max(0, b.bbox.x + c - 2);
                    const int px1 = std::min(w, b.bbox.x + c + 3);
                    for (int py = py0; py < py1; ++py) {
                        const auto off = static_cast<std::size_t>(py) * static_cast<std::size_t>(w);
                        for (int px = px0; px < px1; ++px) {
                            const auto idx = off + static_cast<std::size_t>(px);
                            if (exterior_ocean_mask[idx] == 0) {
                                bldg_mask[idx] = 1;
                            }
                        }
                    }
                }
            }
        } else {
            for (int y = y0; y < y1; ++y) {
                const auto off = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
                for (int x = x0; x < x1; ++x) {
                    const auto idx = off + static_cast<std::size_t>(x);
                    if (exterior_ocean_mask[idx] == 0) {
                        bldg_mask[idx] = 1;
                    }
                }
            }
        }
        mark_rect(obj_exclude, x0 - 3, y0 - 4, x1 + 3, y1 + 10);
    }
    const int tile_int = std::max(2, static_cast<int>(std::lround(tile_px)));
    for (const auto& t : trees) {
        mark_rect(obj_exclude,
                  t.bbox.x - 3,
                  t.bbox.y - 2,
                  t.bbox.right() + 3,
                  t.bbox.bottom() + std::max(8, t.bbox.h / 2));
        const int rad = std::max(2, std::min(tile_int, static_cast<int>(std::lround(std::min(t.bbox.w, t.bbox.h) * 0.22))));
        const int ix = static_cast<int>(std::lround(t.trunk_x_px));
        const int iy = static_cast<int>(std::lround(t.trunk_y_px));
        mark_rect(trunk_mask, ix - rad, iy - rad, ix + rad + 1, iy + rad + 1);
    }

    // 地形分层：水域/深海/瀑布/木桥 + 四向相对悬崖 + 窄/宽水与缩颈分离。
    std::vector<std::uint8_t> water_clean, bridge_mask;
    voxel_detail::extract_water_and_bridge(view, f, bldg_mask, exterior_ocean_mask, water_clean, bridge_mask);

    // 基于 EDT 开阔外海核分离真实外海（含浅青海浪带）与内陆河道：
    // 1) 对 exterior_ocean_mask（视画布外侧与球面黑角 f.valid==0 为外海兼容）求距离变换，
    //    仅保留距陆地 >= core_r（约 1.15 格、直径 >72px）的开阔外海核，彻底掐断宽河入海口倒灌进北环河；
    // 2) 从画布四边/外黑角对开阔外海核做 4-连通泛洪，并在 water_clean 内做 <= (core_r + 6) 步 3x3 测地恢复，
    //    完整吸收南/西/东沙滩 2~12px 浅青海浪过渡带，同时绝不跨越哪怕 1px 干陆白堤侵入内陆环河；
    // 3) 若极小合成图外海窄于 core_r 导致外海核为空，平滑退回原 exterior_ocean_mask + 24 步测地扩张。
    std::vector<std::uint8_t> ext_water_mask(n, 0);
    {
        const bool any_ext_ocean = std::any_of(
            exterior_ocean_mask.begin(), exterior_ocean_mask.end(), [](std::uint8_t v) { return v != 0; });
        if (any_ext_ocean) {
            const float core_r = static_cast<float>(std::clamp(tile_px * 0.95, 18.0, 32.0));
            const int pad = static_cast<int>(std::ceil(core_r)) + 2;
            const int pw = w + 2 * pad;
            const int ph = h + 2 * pad;
            std::vector<std::uint8_t> padded(static_cast<std::size_t>(pw) * static_cast<std::size_t>(ph), 1);
            for (int y = 0; y < h; ++y) {
                const auto src_off = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
                const auto dst_off = static_cast<std::size_t>(y + pad) * static_cast<std::size_t>(pw) +
                                     static_cast<std::size_t>(pad);
                for (int x = 0; x < w; ++x) {
                    const std::size_t sidx = src_off + static_cast<std::size_t>(x);
                    padded[dst_off + static_cast<std::size_t>(x)] =
                        (f.valid[sidx] == 0 || exterior_ocean_mask[sidx] != 0) ? std::uint8_t{1} : std::uint8_t{0};
                }
            }
            const std::vector<float> dt = voxel_detail::distance_transform_l2(padded, pw, ph);

            std::vector<std::uint8_t> core_seed(n, 0);
            std::vector<int> q;
            q.reserve(n / 8u);
            for (int y = 0; y < h; ++y) {
                const auto s_off = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
                const auto p_off = static_cast<std::size_t>(y + pad) * static_cast<std::size_t>(pw) +
                                   static_cast<std::size_t>(pad);
                for (int x = 0; x < w; ++x) {
                    const std::size_t idx = s_off + static_cast<std::size_t>(x);
                    if (exterior_ocean_mask[idx] != 0 && water_clean[idx] != 0 &&
                        dt[p_off + static_cast<std::size_t>(x)] >= core_r) {
                        core_seed[idx] = 1;
                    }
                }
            }

            // 仅保留从外缘/球面黑角 4-连通可达的开阔外海核，剔除任何偶发大型内陆湖。
            std::vector<std::uint8_t> core_outer(n, 0);
            for (int y = 0; y < h; ++y) {
                const auto off = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
                for (int x = 0; x < w; ++x) {
                    const std::size_t idx = off + static_cast<std::size_t>(x);
                    if (core_seed[idx] == 0) continue;
                    const bool on_outer =
                        (x == 0 || x + 1 == w || y == 0 || y + 1 == h) ||
                        (x > 0 && f.valid[idx - 1u] == 0) ||
                        (x + 1 < w && f.valid[idx + 1u] == 0) ||
                        (y > 0 && f.valid[idx - static_cast<std::size_t>(w)] == 0) ||
                        (y + 1 < h && f.valid[idx + static_cast<std::size_t>(w)] == 0);
                    if (on_outer) {
                        core_outer[idx] = 1;
                        q.push_back(static_cast<int>(idx));
                    }
                }
            }
            for (std::size_t head = 0; head < q.size(); ++head) {
                const int cur = q[head];
                const int cx = cur % w;
                const int cy = cur / w;
                auto try_push4 = [&](int nx, int ny) {
                    if (nx < 0 || ny < 0 || nx >= w || ny >= h) return;
                    const std::size_t nidx = static_cast<std::size_t>(ny) * static_cast<std::size_t>(w) +
                                             static_cast<std::size_t>(nx);
                    if (core_outer[nidx] == 0 && core_seed[nidx] != 0) {
                        core_outer[nidx] = 1;
                        q.push_back(static_cast<int>(nidx));
                    }
                };
                try_push4(cx - 1, cy);
                try_push4(cx + 1, cy);
                try_push4(cx, cy - 1);
                try_push4(cx, cy + 1);
            }

            std::vector<std::uint8_t> ext_dist(n, 255);
            q.clear();
            const bool have_core = std::any_of(core_outer.begin(), core_outer.end(), [](std::uint8_t v) { return v != 0; });
            const int max_steps = have_core ? std::clamp(static_cast<int>(std::ceil(core_r)) + 16, 32, 56) : 24;
            for (std::size_t i = 0; i < n; ++i) {
                const bool is_seed = have_core ? (core_outer[i] != 0) : (water_clean[i] != 0 && exterior_ocean_mask[i] != 0);
                if (is_seed) {
                    ext_water_mask[i] = 1;
                    ext_dist[i] = 0;
                    q.push_back(static_cast<int>(i));
                }
            }
            for (std::size_t head = 0; head < q.size(); ++head) {
                const int cur = q[head];
                const std::uint8_t d = ext_dist[static_cast<std::size_t>(cur)];
                if (static_cast<int>(d) >= max_steps) continue;
                const int cx = cur % w;
                const int cy = cur / w;
                const std::uint8_t nd = static_cast<std::uint8_t>(d + 1u);
                for (int dy = -1; dy <= 1; ++dy) {
                    const int ny = cy + dy;
                    if (ny < 0 || ny >= h) continue;
                    const auto roff = static_cast<std::size_t>(ny) * static_cast<std::size_t>(w);
                    for (int dx = -1; dx <= 1; ++dx) {
                        if (dx == 0 && dy == 0) continue;
                        const int nx = cx + dx;
                        if (nx < 0 || nx >= w) continue;
                        const std::size_t nidx = roff + static_cast<std::size_t>(nx);
                        if (ext_water_mask[nidx] == 0 && water_clean[nidx] != 0) {
                            ext_water_mask[nidx] = 1;
                            ext_dist[nidx] = nd;
                            q.push_back(static_cast<int>(nidx));
                        }
                    }
                }
            }
        }
    }

    std::vector<std::uint8_t> cliff_exclude(n, 0);
    for (std::size_t i = 0; i < n; ++i) {
        if (obj_exclude[i] != 0 || water_clean[i] != 0 || bridge_mask[i] != 0 || f.valid[i] == 0) {
            cliff_exclude[i] = 1;
        }
    }
    std::vector<std::uint8_t> cliff1_mask, cliff_high_mask;
    voxel_detail::detect_cliffs_relative(f, cliff_exclude, cfg_.single_tier_px, cfg_.cliff_dl_thresh,
                                         cliff1_mask, cliff_high_mask);

    std::vector<std::uint8_t> cliff_all(n, 0);
    for (std::size_t i = 0; i < n; ++i) {
        if (cliff1_mask[i] != 0 || cliff_high_mask[i] != 0) {
            cliff_all[i] = 1;
        }
    }
    // 禾夏内陆宽河/水渠/水潭严禁直跳：23px 树冠尺度下收紧可跳河宽至 13px (dist > 6.5px -> WaterDeep)，
    // 仅极细小溪允许起跳，其余宽河强制归为 WaterDeep(4) 逼迫 A* 绕河头或走木桥。
    const double max_jump_river_px = std::max(
        4.0, 13.0 * (canopy_px / 23.0) * (std::max(0.25, cfg_.max_jump_river_tiles) / 1.5));
    std::vector<std::uint8_t> narrow_water, wide_water;
    voxel_detail::split_narrow_and_wide_water(water_clean, cliff_all, f.valid, f.has_invalid, w, h,
                                              max_jump_river_px, cfg_.single_tier_px, narrow_water, wide_water);

    // 汇总栅格与输出对象清单。
    VoxelDetectionResult res{};
    res.grid.width = gw;
    res.grid.height = gh;
    res.grid.tile_size_px = tile_px;
    const std::size_t grid_n = static_cast<std::size_t>(gw) * static_cast<std::size_t>(gh);
    res.grid.cells.assign(grid_n, static_cast<std::uint8_t>(GridCellKind::Walkable));
    std::vector<double> cell_water_ratio(grid_n, 0.0);
    std::vector<std::uint8_t> cell_has_ww(grid_n, 0);
    std::vector<int> cell_c_ext(grid_n, 0);
    std::vector<int> cell_c_inl(grid_n, 0);
    std::vector<double> cell_non_water_valid_ratio(grid_n, 0.0);

    for (int gy = 0; gy < gh; ++gy) {
        const int py0 = std::clamp(static_cast<int>(std::floor(meta.origin_px_y + gy * tile_px)), 0, h);
        const int py1 = std::clamp(static_cast<int>(std::ceil(meta.origin_px_y + (gy + 1) * tile_px)), 0, h);
        for (int gx = 0; gx < gw; ++gx) {
            const int px0 = std::clamp(static_cast<int>(std::floor(meta.origin_px_x + gx * tile_px)), 0, w);
            const int px1 = std::clamp(static_cast<int>(std::ceil(meta.origin_px_x + (gx + 1) * tile_px)), 0, w);
            int total = 0, c_valid = 0;
            int c_c1 = 0, c_nw = 0, c_ch = 0, c_ww = 0, c_tr = 0, c_bl = 0, c_br = 0;
            int c_ext = 0, c_inl = 0;
            for (int y = py0; y < py1; ++y) {
                const auto off = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
                for (int x = px0; x < px1; ++x) {
                    const auto idx = off + static_cast<std::size_t>(x);
                    ++total;
                    c_valid += f.valid[idx];
                    c_c1 += cliff1_mask[idx];
                    c_nw += narrow_water[idx];
                    c_ch += cliff_high_mask[idx];
                    c_ww += wide_water[idx];
                    c_tr += trunk_mask[idx];
                    c_bl += bldg_mask[idx];
                    c_br += bridge_mask[idx];
                    if (water_clean[idx] != 0) {
                        if (ext_water_mask[idx] != 0) {
                            ++c_ext;
                        } else {
                            ++c_inl;
                        }
                    }
                }
            }
            if (total == 0) {
                continue;
            }
            const double inv_t = 1.0 / static_cast<double>(total);
            const int c_water = c_nw + c_ww;
            const double water_ratio = c_water * inv_t;
            const double ww_ratio = c_ww * inv_t;
            const double non_water_valid_ratio = static_cast<double>(std::max(0, c_valid - c_water)) * inv_t;
            const bool mixed_ext_inl =
                (c_ext * inv_t >= 0.04 && c_inl * inv_t >= 0.04 && non_water_valid_ratio >= 0.08);
            const auto gidx = static_cast<std::size_t>(gy) * static_cast<std::size_t>(gw) +
                              static_cast<std::size_t>(gx);
            cell_water_ratio[gidx] = water_ratio;
            cell_has_ww[gidx] = (c_ww > 0) ? 1u : 0u;
            cell_c_ext[gidx] = c_ext;
            cell_c_inl[gidx] = c_inl;
            cell_non_water_valid_ratio[gidx] = non_water_valid_ratio;

            GridCellKind kind = GridCellKind::Walkable;
            // 水格联合投票防撕裂：只要总水占比 >=0.16 且含主导宽水 (>=0.14 或 c_ww>=c_nw) 即标 WaterDeep；
            // 非桥格同时含外海与内陆水（各自 >=4%）说明横跨极窄海堤/沙坝，强制标 CliffHigh 斩断粘连；
            // 木桥最后写入确保打通宽河跨桥通道。
            if (c_c1 * inv_t >= 0.20) kind = GridCellKind::Cliff1;
            if (c_ch * inv_t >= 0.25) kind = GridCellKind::CliffHigh;
            if (water_ratio >= 0.16) {
                kind = (ww_ratio >= 0.14 || c_ww >= c_nw) ? GridCellKind::WaterDeep : GridCellKind::NarrowRiver;
            }
            if (c_tr * inv_t >= 0.22) kind = GridCellKind::Trunk;
            if (c_bl * inv_t >= 0.22) kind = GridCellKind::Building;
            if (mixed_ext_inl && kind != GridCellKind::Building) kind = GridCellKind::CliffHigh;
            if (c_br * inv_t >= 0.14 && c_br >= 24) kind = GridCellKind::Bridge;
            if (f.has_invalid && c_valid * inv_t < 0.45) kind = GridCellKind::Blocked;
            res.grid.set(gx, gy, kind);
        }
    }

    // 宽河边缘格补全：紧邻 WaterDeep 且格内含明显宽水边缘的非木桥/非建筑格升级为 WaterDeep，堵死沿河钻缝。
    std::vector<std::pair<int, int>> promote_deep;
    for (int gy = 0; gy < gh; ++gy) {
        for (int gx = 0; gx < gw; ++gx) {
            const auto k = res.grid.get(gx, gy);
            if (k != GridCellKind::Walkable && k != GridCellKind::NarrowRiver) continue;
            const auto gidx = static_cast<std::size_t>(gy) * static_cast<std::size_t>(gw) +
                              static_cast<std::size_t>(gx);
            if (cell_has_ww[gidx] == 0 || cell_water_ratio[gidx] < 0.12) continue;
            const bool adj_deep =
                (gx > 0 && res.grid.get(gx - 1, gy) == GridCellKind::WaterDeep) ||
                (gx + 1 < gw && res.grid.get(gx + 1, gy) == GridCellKind::WaterDeep) ||
                (gy > 0 && res.grid.get(gx, gy - 1) == GridCellKind::WaterDeep) ||
                (gy + 1 < gh && res.grid.get(gx, gy + 1) == GridCellKind::WaterDeep);
            if (adj_deep) {
                promote_deep.emplace_back(gx, gy);
            }
        }
    }
    for (const auto& [gx, gy] : promote_deep) {
        res.grid.set(gx, gy, GridCellKind::WaterDeep);
    }

    // 外海-内河白堤防粘连二遍隔断：记录每个 WaterDeep 格主导归属（外海 vs 内河），
    // 若含非水有效像素 (>=10%) 且同时 4-邻接外海与内河（或自身为内河格且 4-邻接外海），降格为 CliffHigh 彻底隔断。
    std::vector<std::uint8_t> is_ext_deep(grid_n, 0);
    std::vector<std::uint8_t> is_inl_deep(grid_n, 0);
    for (int gy = 0; gy < gh; ++gy) {
        for (int gx = 0; gx < gw; ++gx) {
            if (res.grid.get(gx, gy) != GridCellKind::WaterDeep) continue;
            const auto gidx = static_cast<std::size_t>(gy) * static_cast<std::size_t>(gw) +
                              static_cast<std::size_t>(gx);
            if (cell_c_ext[gidx] > 0 && cell_c_ext[gidx] >= cell_c_inl[gidx]) {
                is_ext_deep[gidx] = 1;
            } else if (cell_c_inl[gidx] > 0) {
                is_inl_deep[gidx] = 1;
            }
        }
    }
    auto has_adj4_mask = [&](int gx, int gy, const std::vector<std::uint8_t>& mask) -> bool {
        static constexpr int kDx4[4] = {-1, 1, 0, 0};
        static constexpr int kDy4[4] = {0, 0, -1, 1};
        for (int d = 0; d < 4; ++d) {
            const int nx = gx + kDx4[d];
            const int ny = gy + kDy4[d];
            if (nx >= 0 && nx < gw && ny >= 0 && ny < gh) {
                if (mask[static_cast<std::size_t>(ny) * static_cast<std::size_t>(gw) +
                         static_cast<std::size_t>(nx)] != 0) {
                    return true;
                }
            }
        }
        return false;
    };
    std::vector<std::pair<int, int>> levee_cuts;
    for (int gy = 0; gy < gh; ++gy) {
        for (int gx = 0; gx < gw; ++gx) {
            if (res.grid.get(gx, gy) != GridCellKind::WaterDeep) continue;
            const auto gidx = static_cast<std::size_t>(gy) * static_cast<std::size_t>(gw) +
                              static_cast<std::size_t>(gx);
            if (cell_non_water_valid_ratio[gidx] < 0.10) continue;
            const bool adj_ext = has_adj4_mask(gx, gy, is_ext_deep);
            const bool adj_inl = has_adj4_mask(gx, gy, is_inl_deep);
            if ((adj_ext && adj_inl) || (is_inl_deep[gidx] != 0 && adj_ext)) {
                levee_cuts.emplace_back(gx, gy);
            }
        }
    }
    for (const auto& [gx, gy] : levee_cuts) {
        const auto gidx = static_cast<std::size_t>(gy) * static_cast<std::size_t>(gw) +
                          static_cast<std::size_t>(gx);
        res.grid.set(gx, gy, GridCellKind::CliffHigh);
        is_ext_deep[gidx] = 0;
        is_inl_deep[gidx] = 0;
    }
    // 兜底：若整条白堤落在紧贴纯内河格的外海主导格内（例如外海侧触及图像顶边无外海邻格），切掉该含堤外海格防粘连。
    std::vector<std::pair<int, int>> ext_levee_cuts;
    for (int gy = 0; gy < gh; ++gy) {
        for (int gx = 0; gx < gw; ++gx) {
            const auto gidx = static_cast<std::size_t>(gy) * static_cast<std::size_t>(gw) +
                              static_cast<std::size_t>(gx);
            if (is_ext_deep[gidx] == 0 || cell_non_water_valid_ratio[gidx] < 0.10) continue;
            if (has_adj4_mask(gx, gy, is_inl_deep)) {
                ext_levee_cuts.emplace_back(gx, gy);
            }
        }
    }
    for (const auto& [gx, gy] : ext_levee_cuts) {
        res.grid.set(gx, gy, GridCellKind::CliffHigh);
    }

    // 未开放外环孤立陆地拓扑剪枝（非硬编码坐标）：
    // 对全部可通行格做 4-连通分量分析；当主岛分量 >= 64 格时，被宽河/高崖与主岛彻底隔断、
    // 无跨河木桥且紧贴深水/高崖的小孤立狭带（如禾夏尚未开新图时的北环河以北外缘）自动标为 Blocked；
    // 后续游戏推进解锁新海滩并与主岛连通后，重扫建图即自动并入主岛恢复 Walkable。
    {
        std::vector<std::uint8_t> comp_vis(grid_n, 0);
        struct WalkComp {
            std::vector<std::size_t> cells;
            bool has_bridge = false;
            bool touches_water_or_cliff = false;
        };
        std::vector<WalkComp> comps;
        std::vector<int> bfs_q;
        bfs_q.reserve(grid_n / 4u);
        static constexpr int kDx4[4] = {-1, 1, 0, 0};
        static constexpr int kDy4[4] = {0, 0, -1, 1};

        for (int gy = 0; gy < gh; ++gy) {
            for (int gx = 0; gx < gw; ++gx) {
                const std::size_t sidx = static_cast<std::size_t>(gy) * static_cast<std::size_t>(gw) +
                                         static_cast<std::size_t>(gx);
                if (comp_vis[sidx] != 0 || !cell_is_walkable(res.grid.get(gx, gy))) continue;
                WalkComp comp{};
                bfs_q.clear();
                comp_vis[sidx] = 1;
                bfs_q.push_back(static_cast<int>(sidx));
                for (std::size_t head = 0; head < bfs_q.size(); ++head) {
                    const int cur = bfs_q[head];
                    const int cx = cur % gw;
                    const int cy = cur / gw;
                    comp.cells.push_back(static_cast<std::size_t>(cur));
                    if (res.grid.get(cx, cy) == GridCellKind::Bridge) {
                        comp.has_bridge = true;
                    }
                    for (int d = 0; d < 4; ++d) {
                        const int nx = cx + kDx4[d];
                        const int ny = cy + kDy4[d];
                        if (nx < 0 || nx >= gw || ny < 0 || ny >= gh) continue;
                        const GridCellKind nk = res.grid.get(nx, ny);
                        if (nk == GridCellKind::WaterDeep || nk == GridCellKind::CliffHigh) {
                            comp.touches_water_or_cliff = true;
                        }
                        const std::size_t nidx = static_cast<std::size_t>(ny) * static_cast<std::size_t>(gw) +
                                                 static_cast<std::size_t>(nx);
                        if (comp_vis[nidx] == 0 && cell_is_walkable(nk)) {
                            comp_vis[nidx] = 1;
                            bfs_q.push_back(static_cast<int>(nidx));
                        }
                    }
                }
                comps.push_back(std::move(comp));
            }
        }

        std::size_t main_size = 0;
        for (const auto& c : comps) {
            main_size = std::max(main_size, c.cells.size());
        }
        if (main_size >= 64u) {
            const std::size_t max_isolated = std::max<std::size_t>(36u, main_size / 5u);
            for (const auto& c : comps) {
                if (c.cells.size() >= main_size || c.cells.size() >= max_isolated) continue;
                if (c.has_bridge || !c.touches_water_or_cliff) continue;
                for (std::size_t idx : c.cells) {
                    const int gx = static_cast<int>(idx % static_cast<std::size_t>(gw));
                    const int gy = static_cast<int>(idx / static_cast<std::size_t>(gw));
                    res.grid.set(gx, gy, GridCellKind::Blocked);
                }
            }
        }
    }

    int tree_seq = 1;
    for (const auto& t : trees) {
        MapObject obj{};
        obj.id = voxel_detail::format_id("tree", tree_seq++);
        obj.species = t.is_fruit ? "fruit" : "plain";
        obj.has_fruit_now = t.is_fruit;
        const Vec2d t_center = meta.px_to_tile(t.x_px, t.y_px);
        const Vec2d t_trunk = meta.px_to_tile(t.trunk_x_px, t.trunk_y_px);
        obj.x = t_center.x;
        obj.y = t_center.y;
        obj.trunk_x = t_trunk.x;
        obj.trunk_y = t_trunk.y;
        obj.approach_x = t_trunk.x;
        obj.approach_y = std::min(static_cast<double>(gh) - 0.5, t_trunk.y + 1.0);
        obj.face_yaw_deg = 0.0;
        obj.dot_count = t.dot_count;
        obj.confidence = t.confidence;
        obj.detector = name();
        obj.bbox_px = t.bbox;
        res.objects.push_back(std::move(obj));

        const int tgx = std::clamp(static_cast<int>(std::floor(t_trunk.x)), 0, gw - 1);
        const int tgy = std::clamp(static_cast<int>(std::floor(t_trunk.y)), 0, gh - 1);
        if (res.grid.get(tgx, tgy) == GridCellKind::Walkable) {
            res.grid.set(tgx, tgy, GridCellKind::Trunk);
        }
    }

    int bldg_seq = 1;
    for (const auto& b : buildings) {
        MapObject obj{};
        obj.id = voxel_detail::format_id("bldg", bldg_seq++);
        obj.species = "building";
        obj.has_fruit_now = false;
        const Vec2d txy = meta.px_to_tile(b.x_px, b.y_px);
        obj.x = txy.x;
        obj.y = txy.y;
        obj.trunk_x = txy.x;
        obj.trunk_y = txy.y;
        obj.approach_x = txy.x;
        obj.approach_y = txy.y;
        obj.confidence = b.confidence;
        obj.detector = name();
        obj.bbox_px = b.bbox;
        res.objects.push_back(std::move(obj));
    }

    apply_hazard_soft_buffer(res.grid);
    return Result<VoxelDetectionResult>::success(std::move(res));
}

} // namespace petit::nav
