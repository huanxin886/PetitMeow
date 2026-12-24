// 经典体素对象检测前半段：局部去背、树冠与季节叶前景提取、树干/屋脊/果点判别、非绿建筑提取与确定性行分箱排序。
#include "voxel_detector_internal.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

#include "petit/image.hpp"
#include "petit/nav/nav_types.hpp"
#include "petit/nav/voxel_detector.hpp"
#include "petit/types.hpp"

namespace petit::nav::voxel_detail {

ClassicalObjectsStage detect_classical_objects_stage(const ImageView& view,
                                                     const IslandMeta& meta,
                                                     const ClassicalDetectorConfig& cfg) {
    const double tile_px = (meta.tile_size_px > 4.0) ? meta.tile_size_px : 32.0;
    const int w = view.width();
    const int h = view.height();
    const std::size_t n = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    const int gw = (meta.grid_w > 0) ? meta.grid_w : std::max(1, static_cast<int>(std::ceil(w / tile_px)));
    const int gh = (meta.grid_h > 0) ? meta.grid_h : std::max(1, static_cast<int>(std::ceil(h / tile_px)));

    ColorField f = compute_color_field(view);
    std::vector<std::uint8_t> outer_border_mask;
    std::vector<std::uint8_t> exterior_ocean_mask =
        build_exterior_ocean_mask(view, f, outer_border_mask);
    const bool has_exterior_ocean = std::any_of(
        exterior_ocean_mask.begin(), exterior_ocean_mask.end(), [](std::uint8_t v) { return v != 0; });
    const std::vector<std::uint8_t> ext_ocean_near =
        has_exterior_ocean ? dilate_rect_u8(exterior_ocean_mask, w, h, 5) : std::vector<std::uint8_t>{};

    std::vector<float> bg_l, bg_a, bg_b;
    estimate_local_bg_lab_u8(f, std::max(10.0, tile_px), bg_l, bg_a, bg_b);

    std::vector<float> dc_bg(n, 0.0f);
    std::vector<float> de_bg(n, 0.0f);
    std::vector<std::uint8_t> obj_water(n, 0);
    for (std::size_t i = 0; i < n; ++i) {
        const float dl = static_cast<float>(f.l_u8[i]) - bg_l[i];
        const float da = static_cast<float>(f.a_u8[i]) - bg_a[i];
        const float db = static_cast<float>(f.b_u8[i]) - bg_b[i];
        dc_bg[i] = std::hypot(da, db);
        de_bg[i] = std::hypot(dl, dc_bg[i]);

        const std::uint8_t hh = f.h_u8[i];
        const std::uint8_t ss = f.s_u8[i];
        const std::uint8_t aa = f.a_u8[i];
        const std::uint8_t bb = f.b_u8[i];
        // 对象分割用水域初筛：先并入环岛外海掩膜（含黄昏橄榄绿外海），再保留河东青屋 (H≈88, S≈105, B≈123)。
        if (exterior_ocean_mask[i] != 0 ||
            (hh >= 72 && hh <= 122 && ss >= 128 && aa <= 114) ||
            (hh >= 99 && hh <= 115 && ss >= 115 && bb <= 100) ||
            (hh >= 92 && hh <= 125 && ss >= 165 && aa <= 130)) {
            obj_water[i] = 1;
        }
    }

    // 对紧邻水核的贴岸阴影河水/圆形深绿水潭边（H≈87,S≈109,V≈104）执行受限连通生长并入 obj_water，
    // 防止水潭阴影环被非绿建筑通道 fill_external_holes 误判为 Building 并用 bldg_mask 掩盖水潭；
    // 孤立河东青屋不连通水核，100% 保持原样识别为 Building。
    {
        std::vector<std::uint8_t> pond_rim(n, 0);
        bool any_seed = false;
        bool any_rim = false;
        for (std::size_t i = 0; i < n; ++i) {
            if (obj_water[i] != 0) any_seed = true;
            if (f.valid[i] != 0 && obj_water[i] == 0 &&
                f.h_u8[i] >= 68 && f.h_u8[i] <= 125 && f.s_u8[i] >= 78 && f.v_u8[i] >= 32 &&
                f.a_u8[i] <= 122 && !(f.v_u8[i] >= 210 && f.s_u8[i] < 185)) {
                pond_rim[i] = 1;
                any_rim = true;
            }
        }
        if (any_seed && any_rim) {
            for (int step = 0; step < 12; ++step) {
                const std::vector<std::uint8_t> dil = dilate_rect_u8(obj_water, w, h, 3);
                bool changed = false;
                for (std::size_t i = 0; i < n; ++i) {
                    if (obj_water[i] == 0 && dil[i] != 0 && pond_rim[i] != 0) {
                        obj_water[i] = 1;
                        changed = true;
                    }
                }
                if (!changed) break;
            }
        }
    }

    const std::vector<std::uint8_t> near_w_7 = dilate_rect_u8(obj_water, w, h, 7);
    const std::vector<std::uint8_t> near_w_15 =
        cfg.enable_seasonal_foliage ? dilate_rect_u8(obj_water, w, h, 15) : std::vector<std::uint8_t>{};

    const bool has_grid_excl =
        (cfg.grid_line_exclusion.width() == w && cfg.grid_line_exclusion.height() == h &&
         cfg.grid_line_exclusion.channels() == 1);
    auto is_grid_line_px = [&](std::size_t idx) -> bool {
        if (!has_grid_excl) return false;
        const int py = static_cast<int>(idx / static_cast<std::size_t>(w));
        const int px = static_cast<int>(idx % static_cast<std::size_t>(w));
        return cfg.grid_line_exclusion.row(py)[px] != 0;
    };

    std::vector<std::uint8_t> canopy_bool(n, 0);
    for (std::size_t i = 0; i < n; ++i) {
        if (f.valid[i] == 0 || obj_water[i] != 0 || is_grid_line_px(i)) {
            continue;
        }
        const std::uint8_t hh = f.h_u8[i];
        const std::uint8_t ss = f.s_u8[i];
        const std::uint8_t vv = f.v_u8[i];
        bool is_canopy = (hh >= 24 && hh <= 72 && ss >= 54 && vv >= 50 &&
                          (dc_bg[i] >= 11.0f || de_bg[i] >= 20.0f));
        if (!is_canopy && cfg.enable_seasonal_foliage) {
            const bool autumn = (hh >= 12 && hh <= 23 && ss >= 105 && vv >= 90 &&
                                 near_w_15[i] == 0 && dc_bg[i] >= 28.0f);
            const bool cherry = (hh >= 152 && ss >= 58 && vv >= 95 && dc_bg[i] >= 24.0f);
            is_canopy = autumn || cherry;
        }
        if (is_canopy) {
            canopy_bool[i] = 1;
        }
    }

    const std::vector<std::uint8_t> canopy_mask = morph_open_u8(canopy_bool, w, h, 3);
    // flat_max_zoom 经 BPP 对齐后 tile_size_px=16（0.6m/格），实测单棵树冠约 45x48px（约 2.5~2.8*tile_px），
    // 直接传 16px 会把所有真树滤出 estimate_canopy_scale 上限并导致礁石/浅水光晕被误标为 building。
    const double canopy_base_px = (meta.flat_max_zoom && tile_px < 24.0) ? (tile_px * 2.5) : tile_px;
    const double canopy_px = estimate_canopy_scale(canopy_mask, w, h, canopy_base_px);
    const double a_ref = canopy_px * canopy_px;

    const LabeledCC canopy_cc = connected_components_8(canopy_mask, w, h);

    // 估计紧凑单棵树冠中位饱和度，用于剔除高饱和绿顶屋。
    std::vector<float> compact_s;
    for (std::size_t i = 0; i < canopy_cc.stats.size(); ++i) {
        const auto& st = canopy_cc.stats[i];
        const double area = static_cast<double>(st.area);
        if (area < 0.55 * a_ref || area > 1.38 * a_ref || std::min(st.w, st.h) < 6) {
            continue;
        }
        const double ar = static_cast<double>(st.w) / static_cast<double>(std::max(1, st.h));
        if (ar < 0.78 || ar > 1.28) {
            continue;
        }
        const int cid = static_cast<int>(i + 1u);
        std::vector<std::uint8_t> sub(static_cast<std::size_t>(st.w * st.h), 0);
        std::vector<float> s_vals;
        s_vals.reserve(static_cast<std::size_t>(st.area));
        for (int r = 0; r < st.h; ++r) {
            const auto off = static_cast<std::size_t>(st.y + r) * static_cast<std::size_t>(w) +
                             static_cast<std::size_t>(st.x);
            const auto soff = static_cast<std::size_t>(r) * static_cast<std::size_t>(st.w);
            for (int c = 0; c < st.w; ++c) {
                if (canopy_cc.labels[off + static_cast<std::size_t>(c)] == cid) {
                    sub[soff + static_cast<std::size_t>(c)] = 1;
                    s_vals.push_back(static_cast<float>(f.s_u8[off + static_cast<std::size_t>(c)]));
                }
            }
        }
        if (contour_solidity(sub, st.w, st.h) >= 0.89 && !s_vals.empty()) {
            compact_s.push_back(static_cast<float>(median_inplace(s_vals)));
        }
    }
    const bool has_tree_s_med = (compact_s.size() >= 3u);
    const double tree_s_med = has_tree_s_med ? median_inplace(compact_s) : 0.0;

    std::vector<TreeCand> trees;
    std::vector<BldgCand> buildings;

    // 建筑防误判双保险：拒绝触及有效外边界的超大连通域、空心环状广场/沿岸框及紧贴外海的细长海滨条带。
    auto allow_bldg_candidate = [&](const Rect& bb,
                                    int comp_area,
                                    const std::vector<std::uint8_t>& comp_local) -> bool {
        if (bb.w <= 0 || bb.h <= 0 || comp_area <= 0) return false;
        const double area_d = static_cast<double>(comp_area);
        const double bbox_area = static_cast<double>(bb.w) * static_cast<double>(bb.h);
        const double fill_ratio = area_d / std::max(1.0, bbox_area);
        const int min_dim = std::min(bb.w, bb.h);
        const int max_dim = std::max(bb.w, bb.h);
        const double sym_ar = static_cast<double>(max_dim) / std::max(1.0, static_cast<double>(min_dim));
        // 拒绝 1D 细长线条伪建筑（如草坪/海岸硬边或残留网格线段，如 3x87px）。
        if (min_dim <= std::max(4, static_cast<int>(std::lround(0.35 * canopy_px))) && sym_ar >= 4.5) {
            return false;
        }
        if ((bbox_area > 50.0 * a_ref && fill_ratio < 0.35) ||
            (bbox_area > 60.0 * a_ref && fill_ratio < 0.25)) {
            return false;
        }
        bool touches_outer = false;
        int ext_adj_cnt = 0;
        const bool check_local = (comp_local.size() == static_cast<std::size_t>(bb.w) * static_cast<std::size_t>(bb.h));
        for (int r = 0; r < bb.h; ++r) {
            const auto foff = static_cast<std::size_t>(bb.y + r) * static_cast<std::size_t>(w) +
                              static_cast<std::size_t>(bb.x);
            const auto moff = static_cast<std::size_t>(r) * static_cast<std::size_t>(bb.w);
            for (int c = 0; c < bb.w; ++c) {
                if (check_local && comp_local[moff + static_cast<std::size_t>(c)] == 0) continue;
                const auto idx = foff + static_cast<std::size_t>(c);
                if (outer_border_mask[idx] != 0) touches_outer = true;
                if (has_exterior_ocean && ext_ocean_near[idx] != 0) ++ext_adj_cnt;
            }
        }
        if (touches_outer && area_d > 35.0 * a_ref) {
            return false;
        }
        if (has_exterior_ocean) {
            const double ext_adj_ratio = static_cast<double>(ext_adj_cnt) / std::max(1.0, area_d);
            if (ext_adj_ratio >= 0.45 && (fill_ratio < 0.35 || area_d > 20.0 * a_ref)) {
                return false;
            }
        }
        return true;
    };

    auto add_bldg = [&](const Rect& bb,
                        double conf,
                        int comp_area,
                        const std::vector<std::uint8_t>& comp_local) {
        if (!allow_bldg_candidate(bb, comp_area, comp_local)) return;
        buildings.push_back({bb.x + bb.w * 0.5, bb.y + bb.h * 0.5, bb, conf, comp_local});
    };

    auto eval_single = [&](const std::vector<std::uint8_t>& local_mask,
                           const Rect& bb,
                           int area_px,
                           bool skip_trunk) -> bool {
        if (((bb.y <= 1 || bb.bottom() >= h - 1) && static_cast<double>(bb.h) < canopy_px * 0.78) ||
            ((bb.x <= 1 || bb.right() >= w - 1) && static_cast<double>(bb.w) < canopy_px * 0.78)) {
            return false;
        }
        const double ar = static_cast<double>(bb.w) / static_cast<double>(std::max(1, bb.h));
        if (ar < 0.72 || ar > 1.35 ||
            static_cast<double>(area_px) < 0.50 * a_ref ||
            static_cast<double>(area_px) > 1.52 * a_ref) {
            return false;
        }
        const std::vector<std::uint8_t> filled = fill_external_holes(local_mask, bb.w, bb.h);
        if (contour_solidity(filled, bb.w, bb.h) < 0.88) {
            return false;
        }
        if (has_tree_s_med) {
            std::vector<float> s_vals;
            s_vals.reserve(static_cast<std::size_t>(area_px));
            for (int r = 0; r < bb.h; ++r) {
                const auto foff = static_cast<std::size_t>(bb.y + r) * static_cast<std::size_t>(w) +
                                  static_cast<std::size_t>(bb.x);
                const auto moff = static_cast<std::size_t>(r) * static_cast<std::size_t>(bb.w);
                for (int c = 0; c < bb.w; ++c) {
                    if (local_mask[moff + static_cast<std::size_t>(c)] != 0) {
                        s_vals.push_back(static_cast<float>(f.s_u8[foff + static_cast<std::size_t>(c)]));
                    }
                }
            }
            if (!s_vals.empty() && (median_inplace(s_vals) - tree_s_med) >= 36.0) {
                return false;
            }
        }
        if (has_bright_roof_ridge(f, local_mask, bb)) {
            return false;
        }

        double trunk_dl = 36.0;
        double sum_x = 0.0, sum_y = 0.0;
        int fcnt = 0;
        for (int r = 0; r < bb.h; ++r) {
            const auto moff = static_cast<std::size_t>(r) * static_cast<std::size_t>(bb.w);
            for (int c = 0; c < bb.w; ++c) {
                if (filled[moff + static_cast<std::size_t>(c)] != 0) {
                    sum_x += static_cast<double>(c);
                    sum_y += static_cast<double>(r);
                    ++fcnt;
                }
            }
        }
        const double cx = static_cast<double>(bb.x) + ((fcnt > 0) ? (sum_x / static_cast<double>(fcnt)) : (bb.w * 0.5));
        const double cy = static_cast<double>(bb.y) + ((fcnt > 0) ? (sum_y / static_cast<double>(fcnt)) : (bb.h * 0.5)) +
                          static_cast<double>(bb.h) * 0.12;
        double trunk_cx = cx;
        double trunk_cy = std::min(static_cast<double>(h - 1), static_cast<double>(bb.bottom()) + canopy_px * 0.14);

        if (!skip_trunk) {
            const TrunkCheckResult tr = detect_trunk_below(f, bg_l, local_mask, bb);
            if (tr.is_wide_wall || !tr.has_trunk) {
                return false;
            }
            trunk_dl = tr.dl_val;
            trunk_cx = tr.cx_px;
            trunk_cy = tr.cy_px;
        }

        const FruitScoreResult fs = score_fruit_spots(f, local_mask, bb, canopy_px, cfg);
        const double conf = std::clamp(
            0.72 + 0.12 * std::min(1.5, std::abs(fs.combo - cfg.fruit_combo_thresh)) +
                0.08 * std::min(1.0, trunk_dl / 80.0),
            0.55, 0.99);
        trees.push_back({cx, cy, trunk_cx, trunk_cy, fs.is_fruit, conf, fs.dot_count, bb});
        return true;
    };

    const int min_comp_area = std::max(36, static_cast<int>(std::lround(cfg.min_canopy_area_ratio * a_ref)));
    for (std::size_t i = 0; i < canopy_cc.stats.size(); ++i) {
        const auto& st = canopy_cc.stats[i];
        if (st.area < min_comp_area) {
            continue;
        }
        const int cid = static_cast<int>(i + 1u);
        const Rect bb{st.x, st.y, st.w, st.h};
        std::vector<std::uint8_t> local_mask(static_cast<std::size_t>(st.w * st.h), 0);
        std::vector<float> h_vals, s_vals, v_vals, l_vals;
        h_vals.reserve(static_cast<std::size_t>(st.area));
        s_vals.reserve(static_cast<std::size_t>(st.area));
        v_vals.reserve(static_cast<std::size_t>(st.area));
        l_vals.reserve(static_cast<std::size_t>(st.area));
        int near_w_cnt = 0;

        for (int r = 0; r < st.h; ++r) {
            const auto off = static_cast<std::size_t>(st.y + r) * static_cast<std::size_t>(w) +
                             static_cast<std::size_t>(st.x);
            const auto moff = static_cast<std::size_t>(r) * static_cast<std::size_t>(st.w);
            for (int c = 0; c < st.w; ++c) {
                const auto idx = off + static_cast<std::size_t>(c);
                if (canopy_cc.labels[idx] == cid) {
                    local_mask[moff + static_cast<std::size_t>(c)] = 1;
                    h_vals.push_back(static_cast<float>(f.h_u8[idx]));
                    s_vals.push_back(static_cast<float>(f.s_u8[idx]));
                    v_vals.push_back(static_cast<float>(f.v_u8[idx]));
                    l_vals.push_back(static_cast<float>(f.l_u8[idx]));
                    if (near_w_7[idx] != 0) ++near_w_cnt;
                }
            }
        }
        const double med_s = median_inplace(s_vals);
        const bool high_sat = has_tree_s_med && (med_s - tree_s_med) >= 36.0;
        const double area_d = static_cast<double>(st.area);

        if (area_d > 1.52 * a_ref || static_cast<double>(std::max(st.w, st.h)) > 1.48 * canopy_px) {
            const double ar_c = static_cast<double>(st.w) / static_cast<double>(std::max(1, st.h));
            const double med_h_c = median_inplace(h_vals);

            if (!high_sat) {
                const auto parts = try_split_cluster(local_mask, st.w, st.h, canopy_px);
                if (!parts.empty()) {
                    // 竖排紧贴单树宽连片树冠：最底端有细暗树干且无宽墙/屋脊时，上方被遮挡子块免检树干。
                    bool vert_row_ok = false;
                    if (st.h >= st.w && static_cast<double>(st.w) <= 1.38 * canopy_px &&
                        static_cast<double>(st.h) >= 1.75 * canopy_px &&
                        med_h_c >= 24.0 && med_h_c <= 72.0 &&
                        !has_bright_roof_ridge(f, local_mask, bb)) {
                        const TrunkCheckResult btr = detect_trunk_below(f, bg_l, local_mask, bb);
                        vert_row_ok = btr.has_trunk && !btr.is_wide_wall;
                    }
                    const std::size_t before = trees.size();
                    bool ok_all = true;
                    for (const auto& pm : parts) {
                        int px0 = st.w, py0 = st.h, px1 = -1, py1 = -1, parea = 0;
                        for (int r = 0; r < st.h; ++r) {
                            const auto moff = static_cast<std::size_t>(r) * static_cast<std::size_t>(st.w);
                            for (int c = 0; c < st.w; ++c) {
                                if (pm[moff + static_cast<std::size_t>(c)] != 0) {
                                    px0 = std::min(px0, c);
                                    px1 = std::max(px1, c);
                                    py0 = std::min(py0, r);
                                    py1 = std::max(py1, r);
                                    ++parea;
                                }
                            }
                        }
                        if (parea <= 0) {
                            ok_all = false;
                            break;
                        }
                        const int pw_p = px1 - px0 + 1;
                        const int ph_p = py1 - py0 + 1;
                        std::vector<std::uint8_t> sub_pm(static_cast<std::size_t>(pw_p * ph_p), 0);
                        for (int r = 0; r < ph_p; ++r) {
                            const auto src_off = static_cast<std::size_t>(py0 + r) * static_cast<std::size_t>(st.w) +
                                                 static_cast<std::size_t>(px0);
                            const auto dst_off = static_cast<std::size_t>(r) * static_cast<std::size_t>(pw_p);
                            std::copy_n(pm.data() + src_off, pw_p, sub_pm.data() + dst_off);
                        }
                        const bool occluded_above = vert_row_ok && ((py1 + 1) < st.h - 2);
                        if (!eval_single(sub_pm, {st.x + px0, st.y + py0, pw_p, ph_p}, parea, occluded_above)) {
                            ok_all = false;
                            break;
                        }
                    }
                    if (ok_all) {
                        continue;
                    }
                    trees.resize(before);
                }
            }

            // 排除 <0.90*a_ref 碎片、极窄紫红崖影 (H>=150)、木桥与孤立窄棕木桩。
            if (area_d < 0.90 * a_ref) {
                continue;
            }
            const double sym_ar = std::max(ar_c, 1.0 / std::max(1e-4, ar_c));
            if (med_h_c >= 150.0 &&
                std::min(st.w, st.h) <= std::max(14, static_cast<int>(std::lround(0.75 * canopy_px))) &&
                sym_ar >= 2.2) {
                continue;
            }
            const double near_w_ratio = static_cast<double>(near_w_cnt) / static_cast<double>(std::max(1, st.area));
            if ((ar_c >= 3.2 && st.h <= 14 && med_h_c <= 26.0) ||
                (med_h_c >= 10.0 && med_h_c <= 26.0 && sym_ar >= 2.4 && near_w_ratio > 0.20) ||
                (area_d < 1.25 * a_ref && med_h_c <= 22.0 && std::min(st.w, st.h) <= 24)) {
                continue;
            }

            // 高曝光亮绿单/双棵树回收（保留高饱和绿顶屋、暗角真屋、棕屋与大木栈桥）。
            if (!high_sat && med_h_c >= 34.0 && med_h_c <= 72.0 && area_d <= 2.35 * a_ref) {
                const double med_v_c = median_inplace(v_vals);
                const double med_l_c = median_inplace(l_vals);
                if (med_v_c >= 175.0 && med_l_c >= 165.0 && !has_bright_roof_ridge(f, local_mask, bb)) {
                    const TrunkCheckResult trc = detect_trunk_below(f, bg_l, local_mask, bb);
                    if (!trc.is_wide_wall) {
                        if (area_d <= 1.72 * a_ref && ar_c >= 0.58 && ar_c <= 1.72 && trc.has_trunk) {
                            const FruitScoreResult fsc = score_fruit_spots(f, local_mask, bb, canopy_px, cfg);
                            const double cx_c = st.cx;
                            const double cy_c = st.cy + static_cast<double>(st.h) * 0.12;
                            const double conf_c = std::clamp(0.68 + 0.08 * std::min(1.0, trc.dl_val / 80.0), 0.55, 0.95);
                            trees.push_back({cx_c, cy_c, trc.cx_px, trc.cy_px, fsc.is_fruit, conf_c, fsc.dot_count, bb});
                        }
                        continue;
                    }
                }
            }
            add_bldg(bb, high_sat ? 0.92 : 0.85, st.area, local_mask);
            continue;
        }

        if (!eval_single(local_mask, bb, st.area, false)) {
            const double sol = contour_solidity(local_mask, st.w, st.h);
            const TrunkCheckResult tr = detect_trunk_below(f, bg_l, local_mask, bb);
            if (area_d >= 1.15 * a_ref && (high_sat || tr.is_wide_wall || sol < 0.88)) {
                add_bldg(bb, high_sat ? 0.90 : 0.82, st.area, local_mask);
            }
        }
    }

    // 非绿建筑识别：剔除雪地/亮沙滩/冷蓝紫蓝崖影，严格保留河东青屋 (H≈88, S≈105, A≈103, B≈123)。
    {
        std::vector<std::uint8_t> other(n, 0);
        for (std::size_t i = 0; i < n; ++i) {
            if (f.valid[i] != 0 && obj_water[i] == 0 && canopy_bool[i] == 0 && !is_grid_line_px(i) &&
                f.s_u8[i] >= 76 && f.v_u8[i] >= 75 && dc_bg[i] >= 15.0f) {
                other[i] = 1;
            }
        }
        other = morph_open_u8(morph_close_u8(other, w, h, 5), w, h, 3);
        const LabeledCC occ = connected_components_8(other, w, h);

        for (std::size_t i = 0; i < occ.stats.size(); ++i) {
            const auto& st = occ.stats[i];
            if (static_cast<double>(st.area) < 1.2 * a_ref) continue;
            const double ar = static_cast<double>(st.w) / static_cast<double>(std::max(1, st.h));
            if (ar < 0.32 || ar > 2.8) continue;

            const int cid = static_cast<int>(i + 1u);
            std::vector<std::uint8_t> sub(static_cast<std::size_t>(st.w * st.h), 0);
            std::vector<float> hv, sv, vv, lv, av, bv;
            hv.reserve(static_cast<std::size_t>(st.area));
            sv.reserve(static_cast<std::size_t>(st.area));
            vv.reserve(static_cast<std::size_t>(st.area));
            lv.reserve(static_cast<std::size_t>(st.area));
            av.reserve(static_cast<std::size_t>(st.area));
            bv.reserve(static_cast<std::size_t>(st.area));
            int near_cnt = 0;

            for (int r = 0; r < st.h; ++r) {
                const auto off = static_cast<std::size_t>(st.y + r) * static_cast<std::size_t>(w) +
                                 static_cast<std::size_t>(st.x);
                const auto soff = static_cast<std::size_t>(r) * static_cast<std::size_t>(st.w);
                for (int c = 0; c < st.w; ++c) {
                    const auto idx = off + static_cast<std::size_t>(c);
                    if (occ.labels[idx] == cid) {
                        sub[soff + static_cast<std::size_t>(c)] = 1;
                        hv.push_back(static_cast<float>(f.h_u8[idx]));
                        sv.push_back(static_cast<float>(f.s_u8[idx]));
                        vv.push_back(static_cast<float>(f.v_u8[idx]));
                        lv.push_back(static_cast<float>(f.l_u8[idx]));
                        av.push_back(static_cast<float>(f.a_u8[idx]));
                        bv.push_back(static_cast<float>(f.b_u8[idx]));
                        if (near_w_7[idx] != 0) ++near_cnt;
                    }
                }
            }
            const std::vector<std::uint8_t> sub_filled = fill_external_holes(sub, st.w, st.h);
            int filled_area = 0;
            std::vector<float> fill_s_vals;
            fill_s_vals.reserve(static_cast<std::size_t>(st.w * st.h));
            for (int r = 0; r < st.h; ++r) {
                const auto off = static_cast<std::size_t>(st.y + r) * static_cast<std::size_t>(w) +
                                 static_cast<std::size_t>(st.x);
                const auto soff = static_cast<std::size_t>(r) * static_cast<std::size_t>(st.w);
                for (int c = 0; c < st.w; ++c) {
                    if (sub_filled[soff + static_cast<std::size_t>(c)] != 0) {
                        ++filled_area;
                        fill_s_vals.push_back(static_cast<float>(f.s_u8[off + static_cast<std::size_t>(c)]));
                    }
                }
            }
            if (static_cast<double>(filled_area) < 1.8 * a_ref) continue;

            const double med_h = median_inplace(hv);
            const double med_s = median_inplace(sv);
            const double med_v = median_inplace(vv);
            const double fill_s = median_inplace(fill_s_vals);
            const double med_l = median_inplace(lv);
            const double med_a = median_inplace(av);
            const double med_b = median_inplace(bv);

            if (med_s < 48.0 || fill_s < 48.0) continue;
            if (med_h >= 15.0 && med_h <= 25.0 && med_v >= 205.0 && med_l >= 190.0 && med_s < 98.0) continue;
            if (med_h >= 100.0 && med_v >= 215.0 && med_a >= 118.0) continue;
            if (med_h >= 100.0 && med_h <= 140.0 && med_a >= 125.0 && med_b <= 112.0 &&
                (ar >= 1.05 || med_h >= 115.0 || med_a >= 134.0)) {
                continue;
            }
            const double near_ratio = static_cast<double>(near_cnt) / static_cast<double>(std::max(1, st.area));
            if ((ar >= 3.2 && st.h <= 14 && med_h <= 26.0) || (med_h >= 10.0 && med_h <= 26.0 && near_ratio > 0.25)) {
                continue;
            }
            if (med_h >= 72.0 && med_h <= 122.0 && near_ratio > 0.45 && !(ar >= 0.45 && ar <= 2.2)) {
                continue;
            }
            if (contour_solidity(sub_filled, st.w, st.h) < 0.50) continue;

            add_bldg({st.x, st.y, st.w, st.h}, 0.85, st.area, sub);
        }
    }

    // 按行分箱确定性排序并生成稳定编号。
    const double row_bin = std::max(8.0, canopy_px * 0.6);
    std::sort(trees.begin(), trees.end(), [&](const TreeCand& a, const TreeCand& b) {
        const int ra = static_cast<int>(std::floor(a.y_px / row_bin));
        const int rb = static_cast<int>(std::floor(b.y_px / row_bin));
        return (ra != rb) ? (ra < rb) : (a.x_px < b.x_px);
    });
    std::sort(buildings.begin(), buildings.end(), [&](const BldgCand& a, const BldgCand& b) {
        const int ra = static_cast<int>(std::floor(a.y_px / row_bin));
        const int rb = static_cast<int>(std::floor(b.y_px / row_bin));
        return (ra != rb) ? (ra < rb) : (a.x_px < b.x_px);
    });

    ClassicalObjectsStage stage{};
    stage.tile_px = tile_px;
    stage.gw = gw;
    stage.gh = gh;
    stage.canopy_px = canopy_px;
    stage.f = std::move(f);
    stage.exterior_ocean_mask = std::move(exterior_ocean_mask);
    stage.trees = std::move(trees);
    stage.buildings = std::move(buildings);
    return stage;
}

} // namespace petit::nav::voxel_detail
