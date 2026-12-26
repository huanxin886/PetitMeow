#include "petit/water_vision.hpp"
#include "water_internal.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

#include "petit/coastal_contour.hpp"
#include "petit/perception/onnx/model_registry.hpp"

namespace petit::water_detail {

namespace {

// 仅对 frame_bgr 执行至多一次 320x192 面积降采样（优先零拷贝复用本帧 ScopedFramePerception 缓存），
// 避免对整张原图先 to_bgr24 拷贝再 resize，BGRA32 仅在缩完后的 320x192 小图上剥离 Alpha。
ImageView obtain_bgr24_320x192(const ImageView& frame_bgr, Image& owned_storage) {
    constexpr int kW = BeachSegmenterAI::kInputW;
    constexpr int kH = BeachSegmenterAI::kInputH;
    if (frame_bgr.empty() || frame_bgr.channels() < 3) {
        return {};
    }
    if (frame_bgr.width() == kW && frame_bgr.height() == kH) {
        if (frame_bgr.channels() == 3) {
            return frame_bgr;
        }
        owned_storage = to_bgr24(frame_bgr);
        return owned_storage.view();
    }
    if (perception::onnx::ScopedFramePerception::matches_frame(frame_bgr)) {
        if (auto* fp = perception::onnx::ScopedFramePerception::current(); fp != nullptr) {
            if (auto cached = fp->get_resized_area(kW, kH); cached.ok() && !cached.value.empty()) {
                if (cached.value.channels() == 3) {
                    return cached.value;
                }
                owned_storage = to_bgr24(cached.value);
                return owned_storage.view();
            }
        }
    }
    Image resized = resize(frame_bgr, kW, kH, InterpMode::Area);
    if (resized.empty()) {
        return {};
    }
    owned_storage = (resized.channels() == 3) ? std::move(resized) : to_bgr24(resized.view());
    return owned_storage.view();
}

// 将同宽 320x192 的 BGR 与 HSV 图按一致的中心对齐行映射同步抽取为 320x180，
// 保证逐像素 BGR/HSV 严格对应且彻底消除对 320x180 的二次全图缩放与二次全图 HSV 计算。
void downsample_320x192_pair_to_180(const ImageView& bgr_320x192,
                                    const ImageView& hsv_320x192,
                                    Image& out_bgr_180,
                                    Image& out_hsv_180) {
    constexpr int kSrcH = BeachSegmenterAI::kInputH;
    out_bgr_180 = Image(kWorkW, kWorkH, 3);
    out_hsv_180 = Image(kWorkW, kWorkH, 3);
    const std::size_t row_bytes = static_cast<std::size_t>(kWorkW) * 3u;
    for (int y = 0; y < kWorkH; ++y) {
        const int sy = std::min(kSrcH - 1, (y * kSrcH + (kWorkH / 2)) / kWorkH);
        std::memcpy(out_bgr_180.row(y), bgr_320x192.row(sy), row_bytes);
        std::memcpy(out_hsv_180.row(y), hsv_320x192.row(sy), row_bytes);
    }
}

Image heal_beach_seg_mask_impl(const ImageView& bgr_320x192,
                               const ImageView* precomputed_hsv_320x192,
                               const ImageView& sand_seed_320x192,
                               const ImageView& valid_mask_320x192,
                               const ImageView& exclude_mask_320x192,
                               bool night_star_grass);

} // namespace

void fuse_beach_seg_into_coastal_scene(const ImageView& frame_bgr,
                                       const BeachSegResult& beach_res,
                                       const CoordMapper* mapper,
                                       CoastalSceneSegment& out) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3 ||
        beach_res.class_mask.empty() || beach_res.class_mask.channels() != 1) {
        return;
    }

    constexpr int kBeachW = BeachSegmenterAI::kInputW;
    constexpr int kBeachH = BeachSegmenterAI::kInputH;

    Image beach_cls = (beach_res.class_mask.width() == kBeachW && beach_res.class_mask.height() == kBeachH)
                          ? beach_res.class_mask.clone()
                          : resize(beach_res.class_mask.view(), kBeachW, kBeachH, InterpMode::Nearest);
    Image bgr_b_owned;
    const ImageView bgr_b = obtain_bgr24_320x192(frame_bgr, bgr_b_owned);
    if (bgr_b.empty()) {
        return;
    }
    const Image hsv_b = bgr_to_hsv(bgr_b);
    const Image hud_valid_b = build_hud_valid_mask_small(kBeachW, kBeachH, /*bazaar_layout=*/false, mapper);
    const Image hud_valid_180 = build_hud_valid_mask_small(kWorkW, kWorkH, /*bazaar_layout=*/false, mapper);
    const int total_valid_180 = std::max(1, count_nonzero(hud_valid_180.view()));

    const Image pier_b = (!out.pier_mask_small.empty() && out.pier_mask_small.channels() == 1)
                             ? resize(out.pier_mask_small.view(), kBeachW, kBeachH, InterpMode::Nearest)
                             : Image(kBeachW, kBeachH, 1, 0);
    const Image coastal_ocean_b = (!out.raw_deep_mask_small.empty() && out.raw_deep_mask_small.channels() == 1)
                                      ? resize(out.raw_deep_mask_small.view(), kBeachW, kBeachH, InterpMode::Nearest)
                                      : Image(kBeachW, kBeachH, 1, 0);
    // 已由连通青绿/海葵浅滩检测器确认为水域的像素，在 Step 2a 保护为浅滩；
    // 同时下方结合 beach_seg 自身宽海葵浅滩门控打破对旧 CV turq_ratio >= 0.08 的循环依赖。
    const Image tidal_b = (!out.tidal_mask_small.empty() && out.tidal_mask_small.channels() == 1)
                              ? resize(out.tidal_mask_small.view(), kBeachW, kBeachH, InterpMode::Nearest)
                              : Image(kBeachW, kBeachH, 1, 0);

    Image small_180;
    Image hsv_180;
    if (!hsv_b.empty()) {
        downsample_320x192_pair_to_180(bgr_b, hsv_b.view(), small_180, hsv_180);
    }
    bool night_star_grass = false;
    if (!small_180.empty() && !hsv_180.empty()) {
        night_star_grass = is_night_star_grass_inland(
            small_180.view(), hsv_180.view(), hud_valid_180.view(),
            out.raw_deep_mask_small.view(), out.pier_mask_small.view(), out.raw_deep_ocean_ratio);
    }

    // Step 1：木码头硬擦除 + HUD/左右底摇杆盲区擦除（beach_seg 无木码头类别，必须由 coastal_seg 裁决）。
    int valid_b_px = 0;
    int raw_deep_b_px = 0;
    int raw_shoal_b_px = 0;
    int raw_sand_b_px = 0;
    int raw_other_b_px = 0;
    int raw_shoal_vivid_grass_px = 0;
    for (int y = 0; y < kBeachH; ++y) {
        const std::uint8_t* vr = hud_valid_b.row(y);
        const std::uint8_t* pr = pier_b.row(y);
        const std::uint8_t* br = bgr_b.row(y);
        const std::uint8_t* hr = hsv_b.row(y);
        std::uint8_t* cr = beach_cls.row(y);
        for (int x = 0; x < kBeachW; ++x) {
            if (vr[x] == 0 || pr[x] != 0) {
                cr[x] = kBeachSegOther;
                continue;
            }
            ++valid_b_px;
            if (cr[x] == kBeachSegOther) {
                ++raw_other_b_px;
            } else if (cr[x] == kBeachSegDeepOcean) {
                ++raw_deep_b_px;
            } else if (cr[x] == kBeachSegBeachSand) {
                ++raw_sand_b_px;
            } else if (cr[x] == kBeachSegShallowShoal) {
                ++raw_shoal_b_px;
                const int b = br[x * 3 + 0];
                const int g = br[x * 3 + 1];
                const int r = br[x * 3 + 2];
                const int h = hr[x * 3 + 0];
                const int s = hr[x * 3 + 1];
                const int v = hr[x * 3 + 2];
                if (is_beach_vivid_turf_grass_pixel(b, g, r, h, s, v)) {
                    ++raw_shoal_vivid_grass_px;
                }
            }
        }
    }
    const double raw_shoal_ratio =
        (valid_b_px > 0) ? (static_cast<double>(raw_shoal_b_px) / static_cast<double>(valid_b_px)) : 0.0;
    const double raw_coastal_ratio =
        (valid_b_px > 0)
            ? (static_cast<double>(raw_deep_b_px + raw_shoal_b_px + raw_sand_b_px) / static_cast<double>(valid_b_px))
            : 0.0;
    const double raw_other_ratio =
        (valid_b_px > 0) ? (static_cast<double>(raw_other_b_px) / static_cast<double>(valid_b_px)) : 1.0;
    const double raw_shoal_vivid_grass_ratio =
        (raw_shoal_b_px > 0) ? (static_cast<double>(raw_shoal_vivid_grass_px) / static_cast<double>(raw_shoal_b_px))
                             : 1.0;
    // 宽阳光海葵浅滩自证（打破 R20 Leg 3 turq_ratio < 0.08 时对旧 CV tidal_b 的循环依赖）：
    // 真实满屏阳光海葵浅滩（如 t0263s 及左右移位帧）在有效区内 SHALLOW_SHOAL >= 42%、OTHER < 55%，
    // 且内部高饱和正翠绿草占比 <= 8%；而 t0606s 左侧草坡（shoal<=35%, vivid_grass>=12%）、纯绿草（vivid=100%）、
    // 夜星草内陆与干岩广场（OTHER>=70%）均严格不满足。
    const bool is_broad_sunlit_anemone_shoal =
        !night_star_grass &&
        raw_shoal_ratio >= 0.42 &&
        raw_other_ratio < 0.55 &&
        raw_shoal_vivid_grass_ratio <= 0.08;

    // Step 2a：320x192 逐像素屏蔽真绿草与夜星草上的 shallow_shoal / beach_sand（根治内陆草坡误报）。
    // 若像素属于已连通浅滩 tidal_b 或已自证的宽阳光海葵浅滩（且非夜星草内陆），对 shallow_shoal 仅剔除
    // 高饱和正翠绿真草（保护阳光黄绿海葵水体不被误擦），对 beach_sand 始终保持全量绿草硬擦除。
    for (int y = 0; y < kBeachH; ++y) {
        const std::uint8_t* vr = hud_valid_b.row(y);
        const std::uint8_t* br = bgr_b.row(y);
        const std::uint8_t* hr = hsv_b.row(y);
        const std::uint8_t* tr = tidal_b.row(y);
        std::uint8_t* cr = beach_cls.row(y);
        for (int x = 0; x < kBeachW; ++x) {
            if (vr[x] == 0) continue;
            if (cr[x] != kBeachSegShallowShoal && cr[x] != kBeachSegBeachSand) continue;
            const int b = br[x * 3 + 0];
            const int g = br[x * 3 + 1];
            const int r = br[x * 3 + 2];
            const int h = hr[x * 3 + 0];
            const int s = hr[x * 3 + 1];
            const int v = hr[x * 3 + 2];
            if (cr[x] == kBeachSegShallowShoal && !night_star_grass &&
                (tr[x] != 0 || is_broad_sunlit_anemone_shoal)) {
                if (is_beach_vivid_turf_grass_pixel(b, g, r, h, s, v)) {
                    cr[x] = kBeachSegOther;
                }
                continue;
            }
            if (is_beach_true_green_grass_pixel(b, g, r, h, s, v, night_star_grass)) {
                cr[x] = kBeachSegOther;
            }
        }
    }

    // Step 3：夕阳反光双模互证 — 保留 coastal_seg 中面积 >= 80 px 且满足：
    //   (a) mean(beach_seg == SEG_OTHER) < 0.25（如夕阳反光海面 beach_seg 判为 sand/shoal，强力拉回深海），或
    //   (b) mean(beach_seg == SEG_DEEP_OCEAN) >= 0.30 或 (deep_cnt >= 300 且占比 >= 10%)
    //       （远景海平面被 beach_seg 归入 OTHER/SHOAL 但已与深海连通确认）；
    // 暮色内陆草地假海面同时满足 OTHER >= 0.25 且 DEEP == 0，100% 被拒绝。
    Image coastal_ocean_masked(kBeachW, kBeachH, 1, 0);
    for (int y = 0; y < kBeachH; ++y) {
        const std::uint8_t* vr = hud_valid_b.row(y);
        const std::uint8_t* pr = pier_b.row(y);
        const std::uint8_t* orow = coastal_ocean_b.row(y);
        std::uint8_t* dst = coastal_ocean_masked.row(y);
        for (int x = 0; x < kBeachW; ++x) {
            if (vr[x] != 0 && pr[x] == 0 && orow[x] != 0) {
                dst[x] = 255;
            }
        }
    }
    const Image coastal_ocean_seg = filter_components_custom(
        coastal_ocean_masked.view(), [&](const ComponentStat& st, const std::vector<int>& pts) {
            if (st.area < 80) {
                return false;
            }
            int other_cnt = 0;
            int deep_cnt = 0;
            int shoal_cnt = 0;
            int cool_dusk_water_cnt = 0;
            int true_grass_cnt = 0;
            for (int idx : pts) {
                const int cy = idx / kBeachW;
                const int cx = idx % kBeachW;
                const std::uint8_t c = beach_cls.row(cy)[cx];
                if (c == kBeachSegOther) {
                    ++other_cnt;
                } else if (c == kBeachSegDeepOcean) {
                    ++deep_cnt;
                } else if (c == kBeachSegShallowShoal) {
                    ++shoal_cnt;
                }
                const std::uint8_t* bp = bgr_b.row(cy) + cx * 3;
                const std::uint8_t* hp = hsv_b.row(cy) + cx * 3;
                const int b = bp[0], g = bp[1], r = bp[2];
                const int h = hp[0], s = hp[1], v = hp[2];
                if (is_beach_true_green_grass_pixel(b, g, r, h, s, v, night_star_grass)) {
                    ++true_grass_cnt;
                } else if (v >= 28 && v <= 148 && s <= 130 &&
                           b >= r - 4 && g >= r + 2 &&
                           ((b - r) >= 4 || (g - r) >= 6)) {
                    ++cool_dusk_water_cnt;
                }
            }
            const bool low_other = (static_cast<double>(other_cnt) < 0.25 * static_cast<double>(st.area));
            const bool confirmed_deep =
                (static_cast<double>(deep_cnt) >= 0.30 * static_cast<double>(st.area)) ||
                (deep_cnt >= 300 &&
                 static_cast<double>(deep_cnt) >= 0.10 * static_cast<double>(st.area) &&
                 static_cast<double>(deep_cnt + shoal_cnt) >= 0.30 * static_cast<double>(st.area));
            // 暮色/阴暗光照冷灰青真深海互证：beach_seg 在暗光深海上易标为 OTHER，但 coastal_seg 已准确分割；
            // 仅在非夜星草内陆、画面存在真实海岸上下文（浅滩/沙滩/深海 >=20%）且连通域主体为冷暗水色而非暖棕陆地/绿草/灰石时保留。
            const bool dusk_cool_ocean_keep =
                !night_star_grass &&
                (st.area >= 300) &&
                (raw_coastal_ratio >= 0.20 || raw_shoal_ratio >= 0.08) &&
                (static_cast<double>(cool_dusk_water_cnt) >= 0.55 * static_cast<double>(st.area)) &&
                (static_cast<double>(true_grass_cnt) < 0.25 * static_cast<double>(st.area));
            return low_other || confirmed_deep || dusk_cool_ocean_keep;
        });

    Image deep_safe_b(kBeachW, kBeachH, 1, 0);
    for (int y = 0; y < kBeachH; ++y) {
        const std::uint8_t* vr = hud_valid_b.row(y);
        const std::uint8_t* pr = pier_b.row(y);
        const std::uint8_t* cor = coastal_ocean_seg.row(y);
        std::uint8_t* cr = beach_cls.row(y);
        std::uint8_t* dr = deep_safe_b.row(y);
        for (int x = 0; x < kBeachW; ++x) {
            if (vr[x] == 0 || pr[x] != 0) continue;
            if (cor[x] != 0) {
                dr[x] = 255;
                // 从 sand/shoal 擦除被 coastal_ocean_seg 拉回的夕阳反光深海像素。
                if (cr[x] == kBeachSegBeachSand || cr[x] == kBeachSegShallowShoal) {
                    cr[x] = kBeachSegDeepOcean;
                }
            } else if (cr[x] == kBeachSegDeepOcean) {
                dr[x] = 255;
            }
        }
    }

    // Step 2b：浅滩拓扑筛选 — 有深海锚点(>=180 px)时要求与 deep 的 25x25 膨胀桥接区相交；
    // 无深海锚点(<180 px)时打破对融合前旧 CV inland_grass_ratio 的循环依赖，直接校验：
    //   SEG_OTHER < 0.70、!night_star_grass，且扣除 shoal/deep 后的残余真绿草占比达标。
    const int deep_px = count_nonzero(deep_safe_b.view());
    Image shoal_raw_b(kBeachW, kBeachH, 1, 0);
    for (int y = 0; y < kBeachH; ++y) {
        const std::uint8_t* cr = beach_cls.row(y);
        std::uint8_t* sr = shoal_raw_b.row(y);
        for (int x = 0; x < kBeachW; ++x) {
            if (cr[x] == kBeachSegShallowShoal) {
                sr[x] = 255;
            }
        }
    }
    Image shoal_cand_b = morph_open_binary(shoal_raw_b.view(), 5);
    Image shoal_safe_b(kBeachW, kBeachH, 1, 0);
    if (deep_px >= 180) {
        const Image deep_bridge = dilate_box_fast(deep_safe_b.view(), 12); // 2*12+1 = 25x25
        shoal_safe_b = filter_components_custom(
            shoal_cand_b.view(), [&](const ComponentStat&, const std::vector<int>& pts) {
                for (int idx : pts) {
                    if (deep_bridge.row(idx / kBeachW)[idx % kBeachW] != 0) {
                        return true;
                    }
                }
                return false;
            });
    } else {
        int valid_px = 0;
        int other_px = 0;
        int rem_land_px = 0;
        int rem_grass_px = 0;
        int cand_shoal_px = 0;
        for (int y = 0; y < kBeachH; ++y) {
            const std::uint8_t* vr = hud_valid_b.row(y);
            const std::uint8_t* cr = beach_cls.row(y);
            const std::uint8_t* dr = deep_safe_b.row(y);
            const std::uint8_t* sr = shoal_cand_b.row(y);
            const std::uint8_t* pr = pier_b.row(y);
            const std::uint8_t* br = bgr_b.row(y);
            const std::uint8_t* hr = hsv_b.row(y);
            for (int x = 0; x < kBeachW; ++x) {
                if (vr[x] == 0) continue;
                ++valid_px;
                if (cr[x] == kBeachSegOther) {
                    ++other_px;
                }
                if (sr[x] != 0) {
                    ++cand_shoal_px;
                    continue;
                }
                if (dr[x] != 0 || pr[x] != 0) continue;
                ++rem_land_px;
                const int b = br[x * 3 + 0];
                const int g = br[x * 3 + 1];
                const int r = br[x * 3 + 2];
                const int h = hr[x * 3 + 0];
                const int s = hr[x * 3 + 1];
                const int v = hr[x * 3 + 2];
                if (is_beach_true_green_grass_pixel(b, g, r, h, s, v, night_star_grass)) {
                    ++rem_grass_px;
                }
            }
        }
        const double other_valid_ratio =
            (valid_px > 0) ? (static_cast<double>(other_px) / static_cast<double>(valid_px)) : 1.0;
        const double rem_grass_valid_ratio =
            (valid_px > 0) ? (static_cast<double>(rem_grass_px) / static_cast<double>(valid_px)) : 1.0;
        const double rem_grass_land_ratio =
            (rem_land_px > 0) ? (static_cast<double>(rem_grass_px) / static_cast<double>(rem_land_px)) : 0.0;
        const bool residual_grass_ok = is_broad_sunlit_anemone_shoal
                                           ? (rem_grass_valid_ratio < 0.38)
                                           : (rem_grass_land_ratio < 0.24);
        if (!night_star_grass && cand_shoal_px >= 120 && other_valid_ratio < 0.70 && residual_grass_ok) {
            shoal_safe_b = std::move(shoal_cand_b);
        }
    }

    // Step 4：净化后的沙滩种子执行 heal_beach_seg_mask；
    // 严格遵守导航安全铁律：out.ocean.mask_small 与 out.raw_deep_mask_small 仅保持 deep_safe_180（不可涉水深海墙），
    // 严禁将可涉水浅滩 shoal_safe_180 并入 out.ocean.mask_small；shoal_safe_180 写入 beach_shoal_mask_small 并 OR 进 tidal_mask_small。
    Image sand_seed_b(kBeachW, kBeachH, 1, 0);
    Image heal_excl_b(kBeachW, kBeachH, 1, 0);
    for (int y = 0; y < kBeachH; ++y) {
        const std::uint8_t* cr = beach_cls.row(y);
        const std::uint8_t* pr = pier_b.row(y);
        const std::uint8_t* dr = deep_safe_b.row(y);
        const std::uint8_t* sr = shoal_safe_b.row(y);
        std::uint8_t* sandr = sand_seed_b.row(y);
        std::uint8_t* exclr = heal_excl_b.row(y);
        for (int x = 0; x < kBeachW; ++x) {
            if (pr[x] != 0 || dr[x] != 0 || sr[x] != 0) {
                exclr[x] = 255;
            } else if (cr[x] == kBeachSegBeachSand) {
                sandr[x] = 255;
            }
        }
    }
    const ImageView hsv_b_view = hsv_b.view();
    const Image sand_healed_b = heal_beach_seg_mask_impl(
        bgr_b, &hsv_b_view, sand_seed_b.view(), hud_valid_b.view(), heal_excl_b.view(), night_star_grass);

    Image deep_safe_180 = resize(deep_safe_b.view(), kWorkW, kWorkH, InterpMode::Nearest);
    Image shoal_safe_180 = resize(shoal_safe_b.view(), kWorkW, kWorkH, InterpMode::Nearest);
    Image sand_healed_180 = resize(sand_healed_b.view(), kWorkW, kWorkH, InterpMode::Nearest);
    for (int y = 0; y < kWorkH; ++y) {
        const std::uint8_t* vr = hud_valid_180.row(y);
        const std::uint8_t* prow = (!out.pier_mask_small.empty() && out.pier_mask_small.width() == kWorkW &&
                                    out.pier_mask_small.height() == kWorkH)
                                       ? out.pier_mask_small.row(y)
                                       : nullptr;
        std::uint8_t* dr = deep_safe_180.row(y);
        std::uint8_t* sr = shoal_safe_180.row(y);
        std::uint8_t* sandr = sand_healed_180.row(y);
        for (int x = 0; x < kWorkW; ++x) {
            if (vr[x] == 0 || (prow != nullptr && prow[x] != 0)) {
                dr[x] = 0;
                sr[x] = 0;
                sandr[x] = 0;
                continue;
            }
            if (dr[x] != 0) {
                sr[x] = 0;
                sandr[x] = 0;
            } else if (sr[x] != 0) {
                sandr[x] = 0;
            }
        }
    }

    const int deep_180_px = count_nonzero(deep_safe_180.view());
    const int shoal_180_px = count_nonzero(shoal_safe_180.view());
    out.raw_deep_mask_small = deep_safe_180.clone();
    out.raw_deep_ocean_ratio = static_cast<double>(deep_180_px) / static_cast<double>(total_valid_180);

    // 导航深海墙严格只含 deep_safe_180，零污染 feet_water_ratio / ahead_water_ratio。
    out.ocean.mask_small = deep_safe_180.clone();
    out.ocean.pre_tidal_mask_small = deep_safe_180.clone();
    out.ocean.pre_tidal_ocean_ratio = out.raw_deep_ocean_ratio;
    out.ocean.ocean_area_720 = static_cast<int>(std::lround(deep_180_px * kAreaTo720));
    out.ocean.strict_area_720 = out.ocean.ocean_area_720;
    out.ocean.ocean_ratio = out.raw_deep_ocean_ratio;
    out.ocean.mode = (out.ocean.ocean_area_720 >= 8000) ? OceanLightingMode::DeepOcean : OceanLightingMode::None;

    if (shoal_180_px >= 40) {
        out.ocean.used_tidal_branch = true;
        out.tidal_mask_small = out.tidal_mask_small.empty()
                                   ? shoal_safe_180.clone()
                                   : or_binary(out.tidal_mask_small.view(), shoal_safe_180.view());
        // 扣除深海与木码头像素，防止 ocean_ratio 与 tidal_ratio 重叠双计。
        for (int y = 0; y < kWorkH; ++y) {
            const std::uint8_t* vr = hud_valid_180.row(y);
            const std::uint8_t* dr = deep_safe_180.row(y);
            const std::uint8_t* prow = (!out.pier_mask_small.empty() && out.pier_mask_small.width() == kWorkW &&
                                        out.pier_mask_small.height() == kWorkH)
                                           ? out.pier_mask_small.row(y)
                                           : nullptr;
            std::uint8_t* tr = out.tidal_mask_small.row(y);
            for (int x = 0; x < kWorkW; ++x) {
                if (vr[x] == 0 || dr[x] != 0 || (prow != nullptr && prow[x] != 0)) {
                    tr[x] = 0;
                }
            }
        }
        // 宽阳光海葵浅滩（如 t0263s 及左右移位帧）启用有界阳光海藻光晕补齐，吸收紧邻边缘的泛黄海葵水体，
        // 压低伪 inland_grass_ratio（暖干沙与正翠绿草硬断路，绝不越沙蔓延至草坪）。
        if (is_broad_sunlit_anemone_shoal && !night_star_grass &&
            shoal_180_px >= area_from_720(6000) && !small_180.empty() && !hsv_180.empty()) {
            expand_sunlit_seaweed_halo_in_tidal(small_180.view(), hsv_180.view(), hud_valid_180.view(),
                                                deep_safe_180.view(), out.pier_mask_small.view(),
                                                out.tidal_mask_small, /*max_steps=*/40);
        }

        const int tidal_px = count_nonzero(out.tidal_mask_small.view());
        const double full_tidal_ratio = static_cast<double>(tidal_px) / static_cast<double>(total_valid_180);
        const int fx0 = std::clamp(static_cast<int>(std::lround(kWorkW * 0.36)), 0, kWorkW - 1);
        const int fx1 = std::clamp(static_cast<int>(std::lround(kWorkW * 0.64)), fx0 + 1, kWorkW);
        const int fy0 = std::clamp(static_cast<int>(std::lround(kWorkH * 0.44)), 0, kWorkH - 1);
        const int fy1 = std::clamp(static_cast<int>(std::lround(kWorkH * 0.76)), fy0 + 1, kWorkH);
        int feet_valid = 0;
        int feet_tidal = 0;
        for (int y = fy0; y < fy1; ++y) {
            const std::uint8_t* vr = hud_valid_180.row(y);
            const std::uint8_t* tr = out.tidal_mask_small.row(y);
            for (int x = fx0; x < fx1; ++x) {
                if (vr[x] == 0) continue;
                ++feet_valid;
                if (tr[x] != 0) ++feet_tidal;
            }
        }
        const double feet_tidal_ratio =
            (feet_valid > 0) ? (static_cast<double>(feet_tidal) / static_cast<double>(feet_valid)) : 0.0;
        const bool on_flat =
            (feet_tidal_ratio >= 0.15) || (full_tidal_ratio >= 0.20 && feet_tidal_ratio >= 0.06);
        if (on_flat || full_tidal_ratio >= 0.08) {
            out.tidal_ratio = std::max(out.tidal_ratio, full_tidal_ratio);
            out.on_tidal_flat = out.on_tidal_flat || on_flat;
            if (out.raw_deep_ocean_ratio < 0.015) {
                out.used_tidal_fallback = true;
            }
        }
    }

    out.beach_sand_mask_small = std::move(sand_healed_180);
    out.beach_shoal_mask_small = std::move(shoal_safe_180);
    out.used_beach_seg_onnx = true;

    // 重算内陆草地/雪地占比（扣除深海、木码头与浅滩），直接传入 small_180 跳过整张原图的二次缩放，
    // 并用净化修复后的真实沙滩占比接管 beach_sand_ratio。
    populate_inland_surface_ratios(small_180.empty() ? frame_bgr : small_180.view(), mapper, out);
    const int sand_y0 = kWorkH * 18 / 100;
    const int sand_y1 = kWorkH * 86 / 100;
    int band_land_total = 0;
    int band_sand_cnt = 0;
    int all_land_total = 0;
    int all_sand_cnt = 0;
    const bool has_tidal_final = (!out.tidal_mask_small.empty() && out.tidal_mask_small.width() == kWorkW &&
                                  out.tidal_mask_small.height() == kWorkH);
    const bool has_shoal_final = (!out.beach_shoal_mask_small.empty() && out.beach_shoal_mask_small.width() == kWorkW &&
                                  out.beach_shoal_mask_small.height() == kWorkH);
    for (int y = 0; y < kWorkH; ++y) {
        const std::uint8_t* vr = hud_valid_180.row(y);
        const std::uint8_t* orow = out.ocean.mask_small.row(y);
        const std::uint8_t* prow = (!out.pier_mask_small.empty() && out.pier_mask_small.width() == kWorkW &&
                                    out.pier_mask_small.height() == kWorkH)
                                       ? out.pier_mask_small.row(y)
                                       : nullptr;
        const std::uint8_t* trow = has_tidal_final ? out.tidal_mask_small.row(y) : nullptr;
        const std::uint8_t* shrow = has_shoal_final ? out.beach_shoal_mask_small.row(y) : nullptr;
        const std::uint8_t* srow = out.beach_sand_mask_small.row(y);
        const bool in_band = (y >= sand_y0 && y < sand_y1);
        for (int x = 0; x < kWorkW; ++x) {
            if (vr[x] == 0 || orow[x] != 0 || (prow != nullptr && prow[x] != 0) ||
                (trow != nullptr && trow[x] != 0) || (shrow != nullptr && shrow[x] != 0)) {
                continue;
            }
            ++all_land_total;
            if (srow[x] != 0) ++all_sand_cnt;
            if (in_band) {
                ++band_land_total;
                if (srow[x] != 0) ++band_sand_cnt;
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
}

bool needs_beach_seg_synergy_impl(const ImageView& frame_bgr,
                                  const CoastalSceneSegment& base_scene,
                                  bool force_beach_seg) {
    if (force_beach_seg) {
        return true;
    }
    // 帧率保护快路：非赶海模式且本帧已有明确深海时 0 额外开销跳过 beach_seg。
    if (base_scene.raw_deep_ocean_ratio >= 0.14 && base_scene.ocean.ocean_ratio >= 0.22) {
        return false;
    }
    // 纯地图遮罩或高纯度内陆雪地跳过 beach_seg，避免内陆场景白耗 CPU。
    if (is_map_overlay_frame(frame_bgr)) {
        return false;
    }
    if (base_scene.raw_deep_ocean_ratio < 0.01 && base_scene.tidal_ratio < 0.05) {
        if (base_scene.inland_snow_ratio >= 0.45) {
            return false;
        }
        // 打破 R20 Leg 3 (turq_ratio < 0.08 阳光黄绿海葵浅滩) 的循环跳过：
        // 仅当低海面帧确认为高纯度内陆纯绿草（高饱和正翠绿主导且无暖橙海葵/青蓝浅水痕迹）或夜星草内陆时才跳过；
        // 偏黄绿且含暖橙海葵点或浅水痕迹的低海面帧必须放行 beach_seg 出图救回浅滩。
        if (base_scene.inland_grass_ratio >= 0.45) {
            Image small_owned;
            ImageView small_view;
            if (frame_bgr.width() == kWorkW && frame_bgr.height() == kWorkH && frame_bgr.channels() == 3) {
                small_view = frame_bgr;
            } else {
                Image bgr_b_owned;
                const ImageView bgr_b = obtain_bgr24_320x192(frame_bgr, bgr_b_owned);
                if (!bgr_b.empty()) {
                    small_owned = resize(bgr_b, kWorkW, kWorkH, InterpMode::Area);
                    small_view = small_owned.view();
                }
            }
            if (!small_view.empty()) {
                const Image hsv = bgr_to_hsv(small_view);
                const Image hud_valid = build_hud_valid_mask_small(kWorkW, kWorkH, /*bazaar_layout=*/false, nullptr);
                if (is_night_star_grass_inland(small_view, hsv.view(), hud_valid.view(),
                                               base_scene.raw_deep_mask_small.view(),
                                               base_scene.pier_mask_small.view(),
                                               base_scene.raw_deep_ocean_ratio)) {
                    return false;
                }
                int valid_px = 0;
                int vivid_grass_px = 0;
                int warm_anemone_px = 0;
                int cyan_trace_px = 0;
                for (int y = 0; y < kWorkH; ++y) {
                    const std::uint8_t* vr = hud_valid.row(y);
                    const std::uint8_t* br = small_view.row(y);
                    const std::uint8_t* hr = hsv.row(y);
                    for (int x = 0; x < kWorkW; ++x) {
                        if (vr[x] == 0) continue;
                        ++valid_px;
                        const int b = br[x * 3 + 0];
                        const int g = br[x * 3 + 1];
                        const int r = br[x * 3 + 2];
                        const int h = hr[x * 3 + 0];
                        const int s = hr[x * 3 + 1];
                        const int v = hr[x * 3 + 2];
                        if (is_beach_vivid_turf_grass_pixel(b, g, r, h, s, v)) {
                            ++vivid_grass_px;
                        } else if (h <= 26 && s >= 70 && v >= 70 && r >= g + 14 && r >= b + 28) {
                            ++warm_anemone_px;
                        } else if (h >= 70 && h <= 115 && s >= 45 && v >= 60 && b >= r + 6) {
                            ++cyan_trace_px;
                        }
                    }
                }
                if (valid_px > 0) {
                    const double vivid_r = static_cast<double>(vivid_grass_px) / static_cast<double>(valid_px);
                    const double anem_r = static_cast<double>(warm_anemone_px) / static_cast<double>(valid_px);
                    const double cyan_r = static_cast<double>(cyan_trace_px) / static_cast<double>(valid_px);
                    if (vivid_r >= 0.45 && anem_r < 0.015 && cyan_r < 0.015) {
                        return false;
                    }
                }
            }
        }
    }
    return true;
}

namespace {

Image heal_beach_seg_mask_impl(const ImageView& bgr_320x192,
                               const ImageView* precomputed_hsv_320x192,
                               const ImageView& sand_seed_320x192,
                               const ImageView& valid_mask_320x192,
                               const ImageView& exclude_mask_320x192,
                               bool night_star_grass) {
    if (bgr_320x192.empty() || bgr_320x192.channels() < 3 ||
        sand_seed_320x192.empty() || sand_seed_320x192.channels() != 1 ||
        valid_mask_320x192.empty() || valid_mask_320x192.channels() != 1) {
        return Image::from_view(sand_seed_320x192);
    }
    const int w = bgr_320x192.width();
    const int h = bgr_320x192.height();
    if (sand_seed_320x192.width() != w || sand_seed_320x192.height() != h ||
        valid_mask_320x192.width() != w || valid_mask_320x192.height() != h) {
        return Image::from_view(sand_seed_320x192);
    }
    const bool has_excl = (!exclude_mask_320x192.empty() && exclude_mask_320x192.channels() == 1 &&
                           exclude_mask_320x192.width() == w && exclude_mask_320x192.height() == h);

    Image healed(w, h, 1, 0);
    int seed_px = 0;
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* sr = sand_seed_320x192.row(y);
        const std::uint8_t* vr = valid_mask_320x192.row(y);
        const std::uint8_t* er = has_excl ? exclude_mask_320x192.row(y) : nullptr;
        std::uint8_t* dst = healed.row(y);
        for (int x = 0; x < w; ++x) {
            if (vr[x] != 0 && sr[x] != 0 && (er == nullptr || er[x] == 0)) {
                dst[x] = 255;
                ++seed_px;
            }
        }
    }
    // 仅在沙滩种子 >= 600 px 时才启用 Lab 空洞修复，防止无真沙滩时误扩岩石或地面。
    if (seed_px < 600) {
        return healed;
    }

    const int ch = bgr_320x192.channels();
    std::vector<double> seed_l;
    std::vector<double> seed_a;
    std::vector<double> seed_b;
    seed_l.reserve(static_cast<std::size_t>(seed_px));
    seed_a.reserve(static_cast<std::size_t>(seed_px));
    seed_b.reserve(static_cast<std::size_t>(seed_px));
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* hr = healed.row(y);
        const std::uint8_t* br = bgr_320x192.row(y);
        for (int x = 0; x < w; ++x) {
            if (hr[x] == 0) continue;
            const std::uint8_t* p = br + static_cast<std::size_t>(x) * static_cast<std::size_t>(ch);
            double fl = 0.0, fa = 0.0, fb = 0.0;
            bgr_to_lab_pixel(p[0], p[1], p[2], fl, fa, fb);
            // 与 OpenCV uint8 Lab 标定公差对齐：L∈[0,255], a/b∈[0,255]。
            seed_l.push_back(std::clamp(fl * 2.55, 0.0, 255.0));
            seed_a.push_back(std::clamp(fa + 128.0, 0.0, 255.0));
            seed_b.push_back(std::clamp(fb + 128.0, 0.0, 255.0));
        }
    }
    const double med_l = median(std::move(seed_l));
    const double med_a = median(std::move(seed_a));
    const double med_b = median(std::move(seed_b));

    Image hsv_owned;
    ImageView hsv_view;
    if (precomputed_hsv_320x192 != nullptr &&
        !precomputed_hsv_320x192->empty() &&
        precomputed_hsv_320x192->width() == w &&
        precomputed_hsv_320x192->height() == h &&
        precomputed_hsv_320x192->channels() == 3) {
        hsv_view = *precomputed_hsv_320x192;
    } else {
        hsv_owned = bgr_to_hsv(bgr_320x192);
        hsv_view = hsv_owned.view();
    }
    const int avatar_cx = w / 2;
    const int avatar_cy = static_cast<int>(std::lround(static_cast<double>(h) * 0.58));
    const int avatar_r = std::max(6, static_cast<int>(std::lround(static_cast<double>(w) * 0.038)));
    const int avatar_r2 = avatar_r * avatar_r;

    Image heal_cand(w, h, 1, 0);
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* vr = valid_mask_320x192.row(y);
        const std::uint8_t* er = has_excl ? exclude_mask_320x192.row(y) : nullptr;
        const std::uint8_t* hr = healed.row(y);
        const std::uint8_t* br = bgr_320x192.row(y);
        const std::uint8_t* hsvr = hsv_view.row(y);
        std::uint8_t* cr = heal_cand.row(y);
        const int dy = y - avatar_cy;
        for (int x = 0; x < w; ++x) {
            if (vr[x] == 0 || hr[x] != 0 || (er != nullptr && er[x] != 0)) continue;
            const int dx = x - avatar_cx;
            if (dx * dx + dy * dy <= avatar_r2) continue;

            const std::uint8_t* p = br + static_cast<std::size_t>(x) * static_cast<std::size_t>(ch);
            const int b = p[0];
            const int g = p[1];
            const int r = p[2];
            const int hv = hsvr[x * 3 + 0];
            const int sv = hsvr[x * 3 + 1];
            const int vv = hsvr[x * 3 + 2];

            // 排斥真绿草 / 夜星草、深蓝海、暗影、高亮白浪/雪地。
            if (is_beach_true_green_grass_pixel(b, g, r, hv, sv, vv, night_star_grass)) continue;
            const bool is_deep_blue_sea = (hv >= 90 && hv <= 130 && sv >= 115 && (b - r) >= 24);
            const bool is_dark_shadow = (vv < 48);
            const bool is_white_surf = (vv >= 205 && sv <= 35) ||
                                       (vv >= 175 && sv <= 32 && r >= 120 &&
                                        (b - r) >= -10 && (g - r) >= -5 && (b - g) >= -18);
            if (is_deep_blue_sea || is_dark_shadow || is_white_surf) continue;

            double fl = 0.0, fa = 0.0, fb = 0.0;
            bgr_to_lab_pixel(p[0], p[1], p[2], fl, fa, fb);
            const double lu = std::clamp(fl * 2.55, 0.0, 255.0);
            const double au = std::clamp(fa + 128.0, 0.0, 255.0);
            const double bu = std::clamp(fb + 128.0, 0.0, 255.0);
            if (std::abs(lu - med_l) <= 52.0 &&
                std::abs(au - med_a) <= 18.0 &&
                std::abs(bu - med_b) <= 32.0) {
                cr[x] = 255;
            }
        }
    }

    // 仅吸纳与真实沙滩种子连通（含 2px 细缝桥接）的 Lab 邻近像素，杜绝跨草地误填远方米黄建筑。
    const Image seed_frontier = dilate_box_fast(healed.view(), 2);
    std::vector<std::uint8_t> vis(static_cast<std::size_t>(w * h), 0);
    std::vector<int> q;
    q.reserve(static_cast<std::size_t>(w * h / 8));
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* cr = heal_cand.row(y);
        const std::uint8_t* fr = seed_frontier.row(y);
        for (int x = 0; x < w; ++x) {
            if (cr[x] != 0 && fr[x] != 0) {
                const int idx = y * w + x;
                vis[static_cast<std::size_t>(idx)] = 1;
                q.push_back(idx);
            }
        }
    }
    for (std::size_t head = 0; head < q.size(); ++head) {
        const int idx = q[head];
        const int cx = idx % w;
        const int cy = idx / w;
        healed.row(cy)[cx] = 255;
        for (int dy = -1; dy <= 1; ++dy) {
            const int ny = cy + dy;
            if (ny < 0 || ny >= h) continue;
            const std::uint8_t* cr = heal_cand.row(ny);
            for (int dx = -1; dx <= 1; ++dx) {
                if (dx == 0 && dy == 0) continue;
                const int nx = cx + dx;
                if (nx < 0 || nx >= w) continue;
                const int nidx = ny * w + nx;
                if (vis[static_cast<std::size_t>(nidx)] == 0 && cr[nx] != 0) {
                    vis[static_cast<std::size_t>(nidx)] = 1;
                    q.push_back(nidx);
                }
            }
        }
    }
    return healed;
}

} // namespace

} // namespace petit::water_detail

namespace petit {

using namespace water_detail;

Image heal_beach_seg_mask(const ImageView& bgr_320x192,
                          const ImageView& sand_seed_320x192,
                          const ImageView& valid_mask_320x192,
                          const ImageView& exclude_mask_320x192,
                          bool night_star_grass) {
    return heal_beach_seg_mask_impl(
        bgr_320x192, nullptr, sand_seed_320x192, valid_mask_320x192, exclude_mask_320x192, night_star_grass);
}

} // namespace petit
