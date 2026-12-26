#include "petit/water_vision.hpp"
#include "water_internal.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

#include "petit/coastal_contour.hpp"
#include "petit/illuminant.hpp"

namespace petit {

using namespace water_detail;

CoastalSceneSegment build_coastal_scene_from_unified_seg(const ImageView& frame_bgr,
                                                         const CoastalUnifiedSegResult& seg,
                                                         const CoordMapper* mapper) {
    CoastalSceneSegment out{};
    if (frame_bgr.empty() || frame_bgr.channels() < 3 ||
        seg.deep_ocean_mask.empty() || seg.wooden_pier_mask.empty()) {
        out.fallback_reason = CoastalSegFallbackReason::InferenceFailed;
        return out;
    }

    auto to_work_mask = [](const Image& src) -> Image {
        if (src.empty() || src.channels() != 1) {
            return Image(kWorkW, kWorkH, 1, 0);
        }
        return (src.width() == kWorkW && src.height() == kWorkH)
                   ? src.clone()
                   : resize(src.view(), kWorkW, kWorkH, InterpMode::Nearest);
    };

    const Image hud_valid = build_hud_valid_mask_small(kWorkW, kWorkH, /*bazaar_layout=*/false, mapper);
    const int total_valid = std::max(1, count_nonzero(hud_valid.view()));

    Image deep_m = to_work_mask(seg.deep_ocean_mask);
    Image shoal_m = to_work_mask(seg.shallow_shoal_mask);
    Image sand_m = to_work_mask(seg.beach_sand_mask);
    Image pier_m = to_work_mask(seg.wooden_pier_mask);

    // 同步施加 HUD 遮罩并强制执行 4 类前景掩膜逐像素互斥（pier / deep / shoal / sand / HUD 零重叠），
    // 且严禁将 shallow_shoal 混入深海掩膜破坏深海墙铁律。
    int deep_px = 0;
    int shoal_px = 0;
    int pier_px = 0;
    for (int y = 0; y < kWorkH; ++y) {
        const std::uint8_t* vr = hud_valid.row(y);
        std::uint8_t* dr = deep_m.row(y);
        std::uint8_t* shr = shoal_m.row(y);
        std::uint8_t* sr = sand_m.row(y);
        std::uint8_t* pr = pier_m.row(y);
        for (int x = 0; x < kWorkW; ++x) {
            if (vr[x] == 0u) {
                dr[x] = 0u;
                shr[x] = 0u;
                sr[x] = 0u;
                pr[x] = 0u;
                continue;
            }
            if (pr[x] != 0u) {
                pr[x] = 255u;
                dr[x] = 0u;
                shr[x] = 0u;
                sr[x] = 0u;
                ++pier_px;
            } else if (dr[x] != 0u) {
                dr[x] = 255u;
                shr[x] = 0u;
                sr[x] = 0u;
                ++deep_px;
            } else if (shr[x] != 0u) {
                shr[x] = 255u;
                sr[x] = 0u;
                ++shoal_px;
            } else if (sr[x] != 0u) {
                sr[x] = 255u;
            }
        }
    }

    const double deep_ratio = static_cast<double>(deep_px) / static_cast<double>(total_valid);
    const double pier_ratio = static_cast<double>(pier_px) / static_cast<double>(total_valid);
    const double full_tidal_ratio = static_cast<double>(shoal_px) / static_cast<double>(total_valid);

    out.from_onnx = true;
    out.used_coastal_seg_onnx = true;
    out.used_beach_seg_onnx = true;
    out.fallback_reason = CoastalSegFallbackReason::None;

    // 深海墙严格只含 deep_ocean，绝不混入 shallow_shoal。
    out.ocean.from_onnx = true;
    out.ocean.mask_small = deep_m.clone();
    out.ocean.pre_tidal_mask_small = deep_m.clone();
    out.ocean.ocean_area_720 = static_cast<int>(std::lround(deep_px * kAreaTo720));
    out.ocean.strict_area_720 = out.ocean.ocean_area_720;
    out.ocean.ocean_ratio = deep_ratio;
    out.ocean.pre_tidal_ocean_ratio = deep_ratio;
    out.ocean.mode = (out.ocean.ocean_area_720 >= 8000) ? OceanLightingMode::DeepOcean : OceanLightingMode::None;
    out.raw_deep_mask_small = std::move(deep_m);
    out.raw_deep_ocean_ratio = deep_ratio;

    out.pier_mask_small = std::move(pier_m);
    out.pier_ratio = pier_ratio;

    out.beach_shoal_mask_small = shoal_m.clone();
    out.tidal_mask_small = std::move(shoal_m);
    out.tidal_ratio = full_tidal_ratio;
    if (shoal_px >= 40) {
        out.ocean.used_tidal_branch = true;
        const int fx0 = std::clamp(static_cast<int>(std::lround(kWorkW * 0.36)), 0, kWorkW - 1);
        const int fx1 = std::clamp(static_cast<int>(std::lround(kWorkW * 0.64)), fx0 + 1, kWorkW);
        const int fy0 = std::clamp(static_cast<int>(std::lround(kWorkH * 0.44)), 0, kWorkH - 1);
        const int fy1 = std::clamp(static_cast<int>(std::lround(kWorkH * 0.76)), fy0 + 1, kWorkH);
        int feet_valid = 0;
        int feet_tidal = 0;
        for (int y = fy0; y < fy1; ++y) {
            const std::uint8_t* vr = hud_valid.row(y);
            const std::uint8_t* tr = out.tidal_mask_small.row(y);
            for (int x = fx0; x < fx1; ++x) {
                if (vr[x] == 0u) continue;
                ++feet_valid;
                if (tr[x] != 0u) ++feet_tidal;
            }
        }
        const double feet_tidal_ratio =
            (feet_valid > 0) ? (static_cast<double>(feet_tidal) / static_cast<double>(feet_valid)) : 0.0;
        out.on_tidal_flat =
            (feet_tidal_ratio >= 0.15) || (full_tidal_ratio >= 0.20 && feet_tidal_ratio >= 0.06);
        if ((out.on_tidal_flat || full_tidal_ratio >= 0.08) && out.raw_deep_ocean_ratio < 0.015) {
            out.used_tidal_fallback = true;
        }
    } else {
        out.on_tidal_flat = false;
    }

    out.beach_sand_mask_small = std::move(sand_m);
    populate_inland_surface_ratios(frame_bgr, mapper, out);

    // 用 5 类模型直出的沙滩掩膜在非水有效陆地区精确接管 beach_sand_ratio（口径与双网融合一致）。
    const int sand_y0 = kWorkH * 18 / 100;
    const int sand_y1 = kWorkH * 86 / 100;
    int band_land_total = 0;
    int band_sand_cnt = 0;
    int all_land_total = 0;
    int all_sand_cnt = 0;
    for (int y = 0; y < kWorkH; ++y) {
        const std::uint8_t* vr = hud_valid.row(y);
        const std::uint8_t* orow = out.ocean.mask_small.row(y);
        const std::uint8_t* prow = out.pier_mask_small.row(y);
        const std::uint8_t* trow = out.tidal_mask_small.row(y);
        const std::uint8_t* srow = out.beach_sand_mask_small.row(y);
        const bool in_band = (y >= sand_y0 && y < sand_y1);
        for (int x = 0; x < kWorkW; ++x) {
            if (vr[x] == 0u || orow[x] != 0u || prow[x] != 0u || trow[x] != 0u) {
                continue;
            }
            ++all_land_total;
            if (srow[x] != 0u) ++all_sand_cnt;
            if (in_band) {
                ++band_land_total;
                if (srow[x] != 0u) ++band_sand_cnt;
            }
        }
    }
    if (band_land_total >= 40) {
        out.beach_sand_ratio = static_cast<double>(band_sand_cnt) / static_cast<double>(band_land_total);
    } else if (all_land_total >= 40) {
        out.beach_sand_ratio = static_cast<double>(all_sand_cnt) / static_cast<double>(all_land_total);
    } else {
        out.beach_sand_ratio = 0.0;
    }
    return out;
}

CoastalSceneSegment build_coastal_scene_from_onnx_seg(const ImageView& frame_bgr,
                                                      const CoastalSegResult& seg,
                                                      const CoordMapper* mapper,
                                                      const BeachSegResult* beach_seg_res) {
    if (seg.is_unified_5class) {
        CoastalUnifiedSegResult unified{};
        unified.deep_ocean_mask = seg.ocean_mask.clone();
        unified.shallow_shoal_mask = seg.shallow_shoal_mask.clone();
        unified.beach_sand_mask = seg.beach_sand_mask.clone();
        unified.wooden_pier_mask = seg.pier_mask.clone();
        unified.src_width = seg.src_width;
        unified.src_height = seg.src_height;
        unified.grid_width = seg.grid_width;
        unified.grid_height = seg.grid_height;
        unified.from_model = seg.from_onnx;
        return build_coastal_scene_from_unified_seg(frame_bgr, unified, mapper);
    }
    CoastalSceneSegment out{};
    if (frame_bgr.empty() || frame_bgr.channels() < 3 || seg.ocean_mask.empty() || seg.pier_mask.empty()) {
        out.fallback_reason = CoastalSegFallbackReason::InferenceFailed;
        return out;
    }

    const Image hud_valid = build_hud_valid_mask_small(kWorkW, kWorkH, /*bazaar_layout=*/false, mapper);
    const int total_valid = std::max(1, count_nonzero(hud_valid.view()));

    Image ocean_m = (seg.ocean_mask.width() == kWorkW && seg.ocean_mask.height() == kWorkH)
                        ? seg.ocean_mask.clone()
                        : resize(seg.ocean_mask.view(), kWorkW, kWorkH, InterpMode::Nearest);
    Image pier_m = (seg.pier_mask.width() == kWorkW && seg.pier_mask.height() == kWorkH)
                       ? seg.pier_mask.clone()
                       : resize(seg.pier_mask.view(), kWorkW, kWorkH, InterpMode::Nearest);
    int ocean_px = 0;
    int pier_px = 0;
    for (int y = 0; y < kWorkH; ++y) {
        const std::uint8_t* vr = hud_valid.row(y);
        std::uint8_t* orow = ocean_m.row(y);
        std::uint8_t* prow = pier_m.row(y);
        for (int x = 0; x < kWorkW; ++x) {
            if (vr[x] == 0) {
                orow[x] = 0;
                prow[x] = 0;
            } else {
                if (orow[x] != 0) ++ocean_px;
                if (prow[x] != 0) ++pier_px;
            }
        }
    }

    out.from_onnx = true;
    out.used_coastal_seg_onnx = true;
    out.fallback_reason = CoastalSegFallbackReason::None;
    out.ocean.from_onnx = true;
    out.ocean.mask_small = std::move(ocean_m);
    out.ocean.ocean_area_720 = static_cast<int>(std::lround(ocean_px * kAreaTo720));
    out.ocean.strict_area_720 = out.ocean.ocean_area_720;
    out.ocean.ocean_ratio = static_cast<double>(ocean_px) / static_cast<double>(total_valid);
    out.ocean.mode = (out.ocean.ocean_area_720 >= 8000)
                         ? OceanLightingMode::DeepOcean
                         : OceanLightingMode::None;
    out.raw_deep_mask_small = out.ocean.mask_small.clone();
    out.raw_deep_ocean_ratio = out.ocean.ocean_ratio;
    out.pier_mask_small = std::move(pier_m);
    out.pier_ratio = static_cast<double>(pier_px) / static_cast<double>(total_valid);

    // ONNX 推理成功时默认信任模型输出的海面与木码头掩膜（仅施加 HUD 遮罩），
    // 但若实帧被独立像素级判定为「夜间青绿星草内陆」（无真深海蓝锚点 + 大片青绿星草 + 暖黄五角星斑），
    // 必须彻底清零被 ONNX 误判为深海的假海洋掩膜，防止 patrol 误以为身处海岸浅滩而永远滞留内陆。
    const Image small = downsample_work(frame_bgr);
    if (!small.empty()) {
        const Image hsv = bgr_to_hsv(small.view());
        if (out.raw_deep_ocean_ratio >= 0.015 &&
            is_night_star_grass_inland_raw(small.view(), hsv.view(), out.pier_mask_small.view())) {
            out.ocean.mask_small = Image(kWorkW, kWorkH, 1, 0);
            out.ocean.pre_tidal_mask_small = Image(kWorkW, kWorkH, 1, 0);
            out.ocean.ocean_area_720 = 0;
            out.ocean.strict_area_720 = 0;
            out.ocean.ocean_ratio = 0.0;
            out.ocean.pre_tidal_ocean_ratio = 0.0;
            out.ocean.mode = OceanLightingMode::None;
            out.raw_deep_mask_small = Image(kWorkW, kWorkH, 1, 0);
            out.raw_deep_ocean_ratio = 0.0;
            out.tidal_mask_small = Image(kWorkW, kWorkH, 1, 0);
            out.tidal_ratio = 0.0;
            out.on_tidal_flat = false;
        } else if (out.raw_deep_ocean_ratio > 0.0) {
            // 连通海域核心门控（替代 R126 逐像素盲挖）：
            // 对 ONNX 海洋掩膜做 8-连通分量分析——仅剔除「纯绿占比 >=55% 且缺乏真实非绿深海核心」的孤立草坪误检块；
            // 与真实深海无缝连通的日出/黄昏金绿浅海或翠绿近岸水带属于同一片连续海域，完整保留不挖洞，
            // 杜绝将黄昏浅海从海面掩膜挖空并反手归为 31% 假草地把 P/PD 按死在海墙上。
            std::vector<std::uint8_t> vis(static_cast<std::size_t>(kWorkW * kWorkH), 0u);
            std::vector<int> queue;
            queue.reserve(4096);
            int kept_ocean_px = 0;
            const int min_core_px = area_from_720(3500);
            for (int sy = 0; sy < kWorkH; ++sy) {
                const std::uint8_t* srow = out.ocean.mask_small.row(sy);
                for (int sx = 0; sx < kWorkW; ++sx) {
                    const int sidx = sy * kWorkW + sx;
                    if (srow[sx] == 0u || vis[static_cast<std::size_t>(sidx)] != 0u) continue;
                    queue.clear();
                    queue.push_back(sidx);
                    vis[static_cast<std::size_t>(sidx)] = 1u;
                    int green_px = 0;
                    for (std::size_t head = 0; head < queue.size(); ++head) {
                        const int idx = queue[head];
                        const int cx = idx % kWorkW;
                        const int cy = idx / kWorkW;
                        const std::uint8_t* bp = small.row(cy) + cx * 3;
                        const std::uint8_t* hp = hsv.row(cy) + cx * 3;
                        const int b = bp[0], g = bp[1], r = bp[2];
                        const int h = hp[0], s = hp[1], v = hp[2];
                        if (h >= 36 && h <= 78 && s >= 80 && v >= 45 && (g - r) >= 12 && (g - b) >= 14) {
                            ++green_px;
                        }
                        for (int dy = -1; dy <= 1; ++dy) {
                            const int ny = cy + dy;
                            if (ny < 0 || ny >= kWorkH) continue;
                            const std::uint8_t* nrow = out.ocean.mask_small.row(ny);
                            for (int dx = -1; dx <= 1; ++dx) {
                                if (dx == 0 && dy == 0) continue;
                                const int nx = cx + dx;
                                if (nx < 0 || nx >= kWorkW) continue;
                                const int nidx = ny * kWorkW + nx;
                                if (nrow[nx] != 0u && vis[static_cast<std::size_t>(nidx)] == 0u) {
                                    vis[static_cast<std::size_t>(nidx)] = 1u;
                                    queue.push_back(nidx);
                                }
                            }
                        }
                    }
                    const int comp_px = static_cast<int>(queue.size());
                    const int true_sea_px = comp_px - green_px;
                    const double green_ratio =
                        static_cast<double>(green_px) / static_cast<double>(std::max(1, comp_px));
                    const bool is_isolated_green_fp =
                        (green_px > 0) && (green_ratio >= 0.55) &&
                        (true_sea_px < std::max(comp_px / 3, min_core_px));
                    if (is_isolated_green_fp) {
                        for (const int idx : queue) {
                            const int cx = idx % kWorkW;
                            const int cy = idx / kWorkW;
                            out.ocean.mask_small.row(cy)[cx] = 0u;
                            out.raw_deep_mask_small.row(cy)[cx] = 0u;
                        }
                    } else {
                        kept_ocean_px += comp_px;
                    }
                }
            }
            if (kept_ocean_px < ocean_px) {
                out.ocean.ocean_area_720 = static_cast<int>(std::lround(kept_ocean_px * kAreaTo720));
                out.ocean.strict_area_720 = out.ocean.ocean_area_720;
                out.ocean.ocean_ratio = static_cast<double>(kept_ocean_px) / static_cast<double>(total_valid);
                out.raw_deep_ocean_ratio = out.ocean.ocean_ratio;
                out.ocean.mode = (out.ocean.ocean_area_720 >= 8000)
                                     ? OceanLightingMode::DeepOcean
                                     : OceanLightingMode::None;
            }
        }
        int grass_cnt = 0;
        int snow_cnt = 0;
        for (int y = 0; y < kWorkH; ++y) {
            const std::uint8_t* vr = hud_valid.row(y);
            const std::uint8_t* br = small.row(y);
            const std::uint8_t* hr = hsv.row(y);
            for (int x = 0; x < kWorkW; ++x) {
                if (vr[x] == 0) continue;
                const int b = br[x * 3 + 0];
                const int g = br[x * 3 + 1];
                const int r = br[x * 3 + 2];
                const int h = hr[x * 3 + 0];
                const int s = hr[x * 3 + 1];
                const int v = hr[x * 3 + 2];
                if (h >= 34 && h <= 74 && s >= 75 && v >= 55 && g >= r + 8 && g >= b + 12) ++grass_cnt;
                if (v >= 150 && s < 60 && b >= r - 6 && b >= g - 6) ++snow_cnt;
            }
        }
        const double grass_r = static_cast<double>(grass_cnt) / static_cast<double>(total_valid);
        const double cool_snow_r = static_cast<double>(snow_cnt) / static_cast<double>(total_valid);
        detect_connected_tidal_flat(small.view(), hsv.view(), hud_valid.view(), grass_r, cool_snow_r,
                                    /*allow_nav_merge=*/false, out);
    }
    populate_inland_surface_ratios(frame_bgr, mapper, out);
    if (beach_seg_res != nullptr && !beach_seg_res->class_mask.empty()) {
        fuse_beach_seg_into_coastal_scene(frame_bgr, *beach_seg_res, mapper, out);
    }
    return out;
}

bool needs_beach_seg_synergy(const ImageView& frame_bgr,
                             const CoastalSceneSegment& base_scene,
                             bool force_beach_seg) {
    return needs_beach_seg_synergy_impl(frame_bgr, base_scene, force_beach_seg);
}

void apply_beach_seg_synergy_if_needed(const ImageView& frame_bgr,
                                       CoastalSceneSegment& scene,
                                       const BeachSegmenterAI* beach_seg,
                                       const CoordMapper* mapper,
                                       bool force_beach_seg) {
    if (!scene.used_coastal_seg_onnx || scene.used_beach_seg_onnx) {
        return;
    }
    if (!needs_beach_seg_synergy_impl(frame_bgr, scene, force_beach_seg)) {
        return;
    }
    if (beach_seg == nullptr || !beach_seg->ready()) {
        return;
    }
    // 严格串行调用 beach_seg（严禁 std::async 并发超配 budget==1 单核硬上限）。
    if (const auto bseg = beach_seg->segment(frame_bgr, BeachSegmenterAI::kInputW, BeachSegmenterAI::kInputH);
        bseg.has_value() && !bseg->class_mask.empty()) {
        fuse_beach_seg_into_coastal_scene(frame_bgr, *bseg, mapper, scene);
    }
}

CoastalSceneSegment segment_coastal_scene(const ImageView& frame_bgr,
                                          const CoastalSegmenterAI* seg_ai,
                                          const CoordMapper* mapper,
                                          bool allow_onnx,
                                          const BeachSegmenterAI* beach_seg,
                                          bool force_beach_seg) {
    CoastalSceneSegment out{};
    if (frame_bgr.empty() || frame_bgr.channels() < 3) {
        out.fallback_reason = allow_onnx ? CoastalSegFallbackReason::ModelNotReady
                                         : CoastalSegFallbackReason::OnnxDisabled;
        return out;
    }

    CoastalSegFallbackReason fb_reason = CoastalSegFallbackReason::ModelNotReady;
    if (!allow_onnx) {
        fb_reason = CoastalSegFallbackReason::OnnxDisabled;
    } else if (seg_ai != nullptr && seg_ai->is_unified_5class()) {
        // 5 类合并轻分割直通路径：单次推理覆盖深海/浅滩/沙滩/木码头，彻底跳过 beach_seg 二次推理与双网融合。
        if (const auto useg = seg_ai->unified_segmenter()->segment(frame_bgr, kWorkW, kWorkH);
            useg.has_value() && !useg->deep_ocean_mask.empty() && !useg->wooden_pier_mask.empty()) {
            return build_coastal_scene_from_unified_seg(frame_bgr, *useg, mapper);
        }
        fb_reason = CoastalSegFallbackReason::InferenceFailed;
    } else if (seg_ai != nullptr && seg_ai->ready()) {
        if (const auto seg = seg_ai->segment(frame_bgr, kWorkW, kWorkH, 0.50, 0.50);
            seg.has_value() && !seg->ocean_mask.empty() && !seg->pier_mask.empty()) {
            CoastalSceneSegment scene = build_coastal_scene_from_onnx_seg(frame_bgr, *seg, mapper, nullptr);
            apply_beach_seg_synergy_if_needed(frame_bgr, scene, beach_seg, mapper, force_beach_seg);
            return scene;
        }
        fb_reason = CoastalSegFallbackReason::InferenceFailed;
    }

    // 显式关闭 ONNX、模型未就绪或推理失败时无缝回退纯 C++ 海面与木码头分割，并记录可观测回退原因。
    out.ocean = segment_open_ocean(frame_bgr, mapper);
    if (out.ocean.used_tidal_branch) {
        out.raw_deep_mask_small = out.ocean.pre_tidal_mask_small.clone();
        out.raw_deep_ocean_ratio = out.ocean.pre_tidal_ocean_ratio;
        out.used_tidal_fallback = true;
    } else {
        out.raw_deep_mask_small = out.ocean.mask_small.clone();
        out.raw_deep_ocean_ratio = out.ocean.ocean_ratio;
    }
    refine_nearshore_and_tidal_masks(frame_bgr, mapper, out);
    if (out.ocean.ocean_ratio >= 0.03) {
        out.pier_mask_small = segment_wooden_pier(frame_bgr, out.ocean.mask_small.view());
    } else {
        out.pier_mask_small = Image(kWorkW, kWorkH, 1, 0);
    }
    const int pier_px = count_nonzero(out.pier_mask_small.view());
    out.pier_ratio = static_cast<double>(pier_px) / static_cast<double>(kWorkW * kWorkH);
    out.from_onnx = false;
    out.used_coastal_seg_onnx = false;
    out.ocean.from_onnx = false;
    out.fallback_reason = fb_reason;
    populate_inland_surface_ratios(frame_bgr, mapper, out);
    return out;
}

OceanSegmentResult build_fish_shadow_ocean_mask(const CoastalSceneSegment& sc) {
    OceanSegmentResult fo = sc.ocean;
    // 鱼影只在真正的海面生成：优先使用纯深海 raw_deep_mask_small，其次 pre_tidal_mask_small，最后才用 ocean.mask_small。
    if (!sc.raw_deep_mask_small.empty() && sc.raw_deep_mask_small.channels() == 1) {
        fo.mask_small = sc.raw_deep_mask_small.clone();
        fo.ocean_ratio = sc.raw_deep_ocean_ratio;
    } else if (!sc.ocean.pre_tidal_mask_small.empty() && sc.ocean.pre_tidal_mask_small.channels() == 1) {
        fo.mask_small = sc.ocean.pre_tidal_mask_small.clone();
        fo.ocean_ratio = sc.ocean.pre_tidal_ocean_ratio;
    } else if (!sc.ocean.mask_small.empty() && sc.ocean.mask_small.channels() == 1) {
        fo.mask_small = sc.ocean.mask_small.clone();
    }

    if (fo.mask_small.empty() || fo.mask_small.channels() != 1) {
        return fo;
    }

    const int mw = fo.mask_small.width();
    const int mh = fo.mask_small.height();
    bool subtracted_non_fish = false;
    auto subtract_mask = [&](const ImageView& m) {
        if (m.empty() || m.channels() != 1) return;
        Image resized_owned;
        ImageView mv = m;
        if (mv.width() != mw || mv.height() != mh) {
            resized_owned = resize(m, mw, mh, InterpMode::Nearest);
            mv = resized_owned.view();
        }
        for (int y = 0; y < mh; ++y) {
            const std::uint8_t* mr = mv.row(y);
            std::uint8_t* dst = fo.mask_small.row(y);
            for (int x = 0; x < mw; ++x) {
                if (mr[x] != 0) {
                    if (dst[x] != 0) {
                        dst[x] = 0;
                    }
                    subtracted_non_fish = true;
                }
            }
        }
    };

    // 严格扣除所有浅滩与沙滩掩膜，杜绝浅滩/沙滩误判鱼影。
    subtract_mask(sc.tidal_mask_small.view());
    subtract_mask(sc.beach_shoal_mask_small.view());
    subtract_mask(sc.beach_sand_mask_small.view());

    const int kept_px = count_nonzero(fo.mask_small.view());
    const double total_px = std::max(1.0, static_cast<double>(mw * mh));
    fo.ocean_area_720 = static_cast<int>(std::lround(kept_px * kAreaTo720));
    fo.strict_area_720 = fo.ocean_area_720;
    fo.ocean_ratio = std::min(fo.ocean_ratio, static_cast<double>(kept_px) / total_px);
    if (kept_px == 0) {
        fo.ocean_ratio = 0.0;
        fo.mode = OceanLightingMode::None;
    } else if (fo.ocean_ratio <= 0.0) {
        fo.ocean_ratio = static_cast<double>(kept_px) / total_px;
    }
    if (subtracted_non_fish || sc.used_tidal_fallback || sc.used_beach_seg_onnx || sc.ocean.used_tidal_branch) {
        // 阻止下游在纯 CV 路径里通过 segment_fish_water_candidates 把青绿浅滩再次补回鱼影水域。
        fo.used_tidal_branch = true;
    }
    return fo;
}

Image build_coastal_non_fish_exclusion_mask(const CoastalSceneSegment& sc,
                                            const ImageView& frame_bgr,
                                            const CoordMapper* mapper) {
    Image excl(kWorkW, kWorkH, 1, 0);
    bool any_marked = false;
    auto merge_mask = [&](const ImageView& m) {
        if (m.empty() || m.channels() != 1) return;
        Image resized_owned;
        ImageView mv = m;
        if (mv.width() != kWorkW || mv.height() != kWorkH) {
            resized_owned = resize(m, kWorkW, kWorkH, InterpMode::Nearest);
            mv = resized_owned.view();
        }
        for (int y = 0; y < kWorkH; ++y) {
            const std::uint8_t* src = mv.row(y);
            std::uint8_t* dst = excl.row(y);
            for (int x = 0; x < kWorkW; ++x) {
                if (src[x] != 0) {
                    dst[x] = 255;
                    any_marked = true;
                }
            }
        }
    };

    merge_mask(sc.pier_mask_small.view());
    merge_mask(sc.tidal_mask_small.view());
    merge_mask(sc.beach_shoal_mask_small.view());
    merge_mask(sc.beach_sand_mask_small.view());

    // 未触发 beach_seg 时（如高海面帧率保护快路或纯 CV 回退），用帧像素在非深海区补齐大块暖色沙滩排斥，
    // 严格要求连通面积 >= 3500px@720p 且不在深海掩膜内，绝不误伤深海中的金鱼描边小洞。
    if (!sc.used_beach_seg_onnx && !frame_bgr.empty() && frame_bgr.channels() >= 3) {
        const ImageView deep_ref =
            (!sc.raw_deep_mask_small.empty() && sc.raw_deep_mask_small.channels() == 1)
                ? sc.raw_deep_mask_small.view()
                : ((!sc.ocean.pre_tidal_mask_small.empty() && sc.ocean.pre_tidal_mask_small.channels() == 1)
                       ? sc.ocean.pre_tidal_mask_small.view()
                       : sc.ocean.mask_small.view());
        Image deep_owned;
        ImageView deep_v = deep_ref;
        if (!deep_v.empty() && (deep_v.width() != kWorkW || deep_v.height() != kWorkH)) {
            deep_owned = resize(deep_v, kWorkW, kWorkH, InterpMode::Nearest);
            deep_v = deep_owned.view();
        }
        const Image small = downsample_work(frame_bgr);
        if (!small.empty()) {
            const Image hsv = bgr_to_hsv(small.view());
            const Image valid = build_hud_valid_mask_small(kWorkW, kWorkH, /*bazaar_layout=*/false, mapper);
            Image sand_cand(kWorkW, kWorkH, 1, 0);
            for (int y = 0; y < kWorkH; ++y) {
                const std::uint8_t* vr = valid.row(y);
                const std::uint8_t* dr = (!deep_v.empty()) ? deep_v.row(y) : nullptr;
                const std::uint8_t* br = small.row(y);
                const std::uint8_t* hr = hsv.row(y);
                std::uint8_t* dst = sand_cand.row(y);
                for (int x = 0; x < kWorkW; ++x) {
                    if (vr[x] == 0) continue;
                    if (dr != nullptr && dr[x] != 0) continue;
                    const int b = br[x * 3 + 0];
                    const int g = br[x * 3 + 1];
                    const int r = br[x * 3 + 2];
                    const int h = hr[x * 3 + 0];
                    const int s = hr[x * 3 + 1];
                    const int v = hr[x * 3 + 2];
                    // 干/湿暖沙滩（排除冷蓝海、鲜绿草地与深暗影）。
                    const bool is_warm_sand =
                        (v >= 95 && s >= 12 && s <= 155 &&
                         h >= 8 && h <= 34 &&
                         (r - b) >= 12 && (g - b) >= 6 &&
                         !(h >= 34 && g >= r + 8 && g >= b + 12));
                    if (is_warm_sand) {
                        dst[x] = 255;
                    }
                }
            }
            const int min_sand_px = area_from_720(3500);
            if (count_nonzero(sand_cand.view()) >= min_sand_px) {
                Image opened = erode_binary(sand_cand.view(), make_rect_kernel(3, 3).view());
                opened = dilate_binary(opened.view(), make_rect_kernel(3, 3).view());
                Image filtered = filter_components_custom(
                    opened.view(), [&](const ComponentStat& st, const std::vector<int>&) {
                        return st.area >= min_sand_px;
                    });
                merge_mask(filtered.view());
            }
        }
    }

    return any_marked ? excl : Image{};
}

Image segment_fish_water_candidates(const ImageView& frame_bgr,
                                    const OceanSegmentResult* cached_ocean,
                                    const CoordMapper* mapper,
                                    const ImageView& exclusion_mask_small) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return {};
    OceanSegmentResult owned;
    const OceanSegmentResult& base = cached_ocean ? *cached_ocean : (owned = segment_open_ocean(frame_bgr, mapper));
    const Image small = downsample_work(frame_bgr);
    const Image hsv = bgr_to_hsv(small.view());
    const Image valid = build_hud_valid_mask_small(kWorkW, kWorkH, false, mapper);

    Image excl_owned;
    ImageView excl_v;
    if (!exclusion_mask_small.empty() && exclusion_mask_small.channels() == 1) {
        if (exclusion_mask_small.width() == kWorkW && exclusion_mask_small.height() == kWorkH) {
            excl_v = exclusion_mask_small;
        } else {
            excl_owned = resize(exclusion_mask_small, kWorkW, kWorkH, InterpMode::Nearest);
            excl_v = excl_owned.view();
        }
    }

    Image extra(kWorkW, kWorkH, 1, 0);
    for (int y = 0; y < kWorkH; ++y) {
        const std::uint8_t* vr = valid.row(y);
        const std::uint8_t* er = excl_v.empty() ? nullptr : excl_v.row(y);
        const std::uint8_t* br = small.row(y);
        const std::uint8_t* hr = hsv.row(y);
        std::uint8_t* dst = extra.row(y);
        for (int x = 0; x < kWorkW; ++x) {
            if (vr[x] == 0) continue;
            if (er != nullptr && er[x] != 0) continue;
            const int b = br[x * 3 + 0];
            const int g = br[x * 3 + 1];
            const int r = br[x * 3 + 2];
            const int h = hr[x * 3 + 0];
            const int s = hr[x * 3 + 1];
            const int v = hr[x * 3 + 2];
            const double r_over_max = static_cast<double>(r) / std::max({b, g, 1});
            const bool raw_teal = (h >= 91 && h <= 125 && s >= 145 && v >= 38 &&
                                   r_over_max <= 0.36 && (b - g) >= 1 && (b - r) >= 40);
            const bool raw_emerald = (base.warm_ctx_ratio >= 0.10 &&
                                      h >= 80 && h <= 92 && s >= 140 && v >= 110 &&
                                      r_over_max <= 0.41 && (b - r) >= 42 && (g - r) >= 48);
            if (raw_teal || raw_emerald) {
                dst[x] = 255;
            }
        }
    }
    extra = clean_water_mask(extra.view(), 3, 6000, 15, 16000);
    Image merged = or_binary(base.mask_small.view(), extra.view());
    if (!excl_v.empty() && !merged.empty() && merged.channels() == 1) {
        Image excl_m_owned;
        ImageView emv = excl_v;
        if (emv.width() != merged.width() || emv.height() != merged.height()) {
            excl_m_owned = resize(excl_v, merged.width(), merged.height(), InterpMode::Nearest);
            emv = excl_m_owned.view();
        }
        for (int y = 0; y < merged.height(); ++y) {
            const std::uint8_t* er = emv.row(y);
            std::uint8_t* mr = merged.row(y);
            for (int x = 0; x < merged.width(); ++x) {
                if (er[x] != 0) mr[x] = 0;
            }
        }
    }
    return merged;
}

Image extend_ocean_with_surf(const ImageView& bgr_frame,
                             const ImageView& ocean_mask,
                             const ImageView& pier_mask) {
    if (ocean_mask.empty()) {
        return {};
    }
    if (ocean_mask.channels() != 1 || bgr_frame.empty() || bgr_frame.channels() < 3) {
        return Image::from_view(ocean_mask);
    }

    const int w = ocean_mask.width();
    const int h = ocean_mask.height();
    const double total_px = static_cast<double>(w) * static_cast<double>(h);
    constexpr double kMinOceanRatio = 15000.0 / (1280.0 * 720.0);
    const int orig_nz = count_nonzero(ocean_mask);
    if (orig_nz <= 0 || static_cast<double>(orig_nz) < kMinOceanRatio * total_px) {
        return Image::from_view(ocean_mask);
    }

    Image bgr_owned;
    ImageView bgr_s = bgr_frame;
    if (bgr_frame.width() != w || bgr_frame.height() != h) {
        bgr_owned = resize(bgr_frame, w, h, InterpMode::Area);
        bgr_s = bgr_owned.view();
    }
    const int ch = bgr_s.channels();

    // 提取冷色/中性高亮白浪（排除暖沙滩、草地与暗影）。
    Image cool_surf(w, h, 1, 0);
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* br = bgr_s.row(y);
        std::uint8_t* dst = cool_surf.row(y);
        for (int x = 0; x < w; ++x) {
            const std::uint8_t* p = br + static_cast<std::size_t>(x) * static_cast<std::size_t>(ch);
            const int b = p[0];
            const int g = p[1];
            const int r = p[2];
            const int v = std::max({b, g, r});
            const bool bright_white_surf =
                (v >= 175 && r >= 120 && (b - r) >= -10 && (g - r) >= -5 && (b - g) >= -18);
            // 夜间极低画质下浪花呈冷蓝白色（实测 B≈135..207, R≈75..150, B-R>=16, B>=G-4），不会命中 B-R<16 的冷白雪地或夜沙滩。
            const bool night_cool_surf =
                (v >= 132 && b >= 120 && r >= 55 && (b - r) >= 18 && (b - g) >= -4 && (g - r) >= -6);
            if (bright_white_surf || night_cool_surf) {
                dst[x] = 255;
            }
        }
    }

    Image pier_owned;
    ImageView pier_s;
    const bool has_pier = !pier_mask.empty() && pier_mask.channels() == 1;
    if (has_pier) {
        if (pier_mask.width() == w && pier_mask.height() == h) {
            pier_s = pier_mask;
        } else {
            pier_owned = resize(pier_mask, w, h, InterpMode::Nearest);
            pier_s = pier_owned.view();
        }
    }

    const int avatar_cx = w / 2;
    const int avatar_cy = static_cast<int>(static_cast<double>(h) * 0.58);
    const int avatar_r = std::max(6, static_cast<int>(static_cast<double>(w) * 0.038));
    const int avatar_r2 = avatar_r * avatar_r;

    auto mask_exclusions = [&](Image& mask) {
        if (has_pier) {
            for (int y = 0; y < h; ++y) {
                const std::uint8_t* pr = pier_s.row(y);
                std::uint8_t* mr = mask.row(y);
                for (int x = 0; x < w; ++x) {
                    if (pr[x] != 0) {
                        mr[x] = 0;
                    }
                }
            }
        }
        // 屏蔽角色剪影圆，防止白色/青色时装将浪花桥接到内陆白块。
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
    mask_exclusions(cool_surf);

    // 用精确 O(W*H) L2 欧氏距离场构建近海扩张带。
    // 0.03*w 是「掩膜宽度比例」：320x180 工作掩膜上约 9.6px（720p 约 38px），只并入紧贴水线的浪花；
    // 0.125*w 会把轨道基准推到白浪外缘（720p 最多 160px），导致巡海角色离真实水线过远。
    const std::vector<float> dist = compute_edt_l2(ocean_mask);
    if (dist.size() != static_cast<std::size_t>(w) * static_cast<std::size_t>(h)) {
        return Image::from_view(ocean_mask);
    }
    constexpr float kNearSurfExpandWidthFrac = 0.03f;
    const float max_near_dist = kNearSurfExpandWidthFrac * static_cast<float>(w);
    const int ground_y0 = std::clamp(static_cast<int>(std::lround(h * 0.30)), 0, std::max(0, h - 1));
    int far_ground_total = 0;
    int far_ground_cool = 0;

    Image cand(w, h, 1, 0);
    int cand_cnt = 0;
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* sr = cool_surf.row(y);
        std::uint8_t* cr = cand.row(y);
        const float* dr = dist.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        for (int x = 0; x < w; ++x) {
            if (dr[x] <= max_near_dist) {
                if (sr[x] != 0) {
                    cr[x] = 255;
                    ++cand_cnt;
                }
            } else if (y >= ground_y0) {
                ++far_ground_total;
                if (sr[x] != 0) {
                    ++far_ground_cool;
                }
            }
        }
    }

    // 冬季内陆雪地防护：远离水域的地面区域（y>=30%）若大面积呈冷白色（>=16%），
    // 说明处于雪地环境而非暖沙滩，禁止将连通白雪泛洪为“近海白浪”，防止雪河被 0 秒误判海边。
    if (far_ground_total > 0 &&
        static_cast<double>(far_ground_cool) >= 0.16 * static_cast<double>(far_ground_total)) {
        return Image::from_view(ocean_mask);
    }

    const int min_cand = std::max(
        40, static_cast<int>(std::lround(total_px * 400.0 / (640.0 * 360.0))));
    if (cand_cnt < min_cand) {
        return Image::from_view(ocean_mask);
    }

    const int close_k = (w <= 400) ? 3 : 5;
    const Image close_ker = make_ellipse_kernel(close_k, close_k);
    cand = dilate_binary(cand.view(), close_ker.view());
    cand = erode_binary(cand.view(), close_ker.view());
    // 闭运算后再次保护木码头与角色剪影，杜绝边缘回渗。
    mask_exclusions(cand);

    const Image union_mask = or_binary(ocean_mask, cand.view());
    return filter_components_custom(
        union_mask.view(), [&](const ComponentStat&, const std::vector<int>& pts) {
            for (int idx : pts) {
                if (ocean_mask.row(idx / w)[idx % w] != 0) {
                    return true;
                }
            }
            return false;
        });
}

} // namespace petit
