// 平面网格拼接主入口编排器：串联裁剪去梯形、相位锁配准、全局 Huber IRLS 束平差、明暗场补偿、多频段合成与区块网格拉正。
#include "petit/nav/flat_grid_stitch.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <map>
#include <utility>
#include <vector>

#include "flat_grid_stitch_internal.hpp"
#include "petit/image.hpp"
#include "petit/nav/homography_stitch.hpp"
#include "petit/nav/spherical_stitch.hpp"
#include "petit/types.hpp"

namespace petit::nav {

using namespace flat_grid_detail;

Result<FlatGridStitchOutput> stitch_flat_grid_rows(const std::vector<StitchTileInput>& tiles,
                                                   const FlatGridStitchConfig& cfg) {
    if (tiles.empty()) {
        return Result<FlatGridStitchOutput>::failure("平面网格拼接失败：输入瓦片为空");
    }
    for (const auto& t : tiles) {
        if (t.bgr.empty()) {
            return Result<FlatGridStitchOutput>::failure("平面网格拼接失败：存在空图像瓦片");
        }
    }

    bool has_real_map_ui = false;
    std::vector<Image> cropped_bgrs;
    std::vector<std::vector<std::uint8_t>> local_pmasks;
    std::vector<std::vector<std::uint8_t>> local_hud_masks;
    cropped_bgrs.reserve(tiles.size());
    local_pmasks.reserve(tiles.size());
    local_hud_masks.reserve(tiles.size());

    for (std::size_t ti = 0; ti < tiles.size(); ++ti) {
        const auto& t = tiles[ti];
        Image bgr_full = (t.bgr.channels() == 3) ? t.bgr : to_bgr24(t.bgr.view());
        if (ti == 0 && cfg.apply_safe_crop) {
            has_real_map_ui = (detect_region_load_switch(bgr_full.view(), nullptr) != RegionLoadSwitchState::NotFound);
        }
        const Rect crop = cfg.apply_safe_crop
                              ? cfg.crop_spec.resolve_crop(bgr_full.view())
                              : Rect{0, 0, bgr_full.width(), bgr_full.height()};
        cropped_bgrs.push_back(bgr_full.crop(crop));

        const std::size_t cn = static_cast<std::size_t>(crop.w) * static_cast<std::size_t>(crop.h);
        std::vector<std::uint8_t> pmask_u8(cn, 0);
        if (t.player_mask_rect.has_value()) {
            const Rect pm_global = t.player_mask_rect->clamped(bgr_full.width(), bgr_full.height());
            const int ix0 = std::max(crop.x, pm_global.x) - crop.x;
            const int iy0 = std::max(crop.y, pm_global.y) - crop.y;
            const int ix1 = std::min(crop.right(), pm_global.right()) - crop.x;
            const int iy1 = std::min(crop.bottom(), pm_global.bottom()) - crop.y;
            for (int y = iy0; y < iy1; ++y) {
                std::uint8_t* mr = pmask_u8.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(crop.w);
                for (int x = ix0; x < ix1; ++x) mr[x] = 1;
            }
        }
        local_pmasks.push_back(std::move(pmask_u8));

        if (cfg.apply_safe_crop && has_real_map_ui) {
            local_hud_masks.push_back(build_real_map_hud_mask_in_crop(bgr_full.view(), crop));
        } else {
            local_hud_masks.emplace_back();
        }
    }

    const int raw_tw = cropped_bgrs[0].width();
    const int raw_th = cropped_bgrs[0].height();
    for (const auto& cb : cropped_bgrs) {
        if (cb.width() != raw_tw || cb.height() != raw_th) {
            return Result<FlatGridStitchOutput>::failure("平面网格拼接失败：瓦片裁剪尺寸不一致");
        }
    }

    MapGridProjection projection{raw_tw, raw_th, 0.5 * (raw_tw - 1)};
    if (cfg.rectify_chunk_grid && cropped_bgrs.size() >= 2u) {
        unwarp_cropped_tiles_keystone(projection, cropped_bgrs, local_pmasks, local_hud_masks);
    }

    std::vector<PreparedFlatTile> prep;
    prep.reserve(tiles.size());
    for (std::size_t i = 0; i < tiles.size(); ++i) {
        prep.push_back(build_prepared_tile_from_cropped(
            std::move(cropped_bgrs[i]), tiles[i].grid_row, tiles[i].grid_col,
            std::move(local_pmasks[i]), std::move(local_hud_masks[i])));
    }

    const int tw = prep[0].p1.w;
    const int th = prep[0].p1.h;

    if (prep.size() == 1u) {
        FlatGridStitchOutput out{};
        Image pano = prep[0].bgr.clone();
        Image raw_valid(tw, th, PixelFormat::Gray8, 0);
        for (int y = 0; y < th; ++y) {
            std::uint8_t* pr = pano.row(y);
            std::uint8_t* vr = raw_valid.row(y);
            const std::size_t roff = static_cast<std::size_t>(y) * static_cast<std::size_t>(tw);
            for (int x = 0; x < tw; ++x) {
                if (prep[0].compose_valid[roff + static_cast<std::size_t>(x)] != 0) {
                    vr[x] = 255;
                } else {
                    pr[x * 3 + 0] = 0;
                    pr[x * 3 + 1] = 0;
                    pr[x * 3 + 2] = 0;
                }
            }
        }
        if (cfg.repair_black_holes) {
            pano = repair_pano_black_holes(pano.view());
            pano = fill_pano_exterior_black_margins(pano.view());
        }
        out.unrectified_pano_bgr = pano.clone();
        out.unrectified_valid_mask = std::move(raw_valid);
        if (cfg.rectify_chunk_grid) {
            out.chunk_grid = rectify_pano_by_chunk_grid(pano.view(), cfg.default_tile_size_px);
            pano = std::move(out.chunk_grid.rectified_bgr);
        }
        out.stitch.panorama_bgr = std::move(pano);
        out.stitch.tile_origins_px = {{0.0, 0.0}};
        out.stitch.mean_pair_ncc = 1.0;
        out.stitch.min_pair_ncc = 1.0;
        out.stitch.stitched_count = 1;
        return Result<FlatGridStitchOutput>::success(std::move(out));
    }

    // 始终估计 16x16 绿色区块网格线周期 (tile_tx, tile_ty) 与单瓦片 1D 绿线相位 (phi_x, phi_y)，
    // 使无纹理中央白色广场在 cfg.rectify_chunk_grid=false/true 下均获亚像素相位锁。
    double tile_tx = 0.0, tile_ty = 0.0;
    estimate_tiles_green_grid_phases(prep, tile_tx, tile_ty);

    // 按 grid_row 分组，每行内部按 grid_col 升序排列（同格重复抓拍保留最新一帧）。
    std::map<int, std::map<int, int>> row_col_map;
    for (std::size_t i = 0; i < prep.size(); ++i) {
        row_col_map[prep[i].grid_row][prep[i].grid_col] = static_cast<int>(i);
    }

    // =========================================================================
    // Phase 1：9 补丁纹理加权投票 + 16x16 绿网格 1D 相位一致性评估（覆盖 0.68*tw 搜索域）。
    // =========================================================================
    struct HEdgeInfo {
        int ia = 0;
        int ib = 0;
        double dx = 0.0;
        double dy = 0.0;
        double ncc = 0.0;
        bool bidir_ok = false;
        bool phase_locked = false;
        bool valid = false;
    };
    std::map<std::pair<int, int>, HEdgeInfo> h_edges;
    std::vector<double> h_dxs_hi, h_dxs_all;
    const int max_h_search = std::max(48, static_cast<int>(std::lround(tw * 0.68)));

    for (const auto& [r, cols] : row_col_map) {
        std::vector<int> idxs;
        idxs.reserve(cols.size());
        for (const auto& [c, idx] : cols) idxs.push_back(idx);
        for (std::size_t k = 0; k + 1 < idxs.size(); ++k) {
            const int ia = idxs[k];
            const int ib = idxs[k + 1];
            const auto& ta = prep[static_cast<std::size_t>(ia)];
            const auto& tb = prep[static_cast<std::size_t>(ib)];

            double dx = 0.0, dy = 0.0, ncc = 0.0;
            bool bidir_ok = false;
            bool got = false;

            double dx9 = 0.0, dy9 = 0.0, sc9 = 0.0;
            const bool ok9 = measure_9patch_coarse_to_fine(
                ta, tb, -3, max_h_search, -cfg.max_perp_drift_px, cfg.max_perp_drift_px,
                cfg.min_pair_ncc, dx9, dy9, sc9);
            double dxb = 0.0, dyb = 0.0, scb = 0.0;
            bool bidir_b = false;
            const bool okb = match_horizontal_pair(
                ta, tb, cfg.max_perp_drift_px, cfg.min_pair_ncc, dxb, dyb, scb, bidir_b);

            if (ok9 && okb) {
                if (std::hypot(dx9 - dxb, dy9 - dyb) <= 6.5) {
                    const double w9 = std::max(0.05, sc9 * sc9);
                    const double wb = std::max(0.05, scb * scb);
                    dx = (w9 * dx9 + wb * dxb) / (w9 + wb);
                    dy = (w9 * dy9 + wb * dyb) / (w9 + wb);
                    ncc = std::max(sc9, scb);
                    bidir_ok = true;
                    got = true;
                } else if (tile_tx > 16.0 && ta.has_phi_x && tb.has_phi_x &&
                           !(ta.is_pure_ocean && tb.is_pure_ocean)) {
                    const double target_mod = ta.phi_x - tb.phi_x;
                    const double err9 = std::abs(wrap_signed_period(dx9 - target_mod, tile_tx));
                    const double errb = std::abs(wrap_signed_period(dxb - target_mod, tile_tx));
                    if (err9 + 4.0 < errb) {
                        dx = dx9;
                        dy = dy9;
                        ncc = sc9;
                        bidir_ok = (sc9 >= 0.48);
                        got = true;
                    } else if (errb + 4.0 < err9) {
                        dx = dxb;
                        dy = dyb;
                        ncc = scb;
                        bidir_ok = bidir_b;
                        got = true;
                    } else if (sc9 >= scb) {
                        dx = dx9;
                        dy = dy9;
                        ncc = sc9;
                        bidir_ok = (sc9 >= 0.48);
                        got = true;
                    } else {
                        dx = dxb;
                        dy = dyb;
                        ncc = scb;
                        bidir_ok = bidir_b;
                        got = true;
                    }
                } else if (sc9 >= scb - 0.04) {
                    dx = dx9;
                    dy = dy9;
                    ncc = sc9;
                    bidir_ok = (sc9 >= 0.48);
                    got = true;
                } else {
                    dx = dxb;
                    dy = dyb;
                    ncc = scb;
                    bidir_ok = bidir_b;
                    got = true;
                }
            } else if (ok9) {
                dx = dx9;
                dy = dy9;
                ncc = sc9;
                bidir_ok = (sc9 >= 0.48);
                got = true;
            } else if (okb) {
                dx = dxb;
                dy = dyb;
                ncc = scb;
                bidir_ok = bidir_b;
                got = true;
            }

            if (got) {
                const bool both_ocean = ta.is_pure_ocean && tb.is_pure_ocean;
                const bool phase_ok = both_ocean ||
                                      !(tile_tx > 16.0 && ta.has_phi_x && tb.has_phi_x) ||
                                      std::abs(wrap_signed_period(dx - (ta.phi_x - tb.phi_x), tile_tx)) <=
                                          std::max(10.0, tile_tx * 0.055);
                h_edges[{ia, ib}] = {ia, ib, dx, dy, ncc, bidir_ok, phase_ok, true};
                if (dx > 20.0 && phase_ok && !both_ocean) {
                    h_dxs_all.push_back(dx);
                    const bool is_interior = (k > 0) && (k + 2 < idxs.size());
                    if ((bidir_ok || sc9 >= 0.52) && ncc >= 0.48 && (is_interior || idxs.size() <= 3u)) {
                        h_dxs_hi.push_back(dx);
                    }
                }
            }
        }
    }

    // 过滤最北/最南端纯外海无陆地边缘行（对齐 bundle_stitcher.py：整行全为纯深海瓦片时如 r=0 #42..#46 直接剔除，避免纯海伪绿线扭曲画布）。
    auto is_unanchored_pure_ocean_row = [&](const std::map<int, int>& cols) -> bool {
        if (cols.empty()) return true;
        for (const auto& [c, idx] : cols) {
            if (!prep[static_cast<std::size_t>(idx)].is_pure_ocean) return false;
        }
        return true;
    };
    std::vector<std::pair<int, std::vector<int>>> dropped_ocean_rows;
    while (row_col_map.size() >= 3u && is_unanchored_pure_ocean_row(row_col_map.begin()->second)) {
        std::vector<int> idxs;
        for (const auto& [c, idx] : row_col_map.begin()->second) idxs.push_back(idx);
        dropped_ocean_rows.emplace_back(-1, std::move(idxs));
        row_col_map.erase(row_col_map.begin());
    }
    while (row_col_map.size() >= 3u && is_unanchored_pure_ocean_row(std::prev(row_col_map.end())->second)) {
        auto last_it = std::prev(row_col_map.end());
        std::vector<int> idxs;
        for (const auto& [c, idx] : last_it->second) idxs.push_back(idx);
        dropped_ocean_rows.emplace_back(+1, std::move(idxs));
        row_col_map.erase(last_it);
    }

    const double med_dx = median_double(h_dxs_hi.size() >= 2u ? h_dxs_hi : h_dxs_all, tw * 0.48);

    // Phase 1b：仅对违反 16x16 绿网格相位的非纯海边（如中央白色广场）做 1D 绿网格相位重锁，
    // 严格保留真机东西物理边界被截断的合法短步幅（如 174px / 276px）且不在纯外海强行幻觉硬锁！
    const double phase_tol_x = (tile_tx > 16.0) ? std::max(9.0, tile_tx * 0.055) : 1e9;
    const double phase_tol_y = (tile_ty > 16.0) ? std::max(8.0, tile_ty * 0.055) : 1e9;

    for (const auto& [r, cols] : row_col_map) {
        std::vector<int> idxs;
        idxs.reserve(cols.size());
        for (const auto& [c, idx] : cols) idxs.push_back(idx);
        for (std::size_t k = 0; k + 1 < idxs.size(); ++k) {
            const int ia = idxs[k];
            const int ib = idxs[k + 1];
            const auto& ta = prep[static_cast<std::size_t>(ia)];
            const auto& tb = prep[static_cast<std::size_t>(ib)];
            const bool both_ocean = ta.is_pure_ocean && tb.is_pure_ocean;
            const bool is_boundary_col = (k == 0) || (k + 2 == idxs.size());
            auto it = h_edges.find({ia, ib});

            // 纯外海对若匹配相关度低，交由 Phase 3a 弱步幅先验 + Phase 3b 跨行锚定解算，严禁硬锁错误步幅！
            if (both_ocean) {
                if (it != h_edges.end()) {
                    h_edges.erase(it);
                }
                continue;
            }

            const bool has_pair_phi_x = (tile_tx > 16.0 && ta.has_phi_x && tb.has_phi_x);
            const double target_mod_x = has_pair_phi_x ? (ta.phi_x - tb.phi_x) : 0.0;
            const bool has_pair_phi_y = (tile_ty > 16.0 && ta.has_phi_y && tb.has_phi_y);
            const double lock_dy = has_pair_phi_y ? wrap_signed_period(ta.phi_y - tb.phi_y, tile_ty) : 0.0;

            bool need_relock = (it == h_edges.end());
            if (!need_relock) {
                const auto& e = it->second;
                const bool bad_phase = has_pair_phi_x &&
                                       std::abs(wrap_signed_period(e.dx - target_mod_x, tile_tx)) > phase_tol_x;
                const bool too_big = e.dx > std::min(static_cast<double>(tw - 16), med_dx * 1.45 + 36.0);
                const bool interior_chunk_slip =
                    (!is_boundary_col && idxs.size() >= 4u &&
                     std::abs(e.dx - med_dx) >
                         std::max(75.0, (tile_tx > 16.0) ? (0.48 * tile_tx) : (med_dx * 0.38)));
                const bool bogus_tiny = (is_boundary_col ? (e.dx < 14.0 && e.ncc < 0.45)
                                                         : (interior_chunk_slip ||
                                                            (e.dx < med_dx * 0.52 - 30.0 && e.ncc < 0.46)));
                need_relock = bad_phase || too_big || bogus_tiny;
            }
            if (!need_relock) continue;

            const double nom_dx = is_boundary_col ? (med_dx * 0.55) : med_dx;
            if (has_pair_phi_x) {
                std::vector<double> cand_dxs;
                const double base_locked = med_dx - wrap_signed_period(med_dx - target_mod_x, tile_tx);
                const int m_lim = (!is_boundary_col && idxs.size() >= 4u) ? 0 : 2;
                for (int m = -m_lim; m <= m_lim; ++m) {
                    const double cdx = base_locked + static_cast<double>(m) * tile_tx;
                    if (cdx >= 8.0 && cdx <= static_cast<double>(max_h_search)) cand_dxs.push_back(cdx);
                }
                const double dist_pen = is_boundary_col ? 0.05 : 0.22;
                double best_cdx = base_locked;
                double best_cdy = (std::abs(lock_dy) <= cfg.max_perp_drift_px) ? lock_dy : 0.0;
                double best_csc = -1.0;
                for (double cdx : cand_dxs) {
                    const int rx = static_cast<int>(std::lround(cdx));
                    const int ry = static_cast<int>(std::lround(best_cdy));
                    double fdx = 0.0, fdy = 0.0, fsc = 0.0;
                    if (match_overlap_9patch(ta.p1, tb.p1, rx - 6, rx + 6, ry - 4, ry + 4, 1,
                                             /*prefer_consistent=*/true, 0.16, fdx, fdy, fsc)) {
                        const double adj = fsc - dist_pen * std::abs(fdx - nom_dx) / std::max(40.0, tile_tx);
                        if (adj > best_csc) {
                            best_csc = adj;
                            best_cdx = fdx;
                            best_cdy = fdy;
                        }
                    }
                }
                if (best_csc >= cfg.min_pair_ncc - 0.06) {
                    h_edges[{ia, ib}] = {ia, ib, best_cdx, best_cdy, std::max(0.38, best_csc), true, true, true};
                } else if (!is_boundary_col && base_locked >= 8.0 && base_locked <= static_cast<double>(max_h_search)) {
                    // 纯白中央广场内部零纹理时直接由 16x16 绿网格亚像素相位精确锚定！
                    h_edges[{ia, ib}] = {ia, ib, base_locked, best_cdy, 0.42, true, true, true};
                } else if (it != h_edges.end()) {
                    h_edges.erase(it);
                }
            } else if (it != h_edges.end()) {
                h_edges.erase(it);
            }
        }
    }

    // 组装每一活动行的全宽特征条带 RowStrip。
    std::vector<RowStrip> strips;
    std::vector<std::vector<int>> active_rows;
    std::vector<bool> active_mask(prep.size(), false);
    strips.reserve(row_col_map.size());
    active_rows.reserve(row_col_map.size());
    for (const auto& [r, cols] : row_col_map) {
        std::vector<int> idxs;
        idxs.reserve(cols.size());
        for (const auto& [c, idx] : cols) {
            idxs.push_back(idx);
            active_mask[static_cast<std::size_t>(idx)] = true;
        }
        std::vector<Vec2d> lpos(idxs.size(), {0.0, 0.0});
        for (std::size_t k = 0; k + 1 < idxs.size(); ++k) {
            const auto it = h_edges.find({idxs[k], idxs[k + 1]});
            if (it != h_edges.end()) {
                lpos[k + 1].x = lpos[k].x + it->second.dx;
                lpos[k + 1].y = lpos[k].y + it->second.dy;
            } else {
                const bool is_end = (k == 0) || (k + 2 == idxs.size());
                lpos[k + 1].x = lpos[k].x + (is_end ? med_dx * 0.50 : med_dx);
                lpos[k + 1].y = lpos[k].y;
            }
        }
        active_rows.push_back(idxs);
        strips.push_back(build_row_strip(r, idxs, lpos, prep, tw, th));
    }

    // =========================================================================
    // Phase 2：整行条带对整行条带垂直配准（全水平搜索自由度，解决蛇形行间大偏移）。
    // =========================================================================
    struct StripPair {
        double dx = 0.0;
        double dy = 0.0;
        double ncc = 0.0;
        bool ok = false;
    };
    std::vector<StripPair> strip_pairs(strips.size() > 1u ? strips.size() - 1u : 0u);
    std::vector<double> v_dys_hi, v_dys_all;
    for (std::size_t r = 0; r + 1 < strips.size(); ++r) {
        double dx = 0.0, dy = 0.0, ncc = 0.0;
        if (match_row_strips(strips[r], strips[r + 1], th, cfg.min_pair_ncc, dx, dy, ncc)) {
            strip_pairs[r] = {dx, dy, ncc, true};
            if (dy > 16.0) {
                v_dys_all.push_back(dy);
                if (ncc >= 0.45) v_dys_hi.push_back(dy);
            }
        }
    }
    const double med_dy = median_double(v_dys_hi.size() >= 2u ? v_dys_hi : v_dys_all, th * 0.55);

    std::vector<Vec2d> row_origin(strips.size(), {0.0, 0.0});
    for (std::size_t r = 0; r + 1 < strips.size(); ++r) {
        if (strip_pairs[r].ok) {
            row_origin[r + 1].x = row_origin[r].x + strip_pairs[r].dx;
            row_origin[r + 1].y = row_origin[r].y + strip_pairs[r].dy;
        } else {
            row_origin[r + 1].x = row_origin[r].x;
            row_origin[r + 1].y = row_origin[r].y + med_dy;
        }
    }

    const int nt = static_cast<int>(prep.size());
    std::vector<Vec2d> pos_init(static_cast<std::size_t>(nt), {0.0, 0.0});
    for (std::size_t r = 0; r < strips.size(); ++r) {
        for (std::size_t k = 0; k < strips[r].tile_indices.size(); ++k) {
            const int ti = strips[r].tile_indices[k];
            pos_init[static_cast<std::size_t>(ti)].x = row_origin[r].x + strips[r].local_pos[k].x;
            pos_init[static_cast<std::size_t>(ti)].y = row_origin[r].y + strips[r].local_pos[k].y;
        }
    }

    // =========================================================================
    // Phase 3：跨行重叠精修（带 16x16 绿线相位一致性校验 + 行间垂直一致性过滤）+ Huber IRLS。
    // =========================================================================
    std::vector<PairShiftConstraint> edges;
    double ncc_sum = 0.0;
    double min_ncc = 1.0;
    int ncc_cnt = 0;

    // 3a. 行内水平边（对纯外海缺失边仅赋予 w=0.025 弱步幅先验，由跨行匹配主导真实列坐标）
    for (const auto& s : strips) {
        for (std::size_t k = 0; k + 1 < s.tile_indices.size(); ++k) {
            const int ia = s.tile_indices[k];
            const int ib = s.tile_indices[k + 1];
            const auto it = h_edges.find({ia, ib});
            if (it != h_edges.end()) {
                const auto& e = it->second;
                const double w = e.phase_locked ? std::max(0.35, 1.15 * e.ncc * e.ncc)
                                                : std::max(0.18, e.ncc * e.ncc);
                edges.push_back({ia, ib, e.dx, e.dy, w, e.ncc, false, true, false});
                ncc_sum += e.ncc;
                min_ncc = std::min(min_ncc, e.ncc);
                ++ncc_cnt;
            } else {
                const bool is_end = (k == 0) || (k + 2 == s.tile_indices.size());
                edges.push_back({ia, ib, is_end ? (med_dx * 0.50) : med_dx, 0.0, 0.025, 0.0, true, true, false});
            }
        }
    }

    // 3b. 跨行实际重叠瓦片局部精修 + 整行条带锚定边（不再强加 dx=0 首尾硬约束，彻底消除相邻行 15~25px 横向剪切！）
    for (std::size_t r = 0; r + 1 < strips.size(); ++r) {
        const auto& sa = strips[r];
        const auto& sb = strips[r + 1];
        int cross_ok_cnt = 0;
        int best_anchor_i = sa.tile_indices[0];
        int best_anchor_j = sb.tile_indices[0];
        double best_ov_area = -1.0;
        const double expected_row_dy = strip_pairs[r].ok ? strip_pairs[r].dy : med_dy;

        for (int ia : sa.tile_indices) {
            for (int ib : sb.tile_indices) {
                const auto& ta = prep[static_cast<std::size_t>(ia)];
                const auto& tb = prep[static_cast<std::size_t>(ib)];
                const double pdx = pos_init[static_cast<std::size_t>(ib)].x - pos_init[static_cast<std::size_t>(ia)].x;
                const double pdy = pos_init[static_cast<std::size_t>(ib)].y - pos_init[static_cast<std::size_t>(ia)].y;
                const double ov_w = std::min(static_cast<double>(tw), pdx + tw) - std::max(0.0, pdx);
                const double ov_h = std::min(static_cast<double>(th), pdy + th) - std::max(0.0, pdy);
                if (ov_w > 0.0 && ov_h > 0.0) {
                    const double area = ov_w * ov_h;
                    if (area > best_ov_area) {
                        best_ov_area = area;
                        best_anchor_i = ia;
                        best_anchor_j = ib;
                    }
                }
                double rdx = 0.0, rdy = 0.0, rncc = 0.0;
                if (refine_overlapping_tile_pair(ta, tb, pdx, pdy,
                                                 std::max(cfg.min_pair_ncc, 0.36),
                                                 rdx, rdy, rncc)) {
                    if (strip_pairs[r].ok && std::abs(rdy - expected_row_dy) > 9.5) {
                        continue;
                    }
                    const bool both_ocean = ta.is_pure_ocean && tb.is_pure_ocean;
                    if (!both_ocean && tile_tx > 16.0 && ta.has_phi_x && tb.has_phi_x &&
                        std::abs(wrap_signed_period(rdx - (ta.phi_x - tb.phi_x), tile_tx)) > phase_tol_x) {
                        continue;
                    }
                    if (!both_ocean && tile_ty > 16.0 && ta.has_phi_y && tb.has_phi_y &&
                        std::abs(wrap_signed_period(rdy - (ta.phi_y - tb.phi_y), tile_ty)) > phase_tol_y) {
                        continue;
                    }
                    edges.push_back({ia, ib, rdx, rdy, std::max(0.45, 2.20 * rncc * rncc), rncc, false, false, false});
                    ncc_sum += rncc;
                    min_ncc = std::min(min_ncc, rncc);
                    ++ncc_cnt;
                    ++cross_ok_cnt;
                }
            }
        }

        const double adx = pos_init[static_cast<std::size_t>(best_anchor_j)].x -
                           pos_init[static_cast<std::size_t>(best_anchor_i)].x;
        const double ady = pos_init[static_cast<std::size_t>(best_anchor_j)].y -
                           pos_init[static_cast<std::size_t>(best_anchor_i)].y;
        if (strip_pairs[r].ok) {
            const double aw = (cross_ok_cnt == 0)
                                  ? std::max(0.60, 2.0 * strip_pairs[r].ncc * strip_pairs[r].ncc)
                                  : 0.35;
            edges.push_back({best_anchor_i, best_anchor_j, adx, ady, aw, strip_pairs[r].ncc, false, false, true});
            if (cross_ok_cnt == 0) {
                ncc_sum += strip_pairs[r].ncc;
                min_ncc = std::min(min_ncc, strip_pairs[r].ncc);
                ++ncc_cnt;
            }
        } else if (cross_ok_cnt == 0) {
            edges.push_back({best_anchor_i, best_anchor_j, adx, ady, 0.04, 0.0, true, false, true});
        }
    }

    if (ncc_cnt == 0 || strips.empty()) {
        return Result<FlatGridStitchOutput>::failure("平面网格拼接失败：行优先配准后无可靠纹理匹配");
    }

    // 全局 2D 平移束平差（仅在活动瓦片子图上求解，Huber delta=2.5，剔除 cross-row 离群边 > 7.5px）。
    const int anchor_tile = strips[0].tile_indices[0];
    std::vector<Vec2d> pos = pos_init;
    std::vector<double> huber_w(edges.size(), 1.0);
    constexpr double kHuberDelta = 2.5;

    for (int iter = 0; iter < 8; ++iter) {
        const int dim = nt;
        std::vector<double> a_mat(static_cast<std::size_t>(dim * dim), 0.0);
        std::vector<double> b_rhs(static_cast<std::size_t>(dim * 2), 0.0);
        for (int i = 0; i < dim; ++i) {
            a_mat[static_cast<std::size_t>(i * dim + i)] += active_mask[static_cast<std::size_t>(i)] ? 1e-6 : 1.0;
        }
        a_mat[static_cast<std::size_t>(anchor_tile * dim + anchor_tile)] += 1e6;
        for (std::size_t ei = 0; ei < edges.size(); ++ei) {
            const auto& e = edges[ei];
            const double w = e.weight * huber_w[ei];
            if (w <= 0.0) continue;
            const auto ii = static_cast<std::size_t>(e.i);
            const auto jj = static_cast<std::size_t>(e.j);
            a_mat[ii * static_cast<std::size_t>(dim) + ii] += w;
            a_mat[jj * static_cast<std::size_t>(dim) + jj] += w;
            a_mat[ii * static_cast<std::size_t>(dim) + jj] -= w;
            a_mat[jj * static_cast<std::size_t>(dim) + ii] -= w;
            b_rhs[ii * 2u + 0u] -= w * e.dx;
            b_rhs[jj * 2u + 0u] += w * e.dx;
            b_rhs[ii * 2u + 1u] -= w * e.dy;
            b_rhs[jj * 2u + 1u] += w * e.dy;
        }
        std::vector<double> sol;
        if (!detail::solve_linear_system(dim, a_mat, b_rhs, 2, sol) ||
            sol.size() < static_cast<std::size_t>(dim * 2)) {
            break;
        }
        for (int i = 0; i < nt; ++i) {
            if (!active_mask[static_cast<std::size_t>(i)]) continue;
            pos[static_cast<std::size_t>(i)].x = sol[static_cast<std::size_t>(i * 2 + 0)];
            pos[static_cast<std::size_t>(i)].y = sol[static_cast<std::size_t>(i * 2 + 1)];
        }
        for (std::size_t ei = 0; ei < edges.size(); ++ei) {
            const auto& e = edges[ei];
            if (e.is_prior) {
                huber_w[ei] = 1.0;
                continue;
            }
            const double rx = (pos[static_cast<std::size_t>(e.j)].x - pos[static_cast<std::size_t>(e.i)].x) - e.dx;
            const double ry = (pos[static_cast<std::size_t>(e.j)].y - pos[static_cast<std::size_t>(e.i)].y) - e.dy;
            const double err = std::hypot(rx, ry);
            if (iter >= 4 && !e.horizontal && !e.is_row_anchor && err > 7.5) {
                huber_w[ei] = 0.0;
            } else {
                huber_w[ei] = (err <= kHuberDelta) ? 1.0 : (kHuberDelta / err);
            }
        }
    }

    int active_count = 0;
    double min_x = std::numeric_limits<double>::infinity();
    double min_y = std::numeric_limits<double>::infinity();
    double max_x = -std::numeric_limits<double>::infinity();
    double max_y = -std::numeric_limits<double>::infinity();
    for (int i = 0; i < nt; ++i) {
        if (!active_mask[static_cast<std::size_t>(i)]) continue;
        ++active_count;
        min_x = std::min(min_x, pos[static_cast<std::size_t>(i)].x);
        min_y = std::min(min_y, pos[static_cast<std::size_t>(i)].y);
        max_x = std::max(max_x, pos[static_cast<std::size_t>(i)].x + tw);
        max_y = std::max(max_y, pos[static_cast<std::size_t>(i)].y + th);
    }
    for (int i = 0; i < nt; ++i) {
        if (!active_mask[static_cast<std::size_t>(i)]) continue;
        pos[static_cast<std::size_t>(i)].x -= min_x;
        pos[static_cast<std::size_t>(i)].y -= min_y;
    }
    // 为被剔除的外海边缘行赋予合理外推坐标，保持 tile_origins_px 与输入瓦片 1:1 索引对齐。
    for (const auto& [dir, idxs] : dropped_ocean_rows) {
        const double base_y = (dir < 0) ? -med_dy : (max_y - min_y - th + med_dy);
        for (std::size_t k = 0; k < idxs.size(); ++k) {
            pos[static_cast<std::size_t>(idxs[k])] = {static_cast<double>(k) * med_dx, base_y};
        }
    }

    const int canvas_w = std::clamp(static_cast<int>(std::ceil(max_x - min_x)), tw, 12288);
    const int canvas_h = std::clamp(static_cast<int>(std::ceil(max_y - min_y)), th, 12288);

    // 拟合 22x12 平滑网格中性标量视口明暗场，并用两趟 4 层拉普拉斯多频段 DP 接缝合成无阴影全景画布！
    const std::vector<float> gain_field =
        fit_viewport_shading_mesh(prep, pos, edges, active_mask, tw, th);
    auto [pano, raw_valid] =
        composite_rows_multiband(prep, pos, active_rows, gain_field, tw, th, canvas_w, canvas_h);

    if (cfg.repair_black_holes) {
        pano = repair_pano_black_holes(pano.view());
        pano = fill_pano_exterior_black_margins(pano.view());
    }

    FlatGridStitchOutput out{};
    out.grid_projection = projection;
    out.unrectified_pano_bgr = pano.clone();
    out.unrectified_valid_mask = std::move(raw_valid);
    if (cfg.rectify_chunk_grid) {
        out.chunk_grid = rectify_pano_by_chunk_grid(pano.view(), cfg.default_tile_size_px);
        pano = std::move(out.chunk_grid.rectified_bgr);
        if (std::abs(out.chunk_grid.scale_x - 1.0) > 1e-3 ||
            std::abs(out.chunk_grid.scale_y - 1.0) > 1e-3) {
            for (auto& p : pos) {
                p.x *= out.chunk_grid.scale_x;
                p.y *= out.chunk_grid.scale_y;
            }
        }
    }
    out.stitch.panorama_bgr = std::move(pano);
    out.stitch.tile_origins_px = std::move(pos);
    out.stitch.mean_pair_ncc = ncc_sum / static_cast<double>(std::max(1, ncc_cnt));
    out.stitch.min_pair_ncc = min_ncc;
    out.stitch.stitched_count = active_count;
    return Result<FlatGridStitchOutput>::success(std::move(out));
}

} // namespace petit::nav
