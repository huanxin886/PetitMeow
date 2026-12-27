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
        if (!has_real_map_ui && ti < 3u && cfg.apply_safe_crop) {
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
        if (cfg.rectify_chunk_grid && !cfg.skip_final_chunk_rectify) {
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

    // 普适扫图物理位移先验：按扫图器实际执行的拖拽步距换算到当前瓦片像素尺度，
    // 再由高置信内部边中位比值自标定跨设备/跨缩放/跨 DPI 的真实滑屏增益 (gain_x, gain_y)。
    const bool has_nom_x = (cfg.nominal_step_x_px > 16.0);
    const bool has_nom_y = (cfg.nominal_step_y_px > 16.0);
    const double sx_warp = (raw_tw > 0) ? (static_cast<double>(tw) / static_cast<double>(raw_tw)) : 1.0;
    const double sy_warp = (raw_th > 0) ? (static_cast<double>(th) / static_cast<double>(raw_th)) : 1.0;
    const double nom_x = has_nom_x ? (cfg.nominal_step_x_px * sx_warp) : 0.0;
    const double nom_y = has_nom_y ? (cfg.nominal_step_y_px * sy_warp) : 0.0;

    bool all_have_measured_pos = (tiles.size() >= 2u);
    std::vector<Vec2d> meas_pos(tiles.size(), {0.0, 0.0});
    for (std::size_t i = 0; i < tiles.size(); ++i) {
        if (!tiles[i].has_measured_pos ||
            !std::isfinite(tiles[i].measured_x_px) || !std::isfinite(tiles[i].measured_y_px)) {
            all_have_measured_pos = false;
        } else {
            meas_pos[i] = {tiles[i].measured_x_px * sx_warp, tiles[i].measured_y_px * sy_warp};
        }
    }

    // 按 grid_row 分组，每行内部按 grid_col 升序排列（同格重复抓拍保留最新一帧）。
    std::map<int, std::map<int, int>> row_col_map;
    for (std::size_t i = 0; i < prep.size(); ++i) {
        row_col_map[prep[i].grid_row][prep[i].grid_col] = static_cast<int>(i);
    }

    // =========================================================================
    // Phase 1：9 补丁纹理加权投票 + 16x16 绿网格 1D 相位一致性评估（启用扫图步距先验时收紧搜索窗）。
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
    const int max_h_search =
        has_nom_x ? std::clamp(static_cast<int>(std::lround(nom_x * 1.28)), 48, std::max(48, tw - 16))
                  : std::max(48, static_cast<int>(std::lround(tw * 0.68)));

    for (const auto& [r, cols] : row_col_map) {
        std::vector<int> idxs;
        idxs.reserve(cols.size());
        for (const auto& [c, idx] : cols) idxs.push_back(idx);
        for (std::size_t k = 0; k + 1 < idxs.size(); ++k) {
            const int ia = idxs[k];
            const int ib = idxs[k + 1];
            const auto& ta = prep[static_cast<std::size_t>(ia)];
            const auto& tb = prep[static_cast<std::size_t>(ib)];
            const bool is_boundary_col = (k == 0) || (k + 2 == idxs.size());
            // 优先用扫图阶段实测记录的每对相对位移收紧搜索窗（兼顾中间满步与东西撞墙半步），
            // 彻底杜绝大步跨白雪广场时的整格/半格错锁。
            const double pair_meas_dx =
                all_have_measured_pos
                    ? (meas_pos[static_cast<std::size_t>(ib)].x - meas_pos[static_cast<std::size_t>(ia)].x)
                    : 0.0;
            const double pair_meas_dy =
                all_have_measured_pos
                    ? (meas_pos[static_cast<std::size_t>(ib)].y - meas_pos[static_cast<std::size_t>(ia)].y)
                    : 0.0;
            const bool use_pair_meas =
                all_have_measured_pos && pair_meas_dx >= 8.0 && pair_meas_dx <= static_cast<double>(tw - 16);
            const int min_h_search =
                use_pair_meas
                    ? std::max(-3, static_cast<int>(std::lround(pair_meas_dx)) - 44)
                    : ((has_nom_x && !is_boundary_col && idxs.size() >= 4u)
                           ? std::max(16, static_cast<int>(std::lround(nom_x * 0.55)))
                           : -3);
            const int pair_max_h =
                use_pair_meas
                    ? std::min(tw - 16, static_cast<int>(std::lround(pair_meas_dx)) + 44)
                    : max_h_search;
            const int dy_lo_h = use_pair_meas
                                    ? std::max(-cfg.max_perp_drift_px, static_cast<int>(std::lround(pair_meas_dy)) - 22)
                                    : -cfg.max_perp_drift_px;
            const int dy_hi_h = use_pair_meas
                                    ? std::min(cfg.max_perp_drift_px, static_cast<int>(std::lround(pair_meas_dy)) + 22)
                                    : cfg.max_perp_drift_px;

            double dx = 0.0, dy = 0.0, ncc = 0.0;
            bool bidir_ok = false;
            bool got = false;

            double dx9 = 0.0, dy9 = 0.0, sc9 = 0.0;
            const bool ok9 = measure_9patch_coarse_to_fine(
                ta, tb, min_h_search, pair_max_h, dy_lo_h, dy_hi_h,
                cfg.min_pair_ncc, dx9, dy9, sc9);
            double dxb = 0.0, dyb = 0.0, scb = 0.0;
            bool bidir_b = false;
            // 已有实测位姿先验且 9 补丁精匹配已达高置信时，跳过冗余全宽匹配提速一倍。
            bool okb = !(use_pair_meas && ok9 && sc9 >= 0.58) &&
                       match_horizontal_pair(
                           ta, tb, cfg.max_perp_drift_px, cfg.min_pair_ncc, dxb, dyb, scb, bidir_b);
            if (okb && ((use_pair_meas && (dxb < static_cast<double>(min_h_search) || dxb > static_cast<double>(pair_max_h))) ||
                        (!use_pair_meas && has_nom_x &&
                         (dxb > static_cast<double>(max_h_search) ||
                          (!is_boundary_col && idxs.size() >= 4u && dxb < static_cast<double>(min_h_search)))))) {
                okb = false;
            }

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

    const bool has_h_inliers = (h_dxs_hi.size() >= 2u || !h_dxs_all.empty());
    double est_med_dx = median_double(h_dxs_hi.size() >= 2u ? h_dxs_hi : h_dxs_all,
                                      has_nom_x ? (nom_x * 0.92) : (tw * 0.48));
    bool has_gain_x = false;
    double gain_x = 0.92;
    if (has_nom_x) {
        if (has_h_inliers) {
            gain_x = std::clamp(est_med_dx / nom_x, 0.35, 1.35);
            has_gain_x = true;
        }
        est_med_dx = nom_x * gain_x;
    }
    const double med_dx = est_med_dx;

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

            const double pair_meas_dx =
                all_have_measured_pos
                    ? (meas_pos[static_cast<std::size_t>(ib)].x - meas_pos[static_cast<std::size_t>(ia)].x)
                    : 0.0;
            const bool has_pair_meas =
                all_have_measured_pos && pair_meas_dx >= 8.0 && pair_meas_dx <= static_cast<double>(tw - 16);
            const double ref_dx = has_pair_meas ? pair_meas_dx : med_dx;
            const double slip_tol_x = has_pair_meas
                                          ? std::max(24.0, 0.12 * std::max(100.0, ref_dx))
                                          : (has_nom_x
                                                 ? std::max(28.0, 0.12 * med_dx)
                                                 : std::max(60.0, (tile_tx > 16.0) ? (0.35 * tile_tx) : (med_dx * 0.30)));

            bool need_relock = (it == h_edges.end());
            bool prev_strong_consistent = false;
            if (!need_relock) {
                const auto& e = it->second;
                const bool bad_phase = has_pair_phi_x &&
                                       std::abs(wrap_signed_period(e.dx - target_mod_x, tile_tx)) > phase_tol_x;
                const bool too_big = e.dx > std::min(static_cast<double>(tw - 16), ref_dx * 1.45 + 36.0);
                const bool interior_chunk_slip =
                    ((has_pair_meas || (!is_boundary_col && idxs.size() >= 4u)) &&
                     std::abs(e.dx - ref_dx) > slip_tol_x);
                const bool bogus_tiny = (is_boundary_col && !has_pair_meas)
                                            ? (e.dx < 14.0 && e.ncc < 0.45)
                                            : (interior_chunk_slip ||
                                               (e.dx < ref_dx * 0.52 - 30.0 && e.ncc < 0.46));
                prev_strong_consistent =
                    !too_big && !interior_chunk_slip && !bogus_tiny && e.ncc >= 0.52 &&
                    std::abs(e.dx - ref_dx) <= slip_tol_x;
                need_relock = bad_phase || too_big || bogus_tiny;
            }
            if (!need_relock) continue;

            const double nom_dx = has_pair_meas ? pair_meas_dx : (is_boundary_col ? (med_dx * 0.55) : med_dx);
            if (has_pair_phi_x) {
                std::vector<double> cand_dxs;
                const double base_locked = ref_dx - wrap_signed_period(ref_dx - target_mod_x, tile_tx);
                const int m_lim = (has_pair_meas || (!is_boundary_col && idxs.size() >= 4u)) ? 0 : 2;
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
                if (best_csc >= cfg.min_pair_ncc - 0.06 &&
                    (!prev_strong_consistent || best_csc >= it->second.ncc - 0.04)) {
                    h_edges[{ia, ib}] = {ia, ib, best_cdx, best_cdy, std::max(0.38, best_csc), true, true, true};
                } else if (prev_strong_consistent) {
                    // 原纹理匹配高置信且紧贴步距先验（如中央广场 r=2 c2-3），1D 绿线相位受白雪污染时不覆盖真匹配！
                    it->second.phase_locked = false;
                } else if (!is_boundary_col && base_locked >= 8.0 && base_locked <= static_cast<double>(max_h_search) &&
                           std::abs(base_locked - ref_dx) <= slip_tol_x) {
                    // 无纹理验证的纯 1D 相位兜底不得标 phase_locked=true，允许跨行真实 2D 纹理边在束平差中主导纠偏！
                    h_edges[{ia, ib}] = {ia, ib, base_locked, best_cdy, 0.34, false, false, true};
                } else if (it != h_edges.end()) {
                    h_edges.erase(it);
                }
            } else if (prev_strong_consistent) {
                it->second.phase_locked = false;
            } else if (it != h_edges.end()) {
                h_edges.erase(it);
            }
        }
    }

    // 组装每一活动行的索引列表；仅当缺失逐帧实测坐标时才构造昂贵的 RowStrip 图像条带并跑 Phase 2 全局条带配准。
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
        active_rows.push_back(idxs);
        if (all_have_measured_pos) {
            RowStrip lite{};
            lite.grid_row = r;
            lite.tile_indices = std::move(idxs);
            strips.push_back(std::move(lite));
            continue;
        }
        std::vector<Vec2d> lpos(idxs.size(), {0.0, 0.0});
        for (std::size_t k = 0; k + 1 < idxs.size(); ++k) {
            const auto it = h_edges.find({idxs[k], idxs[k + 1]});
            if (it != h_edges.end()) {
                lpos[k + 1].x = lpos[k].x + it->second.dx;
                lpos[k + 1].y = lpos[k].y + it->second.dy;
            } else {
                // 蛇形扫图或具备步距先验时，无纹理纯海边默认按满步 med_dx 对齐物理外墙，避免角块误缩半步飘移。
                const bool is_end = (k == 0) || (k + 2 == idxs.size());
                const bool use_full_prior = has_nom_x || cfg.serpentine_sweep;
                lpos[k + 1].x = lpos[k].x + ((is_end && !use_full_prior) ? med_dx * 0.50 : med_dx);
                lpos[k + 1].y = lpos[k].y;
            }
        }
        strips.push_back(build_row_strip(r, idxs, lpos, prep, tw, th));
    }

    struct StripPair {
        double dx = 0.0;
        double dy = 0.0;
        double ncc = 0.0;
        bool ok = false;
        bool phase_locked = false;
        bool suspect = false;
    };
    std::vector<StripPair> strip_pairs(strips.size() > 1u ? strips.size() - 1u : 0u);
    double med_dy = has_nom_y ? (nom_y * (has_gain_x ? gain_x : 0.92)) : (th * 0.55);
    std::vector<Vec2d> row_origin(strips.size(), {0.0, 0.0});

    if (all_have_measured_pos) {
        // 实测位置全覆盖：跳过被后续 pos_init=meas_pos 丢弃的 Phase 2 整行条带合成与滑窗搜素，
        // 直接由 meas_pos 估计行间垂直中位步幅供 Phase 3b 跨行一致性门控消费。
        std::vector<double> meas_row_dys;
        for (std::size_t r = 0; r + 1 < strips.size(); ++r) {
            std::vector<double> pair_dys;
            for (int ia : strips[r].tile_indices) {
                for (int ib : strips[r + 1].tile_indices) {
                    const double dy_m = meas_pos[static_cast<std::size_t>(ib)].y -
                                        meas_pos[static_cast<std::size_t>(ia)].y;
                    if (dy_m > 16.0 && dy_m < static_cast<double>(th)) {
                        pair_dys.push_back(dy_m);
                    }
                }
            }
            if (!pair_dys.empty()) {
                const double r_dy = median_double(pair_dys, med_dy);
                meas_row_dys.push_back(r_dy);
                strip_pairs[r].dy = r_dy;
            }
        }
        if (!meas_row_dys.empty()) {
            med_dy = median_double(meas_row_dys, med_dy);
        }
    } else {
        // =========================================================================
        // Phase 2：整行条带对整行条带垂直配准 + 16x16 绿色区块垂直相位一致性校验（防 ±k*tile_ty 整格跳变）。
        // =========================================================================
        auto compute_strip_phase_y = [&](const RowStrip& s, double& out_phi_y) -> bool {
            if (tile_ty <= 16.0) return false;
            constexpr double kTwoPi = 6.28318530717958647692;
            double sum_s = 0.0;
            double sum_c = 0.0;
            int cnt = 0;
            for (std::size_t k = 0; k < s.tile_indices.size(); ++k) {
                const auto& t = prep[static_cast<std::size_t>(s.tile_indices[k])];
                if (t.is_pure_ocean || !t.has_phi_y) continue;
                const double sy_phi = std::fmod(s.local_pos[k].y + t.phi_y, tile_ty);
                const double ang = kTwoPi * (sy_phi < 0.0 ? sy_phi + tile_ty : sy_phi) / tile_ty;
                sum_s += std::sin(ang);
                sum_c += std::cos(ang);
                ++cnt;
            }
            if (cnt == 0 || (std::hypot(sum_s, sum_c) / static_cast<double>(cnt)) < 0.65) {
                return false;
            }
            double phi = std::atan2(sum_s, sum_c) * (tile_ty / kTwoPi);
            if (phi < 0.0) phi += tile_ty;
            out_phi_y = phi;
            return true;
        };

        std::vector<bool> strip_has_phi_y(strips.size(), false);
        std::vector<double> strip_phi_y(strips.size(), 0.0);
        for (std::size_t r = 0; r < strips.size(); ++r) {
            strip_has_phi_y[r] = compute_strip_phase_y(strips[r], strip_phi_y[r]);
        }

        std::vector<double> v_dys_hi, v_dys_all;
        const int min_strip_dy = std::max(16, th / 8);
        const int max_strip_dy =
            has_nom_y ? std::clamp(static_cast<int>(std::lround(nom_y * 1.28)), min_strip_dy + 8, th - 16) : 0;
        for (std::size_t r = 0; r + 1 < strips.size(); ++r) {
            double dx = 0.0, dy = 0.0, ncc = 0.0;
            if (match_row_strips(strips[r], strips[r + 1], th, cfg.min_pair_ncc, dx, dy, ncc,
                                 has_nom_y ? min_strip_dy : 0, max_strip_dy)) {
                const bool has_pair_y = strip_has_phi_y[r] && strip_has_phi_y[r + 1];
                const bool phase_ok_y =
                    !has_pair_y ||
                    std::abs(wrap_signed_period(dy - (strip_phi_y[r] - strip_phi_y[r + 1]), tile_ty)) <= phase_tol_y;
                strip_pairs[r] = {dx, dy, ncc, true, has_pair_y && phase_ok_y, !phase_ok_y};
                if (dy > 16.0 && phase_ok_y) {
                    v_dys_all.push_back(dy);
                    const bool is_interior = (r > 0u) && (r + 2u < strips.size());
                    if (ncc >= 0.45 && (is_interior || strips.size() <= 3u)) {
                        v_dys_hi.push_back(dy);
                    }
                }
            }
        }
        const bool has_v_inliers = (v_dys_hi.size() >= 2u || !v_dys_all.empty());
        double est_med_dy = median_double(v_dys_hi.size() >= 2u ? v_dys_hi : v_dys_all,
                                          has_nom_y ? (nom_y * (has_gain_x ? gain_x : 0.92)) : (th * 0.55));
        if (has_nom_y) {
            const double gain_y =
                has_v_inliers ? std::clamp(est_med_dy / nom_y, 0.35, 1.35) : (has_gain_x ? gain_x : 0.92);
            est_med_dy = nom_y * gain_y;
        }
        med_dy = est_med_dy;

        // Phase 2b：对失败、违反垂直区块相位或偏离步距先验的相邻行对做受约束重锁，
        // 严格保留最北/最南物理边界处的合法短步幅，同时杜绝中间行 ±1 区块错位或折叠。
        for (std::size_t r = 0; r + 1 < strips.size(); ++r) {
            const bool is_boundary_row = (r == 0u) || (r + 2u == strips.size());
            const bool has_pair_y = strip_has_phi_y[r] && strip_has_phi_y[r + 1];
            const double target_mod_y = has_pair_y ? (strip_phi_y[r] - strip_phi_y[r + 1]) : 0.0;
            auto& sp = strip_pairs[r];
            const bool interior_chunk_slip =
                sp.ok && !is_boundary_row && strips.size() >= 4u &&
                std::abs(sp.dy - med_dy) >
                    (has_nom_y
                         ? std::max(28.0, 0.16 * med_dy)
                         : std::max(75.0, (tile_ty > 16.0) ? (0.48 * tile_ty) : (med_dy * 0.38)));
            if (sp.ok && !sp.suspect && !interior_chunk_slip) {
                continue;
            }
            if (!has_pair_y) {
                if (!is_boundary_row && has_nom_y) {
                    const int lo_p = std::max(min_strip_dy, static_cast<int>(std::lround(med_dy * 0.78)));
                    const int hi_p = std::min(th - 16, static_cast<int>(std::lround(med_dy * 1.22)));
                    double rdx = 0.0, rdy = 0.0, rncc = 0.0;
                    if (hi_p > lo_p &&
                        match_row_strips(strips[r], strips[r + 1], th, std::max(0.18, cfg.min_pair_ncc - 0.08),
                                         rdx, rdy, rncc, lo_p, hi_p)) {
                        sp = {rdx, rdy, rncc, true, false, false};
                    } else {
                        sp = {sp.ok ? sp.dx : 0.0, med_dy, 0.35, true, false, true};
                    }
                } else {
                    sp.suspect = sp.ok && (sp.suspect || interior_chunk_slip);
                }
                continue;
            }

            const double nom_dy = is_boundary_row ? std::min(med_dy, th * 0.55) : med_dy;
            const double base_locked_dy = med_dy - wrap_signed_period(med_dy - target_mod_y, tile_ty);
            const int min_allowed_dy = std::max(16, th / 8);
            const int max_allowed_dy = std::max(min_allowed_dy + 2, th - 16);
            const int m_lim = (!is_boundary_row && strips.size() >= 4u) ? 0 : 2;
            const double dist_pen = is_boundary_row ? 0.04 : 0.20;

            bool relocked = false;
            double best_score = -1.0;
            StripPair best_sp{};
            for (int m = -m_lim; m <= m_lim; ++m) {
                const double cdy = base_locked_dy + static_cast<double>(m) * tile_ty;
                if (cdy < static_cast<double>(min_allowed_dy) || cdy > static_cast<double>(max_allowed_dy)) {
                    continue;
                }
                const int lo = std::max(min_allowed_dy, static_cast<int>(std::lround(cdy)) - 8);
                const int hi = std::min(max_allowed_dy, static_cast<int>(std::lround(cdy)) + 8);
                double rdx = 0.0, rdy = 0.0, rncc = 0.0;
                if (match_row_strips(strips[r], strips[r + 1], th, std::max(0.18, cfg.min_pair_ncc - 0.08),
                                     rdx, rdy, rncc, lo, hi)) {
                    const double adj = rncc - dist_pen * std::abs(rdy - nom_dy) / std::max(40.0, tile_ty);
                    if (adj > best_score) {
                        best_score = adj;
                        best_sp = {rdx, rdy, rncc, true, true, false};
                        relocked = true;
                    }
                }
            }
            if (relocked) {
                const bool sp_strong_consistent =
                    sp.ok && !interior_chunk_slip && sp.ncc >= 0.55 &&
                    std::abs(sp.dy - med_dy) <= std::max(18.0, (tile_ty > 16.0) ? (0.10 * tile_ty) : (med_dy * 0.10));
                if (!sp_strong_consistent || best_sp.ncc >= sp.ncc - 0.04) {
                    sp = best_sp;
                } else {
                    sp.phase_locked = false;
                    sp.suspect = false;
                }
            } else if (sp.ok && !interior_chunk_slip && sp.ncc >= 0.55 &&
                       std::abs(sp.dy - med_dy) <= std::max(18.0, (tile_ty > 16.0) ? (0.10 * tile_ty) : (med_dy * 0.10))) {
                sp.phase_locked = false;
                sp.suspect = false;
            } else if (!is_boundary_row && base_locked_dy >= static_cast<double>(min_allowed_dy) &&
                       base_locked_dy <= static_cast<double>(max_allowed_dy)) {
                sp = {sp.ok ? sp.dx : 0.0, base_locked_dy, 0.38, true, true, true};
            } else {
                sp.suspect = true;
            }
        }

        for (std::size_t r = 0; r + 1 < strips.size(); ++r) {
            if (strip_pairs[r].ok && !strip_pairs[r].suspect) {
                row_origin[r + 1].x = row_origin[r].x + strip_pairs[r].dx;
                row_origin[r + 1].y = row_origin[r].y + strip_pairs[r].dy;
            } else {
                row_origin[r + 1].x = row_origin[r].x;
                row_origin[r + 1].y = row_origin[r].y + (strip_pairs[r].ok ? strip_pairs[r].dy : med_dy);
            }
        }
    }

    const int nt = static_cast<int>(prep.size());
    std::vector<Vec2d> pos_init(static_cast<std::size_t>(nt), {0.0, 0.0});
    if (all_have_measured_pos) {
        // 具备扫图逐帧实测坐标时直接以实测位置初始化全局 2D 布局，天然消除蛇形偶/奇行横向错位与跨行漏匹配！
        for (int i = 0; i < nt; ++i) {
            pos_init[static_cast<std::size_t>(i)] = meas_pos[static_cast<std::size_t>(i)];
        }
    } else {
        for (std::size_t r = 0; r < strips.size(); ++r) {
            for (std::size_t k = 0; k < strips[r].tile_indices.size(); ++k) {
                const int ti = strips[r].tile_indices[k];
                pos_init[static_cast<std::size_t>(ti)].x = row_origin[r].x + strips[r].local_pos[k].x;
                pos_init[static_cast<std::size_t>(ti)].y = row_origin[r].y + strips[r].local_pos[k].y;
            }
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
                edges.push_back({ia, ib, e.dx, e.dy, w, e.ncc, false, true, false, e.phase_locked});
                ncc_sum += e.ncc;
                min_ncc = std::min(min_ncc, e.ncc);
                ++ncc_cnt;
            } else {
                // 具备扫图实测坐标或步距先验时，给纯海/无纹理缺边施加真实位移先验防止角块飘移。
                const bool is_end = (k == 0) || (k + 2 == s.tile_indices.size());
                const bool use_full_prior = has_nom_x || cfg.serpentine_sweep;
                const double prior_dx =
                    all_have_measured_pos
                        ? (meas_pos[static_cast<std::size_t>(ib)].x - meas_pos[static_cast<std::size_t>(ia)].x)
                        : ((is_end && !use_full_prior) ? (med_dx * 0.50) : med_dx);
                const double prior_dy =
                    all_have_measured_pos
                        ? (meas_pos[static_cast<std::size_t>(ib)].y - meas_pos[static_cast<std::size_t>(ia)].y)
                        : 0.0;
                const double prior_w = all_have_measured_pos ? 0.35 : (use_full_prior ? 0.35 : 0.025);
                edges.push_back({ia, ib, prior_dx, prior_dy, prior_w, 0.0, true, true, false, false});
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
        const double expected_row_dy =
            (strip_pairs[r].ok || (all_have_measured_pos && strip_pairs[r].dy > 16.0))
                ? strip_pairs[r].dy
                : med_dy;

        for (int ia : sa.tile_indices) {
            for (int ib : sb.tile_indices) {
                const auto& ta = prep[static_cast<std::size_t>(ia)];
                const auto& tb = prep[static_cast<std::size_t>(ib)];
                // 纯外海瓦片仅含动态海浪与半透明绿线，具备位置先验时跳过跨行纯海互配，避免把纯海角块扯离外墙。
                if ((has_nom_x || cfg.serpentine_sweep) && ta.is_pure_ocean && tb.is_pure_ocean) {
                    continue;
                }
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
                if (all_have_measured_pos &&
                    (ov_w < 0.42 * static_cast<double>(tw) || ov_h < 0.30 * static_cast<double>(th))) {
                    continue;
                }
                double rdx = 0.0, rdy = 0.0, rncc = 0.0;
                if (refine_overlapping_tile_pair(ta, tb, pdx, pdy,
                                                 std::max(cfg.min_pair_ncc, 0.36),
                                                 rdx, rdy, rncc)) {
                    if (all_have_measured_pos && std::hypot(rdx - pdx, rdy - pdy) > 42.0) {
                        continue;
                    }
                    if (!all_have_measured_pos && strip_pairs[r].ok && !strip_pairs[r].suspect &&
                        std::abs(rdy - expected_row_dy) > 9.5) {
                        continue;
                    }
                    const bool both_ocean = ta.is_pure_ocean && tb.is_pure_ocean;
                    const bool has_pair_x = !both_ocean && tile_tx > 16.0 && ta.has_phi_x && tb.has_phi_x;
                    const bool has_pair_y = !both_ocean && tile_ty > 16.0 && ta.has_phi_y && tb.has_phi_y;
                    const bool x_ok = !has_pair_x ||
                                      std::abs(wrap_signed_period(rdx - (ta.phi_x - tb.phi_x), tile_tx)) <= phase_tol_x;
                    const bool y_ok = !has_pair_y ||
                                      std::abs(wrap_signed_period(rdy - (ta.phi_y - tb.phi_y), tile_ty)) <= phase_tol_y;
                    const bool strong_consistent_cross =
                        rncc >= 0.60 && std::abs(rdy - expected_row_dy) <= 8.0 &&
                        (tile_ty <= 16.0 || std::abs(rdy - med_dy) <= 0.35 * tile_ty);
                    if ((!x_ok || !y_ok) && !strong_consistent_cross) {
                        continue;
                    }
                    const bool pair_locked = (has_pair_x && x_ok) || (has_pair_y && y_ok);
                    edges.push_back({ia, ib, rdx, rdy, std::max(0.45, 2.20 * rncc * rncc), rncc, false, false, false, pair_locked});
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
            const double aw = strip_pairs[r].suspect
                                  ? 0.08
                                  : ((cross_ok_cnt == 0)
                                         ? std::max(0.60, 2.0 * strip_pairs[r].ncc * strip_pairs[r].ncc)
                                         : 0.35);
            edges.push_back({best_anchor_i, best_anchor_j, adx, ady, aw, strip_pairs[r].ncc,
                             strip_pairs[r].suspect, false, true, strip_pairs[r].phase_locked});
            if (cross_ok_cnt == 0 && !strip_pairs[r].suspect) {
                ncc_sum += strip_pairs[r].ncc;
                min_ncc = std::min(min_ncc, strip_pairs[r].ncc);
                ++ncc_cnt;
            }
        } else if (cross_ok_cnt == 0) {
            const double anchor_w = all_have_measured_pos ? 0.35 : 0.04;
            edges.push_back({best_anchor_i, best_anchor_j, adx, ady, anchor_w, 0.0, true, false, true, false});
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
            const double min_period =
                std::min((tile_tx > 16.0) ? tile_tx : 1e9, (tile_ty > 16.0) ? tile_ty : 1e9);
            const double severe_slip_thr =
                (min_period < 1e8) ? std::max(24.0, 0.40 * min_period) : 24.0;
            if (iter >= 4 && !e.horizontal && !e.is_row_anchor && err > 7.5) {
                huber_w[ei] = 0.0;
            } else if (iter >= 3 && e.horizontal && e.ncc < 0.62 && err > 10.0) {
                // 弱纹理/雪地广场水平边与多条高置信跨行 2D 纹理边冲突（如 r=2 c=2 错移 6 格）时自动降权防撕裂！
                huber_w[ei] = 0.02;
            } else if (iter >= 4 && !e.phase_locked && (e.horizontal || e.is_row_anchor) &&
                       err > severe_slip_thr) {
                // 保留极小连通权重 0.02，避免拉普拉斯矩阵断开奇异，同时防止未锁相的整格错位边拉歪整行。
                huber_w[ei] = 0.02;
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
    if (cfg.rectify_chunk_grid && !cfg.skip_final_chunk_rectify) {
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
