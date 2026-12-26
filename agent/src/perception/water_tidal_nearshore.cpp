#include "petit/water_vision.hpp"
#include "water_internal.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

#include "petit/coastal_contour.hpp"
#include "petit/common/vision/morphology.hpp"

namespace petit::water_detail {

// 检测与海面连通的赶海浅滩（同时服务 ONNX 与纯 C++ 回退路径）：
// - allow_nav_merge=false（ONNX 路径）严格只填充 tidal_mask_small / tidal_ratio / on_tidal_flat，
//   绝不修改模型产出的 ocean.mask_small / raw_deep_mask_small / pier_mask_small；
// - 阶段 1/2 识别晴天冷青绿/绿松石浅水与连续翠绿海葵浅滩（暖干沙滩天然阻断，隔沙真草地与夜间星草内陆 0 误豁免）；
// - 阶段 1 未命中且处于黄昏/阴天/暗光海面时，自动转入跨光照连通浅滩补检；
// - 全部像素与 ROI 严格左右对称（L<->R 镜像等价）。
void detect_connected_tidal_flat(const ImageView& small,
                                 const ImageView& hsv,
                                 const ImageView& valid,
                                 double grass_r,
                                 double cool_snow_r,
                                 bool allow_nav_merge,
                                 CoastalSceneSegment& out) {
    const int total_valid = std::max(1, count_nonzero(valid));
    const bool has_ocean_mask = (!out.ocean.mask_small.empty() &&
                                 out.ocean.mask_small.width() == kWorkW &&
                                 out.ocean.mask_small.height() == kWorkH);
    const bool has_pier_mask = (!out.pier_mask_small.empty() &&
                                out.pier_mask_small.width() == kWorkW &&
                                out.pier_mask_small.height() == kWorkH);
    const int ocean_px = has_ocean_mask ? count_nonzero(out.ocean.mask_small.view()) : 0;
    const bool has_ocean_already = (ocean_px >= area_from_720(6000));
    if (cool_snow_r >= 0.35) {
        return;
    }
    if (out.raw_deep_ocean_ratio < 0.015 &&
        is_night_star_grass_inland(small, hsv, valid,
                                   has_ocean_mask ? out.ocean.mask_small.view() : ImageView{},
                                   has_pier_mask ? out.pier_mask_small.view() : ImageView{},
                                   out.raw_deep_ocean_ratio)) {
        return;
    }
    const bool high_grass_without_ocean = (!has_ocean_already && grass_r >= 0.24);

    // ONNX 只读路径使用严格左右对称的观测掩膜（仅屏蔽顶部 12% 顶栏），避免左侧非对称 HUD 挖空割裂左海与绿松石浅滩的连通性；
    // 真实 UI 图标本身呈白/灰/暖棕色，不会落入冷绿松石浅水色域。
    Image sym_valid;
    if (!allow_nav_merge) {
        sym_valid = Image(kWorkW, kWorkH, 1, 255);
        const int top_cut = std::clamp(static_cast<int>(std::lround(kWorkH * 0.12)), 0, kWorkH);
        for (int y = 0; y < top_cut; ++y) {
            std::fill_n(sym_valid.row(y), kWorkW, std::uint8_t{0});
        }
    }
    const ImageView obs_valid = (!allow_nav_merge && !sym_valid.empty()) ? sym_valid.view() : valid;
    const int obs_total_valid = std::max(1, count_nonzero(obs_valid));

    Image tidal_raw(kWorkW, kWorkH, 1, 0);
    for (int y = 0; y < kWorkH; ++y) {
        const std::uint8_t* vr = obs_valid.row(y);
        const std::uint8_t* br = small.row(y);
        const std::uint8_t* hr = hsv.row(y);
        const std::uint8_t* prow = has_pier_mask ? out.pier_mask_small.row(y) : nullptr;
        std::uint8_t* dst = tidal_raw.row(y);
        for (int x = 0; x < kWorkW; ++x) {
            if (vr[x] == 0) continue;
            if (prow != nullptr && prow[x] != 0) continue;
            const int b = br[x * 3 + 0];
            const int g = br[x * 3 + 1];
            const int r = br[x * 3 + 2];
            const int h = hr[x * 3 + 0];
            const int s = hr[x * 3 + 1];
            const int v = hr[x * 3 + 2];
            if (h < 72 || h > 98 || s < 78 || v < 64) continue;
            const double rg = static_cast<double>(r) / std::max(g, 1);
            const double rb = static_cast<double>(r) / std::max(b, 1);
            const bool bright_emerald =
                (h >= 75 && h <= 96 && s >= 100 && v >= 78 &&
                 (g - r) >= 34 && (b - r) >= 24 && rg <= 0.54 && rb <= 0.66);
            const bool mottled_tidal =
                (h >= 78 && h <= 96 && s >= 105 && v >= 64 && v <= 138 &&
                 (g - r) >= 26 && (b - r) >= 24 && rg <= 0.56 && rb <= 0.65 && (b - g) <= 12);
            const bool wet_emerald =
                (v >= 95 && s >= 78 && (g - r) >= 22 && (b - r) >= 18 &&
                 rg <= 0.68 && rb <= 0.74 && g >= (b - 8));
            if (bright_emerald || mottled_tidal || wet_emerald) {
                dst[x] = 255;
            }
        }
    }

    const int min_turq_area_720 = allow_nav_merge ? 7500 : 6000;
    if (count_nonzero(tidal_raw.view()) < area_from_720(min_turq_area_720)) {
        if (has_ocean_already) {
            detect_cross_lighting_connected_tidal_flat(small, hsv, valid, obs_valid, total_valid, obs_total_valid,
                                                       has_ocean_mask, has_pier_mask, allow_nav_merge, out);
        }
        return;
    }

    Image tidal_clean = clean_water_mask(tidal_raw.view(), 5, min_turq_area_720, 19, 24000);
    // 仅在存在真实大面积海面锚点 (>=6000px@720p) 时按海面 EDT 约束连通，避免 10~20px 零星噪点阻断海葵浅滩识别。
    const std::vector<float> dist_to_ocean =
        (has_ocean_mask && has_ocean_already) ? compute_edt_l2(out.ocean.mask_small.view()) : std::vector<float>{};
    const bool has_ocean_edt = (dist_to_ocean.size() == static_cast<std::size_t>(kWorkW * kWorkH));
    tidal_clean = filter_components_custom(
        tidal_clean.view(), [&](const ComponentStat& st, const std::vector<int>& pts) {
            if (st.area < area_from_720(min_turq_area_720)) return false;
            if (has_ocean_edt) {
                const float max_dist = allow_nav_merge ? 5.0f : 10.0f;
                for (int idx : pts) {
                    if (dist_to_ocean[static_cast<std::size_t>(idx)] <= max_dist) {
                        return true;
                    }
                }
                return false;
            }
            return out.raw_deep_ocean_ratio < 0.12 &&
                   st.area >= area_from_720(10000) &&
                   component_touches_border(st, kWorkW, kWorkH, 5);
        });

    const int turq_px = count_nonzero(tidal_clean.view());
    if (turq_px <= 0) {
        if (has_ocean_already) {
            detect_cross_lighting_connected_tidal_flat(small, hsv, valid, obs_valid, total_valid, obs_total_valid,
                                                       has_ocean_mask, has_pier_mask, allow_nav_merge, out);
        }
        return;
    }

    const double turq_ratio = static_cast<double>(turq_px) / static_cast<double>(obs_total_valid);
    // 无深海锚点且绿色占比高 (>=24%) 时（如晴天宽海葵浅滩深海暂滑出画外），必须确认存在贴屏边大片强青蓝浅水种子
    // (>=10k 且占比 >=8%) 才允许进入阶段 2 冷翠过渡带泛洪；纯内陆草坪/村庄在此早退，零误豁免。
    if (high_grass_without_ocean && turq_ratio < 0.08) {
        return;
    }
    int main_grown_flat_px = 0;
    int grown_flat_px = 0;

    // 阶段 2：当存在与海面连通的宽绿松石浅水带 (>=8%) 且存在冷翡翠藻类过渡带 (>=3.2%，或超宽浅水带 >=16% 且 >=2.5%) 时，
    // 从绿松石浅水种子向连续无干沙阻隔的亮翠绿/黄绿海葵浅滩做 8-连通测地泛洪。
    if (turq_ratio >= 0.08) {
        Image flat_cand(kWorkW, kWorkH, 1, 0);
        int cool_emerald_px = 0;
        for (int y = 0; y < kWorkH; ++y) {
            const std::uint8_t* vr = obs_valid.row(y);
            const std::uint8_t* br = small.row(y);
            const std::uint8_t* hr = hsv.row(y);
            const std::uint8_t* orow = has_ocean_mask ? out.ocean.mask_small.row(y) : nullptr;
            const std::uint8_t* prow = has_pier_mask ? out.pier_mask_small.row(y) : nullptr;
            const std::uint8_t* trow = tidal_clean.row(y);
            std::uint8_t* crow = flat_cand.row(y);
            for (int x = 0; x < kWorkW; ++x) {
                if (vr[x] == 0) continue;
                const bool in_ocean = (orow != nullptr && orow[x] != 0);
                const bool in_pier = (prow != nullptr && prow[x] != 0);
                const int b = br[x * 3 + 0];
                const int g = br[x * 3 + 1];
                const int r = br[x * 3 + 2];
                const int h = hr[x * 3 + 0];
                const int s = hr[x * 3 + 1];
                const int v = hr[x * 3 + 2];
                const bool is_cool_emerald =
                    (!in_ocean && !in_pier &&
                     h >= 60 && h <= 82 && s >= 62 && v >= 58 && (g - r) >= 18 && (b - r) >= 4 && g >= b + 4);
                if (is_cool_emerald) {
                    ++cool_emerald_px;
                }
                if (trow[x] != 0) {
                    crow[x] = 255;
                    continue;
                }
                if (in_ocean || in_pier) continue;
                if (is_cool_emerald) {
                    crow[x] = 255;
                    continue;
                }
                // 与浅水无缝相连的亮翠绿/黄绿海藻浅滩：必须由暖干沙天然断路，绝不越过干沙滩蔓延至内陆草坪。
                const bool is_seaweed_flat =
                    (h >= 40 && h <= 72 && s >= 55 && v >= 68 && g >= r + 8 && g >= b + 8);
                if (is_seaweed_flat) {
                    crow[x] = 255;
                }
            }
        }

        const double cool_emerald_ratio = static_cast<double>(cool_emerald_px) / static_cast<double>(obs_total_valid);
        if (cool_emerald_ratio >= 0.032 || (turq_ratio >= 0.16 && cool_emerald_ratio >= 0.025)) {
            std::vector<int> queue;
            queue.reserve(static_cast<std::size_t>(kWorkW * kWorkH / 4));
            std::vector<std::uint8_t> visited(static_cast<std::size_t>(kWorkW * kWorkH), 0);
            for (int y = 0; y < kWorkH; ++y) {
                const std::uint8_t* trow = tidal_clean.row(y);
                for (int x = 0; x < kWorkW; ++x) {
                    if (trow[x] != 0) {
                        const int idx = y * kWorkW + x;
                        visited[static_cast<std::size_t>(idx)] = 1;
                        queue.push_back(idx);
                    }
                }
            }
            for (std::size_t head = 0; head < queue.size(); ++head) {
                const int idx = queue[head];
                const int cx = idx % kWorkW;
                const int cy = idx / kWorkW;
                for (int dy = -1; dy <= 1; ++dy) {
                    const int ny = cy + dy;
                    if (ny < 0 || ny >= kWorkH) continue;
                    const std::uint8_t* crow = flat_cand.row(ny);
                    for (int dx = -1; dx <= 1; ++dx) {
                        if (dx == 0 && dy == 0) continue;
                        const int nx = cx + dx;
                        if (nx < 0 || nx >= kWorkW) continue;
                        const int nidx = ny * kWorkW + nx;
                        if (visited[static_cast<std::size_t>(nidx)] != 0 || crow[nx] == 0) continue;
                        visited[static_cast<std::size_t>(nidx)] = 1;
                        queue.push_back(nidx);
                    }
                }
            }
            for (int y = 0; y < kWorkH; ++y) {
                std::uint8_t* trow = tidal_clean.row(y);
                for (int x = 0; x < kWorkW; ++x) {
                    if (visited[static_cast<std::size_t>(y * kWorkW + x)] != 0 && trow[x] == 0) {
                        trow[x] = 255;
                        ++main_grown_flat_px;
                    }
                }
            }
            grown_flat_px = main_grown_flat_px;

            // 阳光直射下的海藻浅滩常夹杂少量泛黄高光斑块（H∈[34,39]，刚好落在 is_seaweed_flat 下限 H=40 与
            // is_grass 下限 H=34 之间）。仅当主测地泛洪已确认连通海藻浅滩（main_grown_flat_px >= 6000px@720p）后，
            // 从已泛洪浅滩边界做严格有界（<=6 步）的 8-连通补齐吸收，消除浅滩内残余斑块导致的虚高
            // inland_grass_ratio；同时保留 g>=r+8 && g>=b+10 暖干沙硬断路与步数封顶，杜绝跨沙蔓延至内陆草坪。
            if (main_grown_flat_px >= area_from_720(6000)) {
                constexpr int kMaxSunlitHaloSteps = 6;
                std::vector<int> halo_dist(static_cast<std::size_t>(kWorkW * kWorkH), -1);
                std::vector<int> halo_q;
                halo_q.reserve(static_cast<std::size_t>(kWorkW * kWorkH / 8));
                for (int y = 0; y < kWorkH; ++y) {
                    const std::uint8_t* trow = tidal_clean.row(y);
                    for (int x = 0; x < kWorkW; ++x) {
                        if (trow[x] != 0) {
                            const int idx = y * kWorkW + x;
                            halo_dist[static_cast<std::size_t>(idx)] = 0;
                            halo_q.push_back(idx);
                        }
                    }
                }
                for (std::size_t head = 0; head < halo_q.size(); ++head) {
                    const int idx = halo_q[head];
                    const int d = halo_dist[static_cast<std::size_t>(idx)];
                    if (d >= kMaxSunlitHaloSteps) continue;
                    const int cx = idx % kWorkW;
                    const int cy = idx / kWorkW;
                    for (int dy = -1; dy <= 1; ++dy) {
                        const int ny = cy + dy;
                        if (ny < 0 || ny >= kWorkH) continue;
                        const std::uint8_t* vr = obs_valid.row(ny);
                        const std::uint8_t* br = small.row(ny);
                        const std::uint8_t* hr = hsv.row(ny);
                        const std::uint8_t* orow = has_ocean_mask ? out.ocean.mask_small.row(ny) : nullptr;
                        const std::uint8_t* prow = has_pier_mask ? out.pier_mask_small.row(ny) : nullptr;
                        for (int dx = -1; dx <= 1; ++dx) {
                            if (dx == 0 && dy == 0) continue;
                            const int nx = cx + dx;
                            if (nx < 0 || nx >= kWorkW) continue;
                            const int nidx = ny * kWorkW + nx;
                            if (halo_dist[static_cast<std::size_t>(nidx)] >= 0) continue;
                            if (vr[nx] == 0) continue;
                            if (orow != nullptr && orow[nx] != 0) continue;
                            if (prow != nullptr && prow[nx] != 0) continue;
                            const int nb = br[nx * 3 + 0];
                            const int ng = br[nx * 3 + 1];
                            const int nr = br[nx * 3 + 2];
                            const int nh = hr[nx * 3 + 0];
                            const int ns = hr[nx * 3 + 1];
                            const int nv = hr[nx * 3 + 2];
                            const bool is_sunlit_seaweed =
                                (nh >= 34 && nh <= 72 && ns >= 55 && nv >= 68 &&
                                 ng >= nr + 8 && ng >= nb + 10);
                            if (!is_sunlit_seaweed) continue;
                            halo_dist[static_cast<std::size_t>(nidx)] = d + 1;
                            halo_q.push_back(nidx);
                        }
                    }
                }
                for (int y = 0; y < kWorkH; ++y) {
                    std::uint8_t* trow = tidal_clean.row(y);
                    for (int x = 0; x < kWorkW; ++x) {
                        if (halo_dist[static_cast<std::size_t>(y * kWorkW + x)] > 0 && trow[x] == 0) {
                            trow[x] = 255;
                            ++grown_flat_px;
                        }
                    }
                }
            }
        }
    }

    if (high_grass_without_ocean && main_grown_flat_px < area_from_720(6000)) {
        return;
    }

    // ONNX 只读路径下从最终浅滩掩膜中扣除已属模型海面的像素，避免 ocean_ratio 与 tidal_ratio 重叠双计。
    if (!allow_nav_merge && has_ocean_mask) {
        for (int y = 0; y < kWorkH; ++y) {
            const std::uint8_t* orow = out.ocean.mask_small.row(y);
            const std::uint8_t* vr = valid.row(y);
            std::uint8_t* trow = tidal_clean.row(y);
            for (int x = 0; x < kWorkW; ++x) {
                if (vr[x] == 0 || orow[x] != 0) {
                    trow[x] = 0;
                }
            }
        }
    }

    const int tidal_px = count_nonzero(tidal_clean.view());
    if (tidal_px <= 0) {
        if (has_ocean_already) {
            detect_cross_lighting_connected_tidal_flat(small, hsv, valid, obs_valid, total_valid, obs_total_valid,
                                                       has_ocean_mask, has_pier_mask, allow_nav_merge, out);
        }
        return;
    }

    // 检测角色脚下及近身周围是否正涉水站在赶海浅滩上（严格左右居中对称 ROI）。
    const int fx0 = std::clamp(static_cast<int>(std::lround(kWorkW * 0.36)), 0, kWorkW - 1);
    const int fx1 = std::clamp(static_cast<int>(std::lround(kWorkW * 0.64)), fx0 + 1, kWorkW);
    const int fy0 = std::clamp(static_cast<int>(std::lround(kWorkH * 0.44)), 0, kWorkH - 1);
    const int fy1 = std::clamp(static_cast<int>(std::lround(kWorkH * 0.76)), fy0 + 1, kWorkH);
    int feet_valid = 0;
    int feet_tidal = 0;
    for (int y = fy0; y < fy1; ++y) {
        const std::uint8_t* vr = valid.row(y);
        const std::uint8_t* tr = tidal_clean.row(y);
        for (int x = fx0; x < fx1; ++x) {
            if (vr[x] == 0) continue;
            ++feet_valid;
            if (tr[x] != 0) ++feet_tidal;
        }
    }
    const double feet_tidal_ratio =
        (feet_valid > 0) ? (static_cast<double>(feet_tidal) / static_cast<double>(feet_valid)) : 0.0;
    const double full_tidal_ratio = static_cast<double>(tidal_px) / static_cast<double>(total_valid);
    const double grown_flat_ratio = static_cast<double>(grown_flat_px) / static_cast<double>(total_valid);
    const bool on_flat =
        (feet_tidal_ratio >= 0.15) || (full_tidal_ratio >= 0.20 && feet_tidal_ratio >= 0.06);

    out.tidal_mask_small = std::move(tidal_clean);
    // ONNX 路径下若仅为普通干沙滩旁的一条窄青浪带（脚下未踏滩且无大片连通海藻浅滩），
    // 先尝试跨光照浅滩补检（仅非晴天光照生效），否则保留 tidal_mask_small 供草地统计剔除浅水并保持 tidal_ratio=0。
    if (allow_nav_merge || on_flat || grown_flat_ratio >= 0.05) {
        out.tidal_ratio = full_tidal_ratio;
        out.on_tidal_flat = on_flat;
    } else if (has_ocean_already && full_tidal_ratio < 0.06) {
        detect_cross_lighting_connected_tidal_flat(small, hsv, valid, obs_valid, total_valid, obs_total_valid,
                                                   has_ocean_mask, has_pier_mask, allow_nav_merge, out);
    }

    if (allow_nav_merge && out.raw_deep_ocean_ratio < 0.03 && !out.on_tidal_flat) {
        const int prev_px = out.ocean.mask_small.empty() ? 0 : count_nonzero(out.ocean.mask_small.view());
        Image merged_nav = out.ocean.mask_small.empty()
                               ? out.tidal_mask_small.clone()
                               : or_binary(out.ocean.mask_small.view(), out.tidal_mask_small.view());
        const int nav_px = count_nonzero(merged_nav.view());
        if (nav_px > prev_px) {
            out.ocean.mask_small = std::move(merged_nav);
            out.ocean.ocean_area_720 = static_cast<int>(std::lround(nav_px * kAreaTo720));
            out.ocean.ocean_ratio = static_cast<double>(nav_px) / static_cast<double>(total_valid);
            if (out.ocean.mode == OceanLightingMode::None) {
                out.ocean.mode = OceanLightingMode::WarmCyanEmerald;
            }
            if (out.raw_deep_ocean_ratio < 0.015) {
                out.used_tidal_fallback = true;
            }
        }
    }
}

void refine_nearshore_and_tidal_masks(const ImageView& frame_bgr,
                                      const CoordMapper* mapper,
                                      CoastalSceneSegment& out) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3 ||
        out.ocean.mask_small.empty() ||
        out.ocean.mask_small.width() != kWorkW ||
        out.ocean.mask_small.height() != kWorkH) {
        return;
    }

    const Image small = downsample_work(frame_bgr);
    if (small.empty()) return;
    const Image hsv = bgr_to_hsv(small.view());
    const Image valid = build_hud_valid_mask_small(kWorkW, kWorkH, /*bazaar_layout=*/false, mapper);
    const int total_valid = std::max(1, count_nonzero(valid.view()));

    int warm_ctx_cnt = 0;
    int grass_cnt = 0;
    int cool_snow_cnt = 0;
    for (int y = 0; y < kWorkH; ++y) {
        const std::uint8_t* vr = valid.row(y);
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
            if (r - b >= 18 && r >= 70) ++warm_ctx_cnt;
            if (h >= 34 && h <= 74 && s >= 75 && v >= 55 && g >= r + 8 && g >= b + 12) ++grass_cnt;
            if (v >= 150 && s < 60 && b >= r - 6 && b >= g - 6) ++cool_snow_cnt;
        }
    }
    const double warm_ctx = static_cast<double>(warm_ctx_cnt) / static_cast<double>(total_valid);
    const double grass_r = static_cast<double>(grass_cnt) / static_cast<double>(total_valid);
    const double cool_snow_r = static_cast<double>(cool_snow_cnt) / static_cast<double>(total_valid);

    const Image deep_anchor_owned =
        (!out.raw_deep_mask_small.empty() && count_nonzero(out.raw_deep_mask_small.view()) > 0)
            ? out.raw_deep_mask_small.clone()
            : out.ocean.mask_small.clone();
    const ImageView deep_anchor = deep_anchor_owned.view();
    const int deep_px = count_nonzero(deep_anchor);
    std::vector<float> dist_to_deep;
    if (deep_px > 0) {
        dist_to_deep = compute_edt_l2(deep_anchor);
    }

    // A. 日间焦散青绿近岸水带 + 夜间低画质涉水槽测地补齐（紧贴深海 <=18px@320w，不污染夕阳暖海）：
    if (deep_px >= area_from_720(10000) && warm_ctx < 0.42 && cool_snow_r < 0.25 &&
        dist_to_deep.size() == static_cast<std::size_t>(kWorkW * kWorkH)) {
        double deep_med_v = 115.0;
        double deep_med_rb = 0.15;
        compute_mask_color_stats(small.view(), hsv.view(), deep_anchor, deep_med_v, deep_med_rb);
        const bool allow_night_trough = (warm_ctx < 0.12 && deep_med_v <= 142.0);
        {
            Image shelf(kWorkW, kWorkH, 1, 0);
            int shelf_cnt = 0;
            for (int y = 0; y < kWorkH; ++y) {
                const std::uint8_t* vr = valid.row(y);
                const std::uint8_t* br = small.row(y);
                const std::uint8_t* hr = hsv.row(y);
                const float* dr = dist_to_deep.data() + static_cast<std::size_t>(y * kWorkW);
                std::uint8_t* dst = shelf.row(y);
                for (int x = 0; x < kWorkW; ++x) {
                    if (vr[x] == 0 || dr[x] > 18.0f) continue;
                    const int b = br[x * 3 + 0];
                    const int g = br[x * 3 + 1];
                    const int r = br[x * 3 + 2];
                    const int h = hr[x * 3 + 0];
                    const int s = hr[x * 3 + 1];
                    const int v = hr[x * 3 + 2];
                    const double rb = static_cast<double>(r) / std::max(b, 1);
                    const double rg = static_cast<double>(r) / std::max(g, 1);
                    const int bg = b - g;
                    const bool pure_cyan_shelf =
                        (h >= 85 && h <= 99 && s >= 105 && v >= 56 && v <= 228 &&
                         rb <= 0.48 && rg <= 0.45 && bg >= -22);
                    const bool dark_trough =
                        allow_night_trough &&
                        (h >= 93 && h <= 114 && s >= 68 && v >= 52 && v <= 124 &&
                         bg >= 6 && bg <= 26 && rb <= 0.66 && rg <= 0.78 && (b - r) >= 22);
                    if (pure_cyan_shelf || dark_trough) {
                        dst[x] = 255;
                        ++shelf_cnt;
                    }
                }
            }
            if (shelf_cnt >= area_from_720(2500)) {
                shelf = morph_open_binary(shelf.view(), 3);
                Image merged = or_binary(out.ocean.mask_small.view(), shelf.view());
                merged = filter_components_custom(
                    merged.view(), [&](const ComponentStat&, const std::vector<int>& pts) {
                        for (int idx : pts) {
                            if (deep_anchor.row(idx / kWorkW)[idx % kWorkW] != 0) return true;
                        }
                        return false;
                    });
                const int merged_px = count_nonzero(merged.view());
                if (merged_px > count_nonzero(out.ocean.mask_small.view())) {
                    out.ocean.mask_small = std::move(merged);
                    out.ocean.ocean_area_720 = static_cast<int>(std::lround(merged_px * kAreaTo720));
                    out.ocean.ocean_ratio = static_cast<double>(merged_px) / static_cast<double>(total_valid);
                }
            }
        }
    }

    // B. 连通绿松石/海葵赶海浅滩独立识别。
    detect_connected_tidal_flat(small.view(), hsv.view(), valid.view(), grass_r, cool_snow_r,
                                /*allow_nav_merge=*/true, out);
}

// 统计 HUD 有效陆地区（非海面且非木码头）的绿草/雪地/沙滩比例，仅用于内陆防越界与宽沙滩区分，
// 严禁反向修改或覆盖 coastal_seg.onnx 产出的海面与木码头掩膜。
void populate_inland_surface_ratios(const ImageView& frame_bgr,
                                    const CoordMapper* mapper,
                                    CoastalSceneSegment& out) {
    out.inland_grass_ratio = 0.0;
    out.inland_snow_ratio = 0.0;
    out.beach_sand_ratio = 0.0;
    if (frame_bgr.empty() || frame_bgr.channels() < 3) {
        return;
    }

    const Image small = downsample_work(frame_bgr);
    if (small.empty()) {
        return;
    }
    const Image hsv = bgr_to_hsv(small.view());
    const Image gray = to_gray8(small.view());
    const Image hud_valid = build_hud_valid_mask_small(kWorkW, kWorkH, /*bazaar_layout=*/false, mapper);
    const bool has_ocean = (!out.ocean.mask_small.empty() &&
                            out.ocean.mask_small.width() == kWorkW &&
                            out.ocean.mask_small.height() == kWorkH);
    const bool has_pier = (!out.pier_mask_small.empty() &&
                           out.pier_mask_small.width() == kWorkW &&
                           out.pier_mask_small.height() == kWorkH);
    const bool has_tidal = (!out.tidal_mask_small.empty() &&
                            out.tidal_mask_small.width() == kWorkW &&
                            out.tidal_mask_small.height() == kWorkH);
    const bool has_beach_shoal = (!out.beach_shoal_mask_small.empty() &&
                                  out.beach_shoal_mask_small.width() == kWorkW &&
                                  out.beach_shoal_mask_small.height() == kWorkH);
    const bool night_star_grass = is_night_star_grass_inland(
        small.view(), hsv.view(), hud_valid.view(),
        has_ocean ? out.ocean.mask_small.view() : ImageView{},
        has_pier ? out.pier_mask_small.view() : ImageView{},
        out.raw_deep_ocean_ratio);

    // 沙滩统计带覆盖 y∈[18%, 86%]（避开顶栏与底边），兼顾面海背沙/掉头后干沙滩位于上半屏的构图。
    const int sand_y0 = kWorkH * 18 / 100;
    const int sand_y1 = kWorkH * 86 / 100;
    int land_total = 0;
    int grass_cnt = 0;
    int snow_cnt = 0;
    int sand_band_total = 0;
    int sand_cnt = 0;

    for (int y = 0; y < kWorkH; ++y) {
        const std::uint8_t* vr = hud_valid.row(y);
        const std::uint8_t* br = small.row(y);
        const std::uint8_t* hr = hsv.row(y);
        const std::uint8_t* gr_cur = gray.row(y);
        const std::uint8_t* gr_up = (y > 0) ? gray.row(y - 1) : gr_cur;
        const std::uint8_t* gr_dn = (y + 1 < kWorkH) ? gray.row(y + 1) : gr_cur;
        const std::uint8_t* orow = has_ocean ? out.ocean.mask_small.row(y) : nullptr;
        const std::uint8_t* prow = has_pier ? out.pier_mask_small.row(y) : nullptr;
        const std::uint8_t* trow = (has_tidal && !night_star_grass) ? out.tidal_mask_small.row(y) : nullptr;
        const std::uint8_t* srow = (has_beach_shoal && !night_star_grass) ? out.beach_shoal_mask_small.row(y) : nullptr;
        const bool in_sand_band = (y >= sand_y0 && y < sand_y1);
        for (int x = 0; x < kWorkW; ++x) {
            if (vr[x] == 0) continue;
            if (orow != nullptr && orow[x] != 0) continue;
            if (prow != nullptr && prow[x] != 0) continue;
            if (trow != nullptr && trow[x] != 0) continue;
            if (srow != nullptr && srow[x] != 0) continue;

            ++land_total;
            const int b = br[x * 3 + 0];
            const int g = br[x * 3 + 1];
            const int r = br[x * 3 + 2];
            const int h = hr[x * 3 + 0];
            const int s = hr[x * 3 + 1];
            const int v = hr[x * 3 + 2];

            // 剔除偏青偏蓝浅滩水色（H>=72 且 B>=R+14），避免潮间带青绿浅水被误计入内陆绿草；
            // 若已确认夜间青绿星草内陆（无深海+大片青绿草+地面暖黄星斑），将该青绿草地如实计入 inland_grass_ratio。
            const bool is_cool_shallow = (h >= 72 && b >= r + 14);
            const bool is_night_teal_turf =
                (h >= 70 && h <= 98 && s >= 75 && v >= 45 && v <= 150 && (g - r) >= 16 && (b - r) >= 16);
            const bool is_grass =
                (night_star_grass && is_night_teal_turf) ||
                (!is_cool_shallow && h >= 34 && h <= 82 && s >= 65 && v >= 45 && g >= r + 8 && g >= b + 10);
            // 仅将真实高亮冷白雪地计入 inland_snow_ratio，排除拂晓/月光淡紫灰平沙滩（实测 V∈[165,188], S≈20..33）。
            const bool is_snow =
                (v >= 198 && s <= 35 && r >= 175 && g >= 180 && b >= 190 &&
                 b >= r - 8 && b >= g - 8);
            if (is_grass) {
                ++grass_cnt;
            } else if (is_snow) {
                ++snow_cnt;
            }
            if (in_sand_band) {
                ++sand_band_total;
                if (!is_grass && !is_snow) {
                    // 1) 白天与黄昏暖暗沙滩：要求真实黄棕暖色 (G>=B+3, H∈[3,34])，严格排除洋红/暮色石砖 (G≈B, H=0)。
                    const bool is_warm_sand =
                        (r >= 78 && g >= 52 && b >= 36 &&
                         r >= g - 10 && g >= b + 3 &&
                         (r - b) >= 8 && (r - b) <= 95 &&
                         h >= 3 && h <= 34 && s <= 178);
                    // 2) 夜间与拂晓/月光低纹理冷蓝灰/冷紫灰干湿沙滩：要求局部梯度平滑且 B>R/B>G、低中饱和，
                    //    覆盖 V<=192 平滑冷紫灰平滩，同时与高亮冷白雪地（V>=198, G>=180）及高纹理石砖/岩壁严格隔离。
                    const int xl = std::max(0, x - 1);
                    const int xr = std::min(kWorkW - 1, x + 1);
                    const int gx = std::abs(static_cast<int>(gr_cur[xr]) - static_cast<int>(gr_cur[xl]));
                    const int gy = std::abs(static_cast<int>(gr_dn[x]) - static_cast<int>(gr_up[x]));
                    const bool smooth_px = (gx + gy <= 14);
                    const bool is_night_cool_sand =
                        smooth_px && !is_night_teal_turf &&
                        (r >= 52 && r <= 182 && g >= 54 && g <= 178 && b >= 66 && b <= 192 &&
                         (b - r) >= 4 && (b - r) <= 36 &&
                         (b - g) >= 3 && (b - g) <= 30 &&
                         std::abs(r - g) <= 18 &&
                         s >= 16 && s <= 95 && v >= 66 && v <= 192 &&
                         h >= 98 && h <= 155);
                    // 3) 晨昏低纹理玫瑰灰棕干湿沙滩（如 R15 t0804s 实测 R=121..147, G=108..140, B=107..142, S≈12..36）：
                    //    严格受 smooth_px (gx+gy<=14) 与 !is_night_teal_turf 门控，要求轻微偏暖/玫瑰红 (R>=G+1, R>=B+2)
                    //    且 |G-B|<=8、R-B<=28、S∈[5,52]、V∈[74,188]，填平 is_warm_sand (G>=B+3) 与 is_night_cool_sand
                    //    (B-R>=4) 之间的色度夹缝，同时隔离中性灰平石 (R<=B, S<5)、暮色洋红石砖 (S≈70, R-B=32)、
                    //    高纹理岩壁/村庄石砖 (gx+gy>14) 与高亮冷白雪 (V>=198)。
                    const bool is_dusk_neutral_sand =
                        smooth_px && !is_night_teal_turf &&
                        (r >= 74 && r <= 188 && g >= 60 && g <= 184 && b >= 60 && b <= 184 &&
                         r >= g + 1 && r >= b + 2 &&
                         std::abs(g - b) <= 8 &&
                         (r - b) <= 28 &&
                         s >= 5 && s <= 52 &&
                         v >= 74 && v <= 188);
                    if (is_warm_sand || is_night_cool_sand || is_dusk_neutral_sand) {
                        ++sand_cnt;
                    }
                }
            }
        }
    }

    const int total_valid = std::max(1, count_nonzero(hud_valid.view()));
    if (land_total >= 60) {
        // 当角色站在满屏宽浅滩上（on_tidal_flat && tidal_ratio >= 0.50）且扣除水域后仅剩不足 25% 的极小边角碎片时，
        // 为分母设置 total_valid/4 下限，避免 2%~4% 的远景边角草点被极小分母放大为 >0.50 的伪内陆草地占比。
        const int denom = (out.on_tidal_flat && out.tidal_ratio >= 0.50)
                              ? std::max(land_total, total_valid / 4)
                              : land_total;
        out.inland_grass_ratio = static_cast<double>(grass_cnt) / static_cast<double>(denom);
        out.inland_snow_ratio = static_cast<double>(snow_cnt) / static_cast<double>(denom);
    }
    if (sand_band_total >= 40) {
        out.beach_sand_ratio = static_cast<double>(sand_cnt) / static_cast<double>(sand_band_total);
    }
}

// 委托 L0 可分离单调队列矩形膨胀（radius=12 等价 25x25 核），供浅滩拓扑桥接使用。
Image dilate_box_fast(const ImageView& mask, int radius) {
    if (mask.empty() || mask.channels() != 1 || radius <= 0) {
        return Image::from_view(mask);
    }
    const common::GrayBuffer buf = common::dilate_rect(
        common::GrayView{mask.data(), mask.width(), mask.height(), mask.stride()}, radius);
    Image out(buf.width, buf.height, 1, 0);
    for (int y = 0; y < buf.height; ++y) {
        const std::uint8_t* src = buf.row(y);
        std::uint8_t* dst = out.row(y);
        for (int x = 0; x < buf.width; ++x) {
            dst[x] = (src[x] != 0) ? 255u : 0u;
        }
    }
    return out;
}

bool is_beach_true_green_grass_pixel(int b, int g, int r, int h, int s, int v, bool night_star_grass) noexcept {
    // 剔除偏青蓝浅水色，避免把真浅滩误伤为绿草；同时在夜星草内陆场景纳入夜青绿草地判定。
    const bool is_cool_shallow = (h >= 72 && b >= r + 14);
    const bool is_night_teal_turf =
        (h >= 70 && h <= 98 && s >= 75 && v >= 45 && v <= 150 && (g - r) >= 16 && (b - r) >= 16);
    if (night_star_grass && is_night_teal_turf) {
        return true;
    }
    return !is_cool_shallow && h >= 34 && h <= 82 && s >= 55 && v >= 42 && g >= r + 8 && g >= b + 10;
}

// 高饱和正翠绿草地像素（区分纯内陆草坪/草坡 H>=50,S>=135 与阳光黄绿海葵浅滩 H≈43..48,S≈115..132）。
bool is_beach_vivid_turf_grass_pixel(int b, int g, int r, int h, int s, int v) noexcept {
    const bool is_cool_shallow = (h >= 72 && b >= r + 14);
    return !is_cool_shallow && h >= 50 && h <= 82 && s >= 135 && v >= 42 && g >= r + 14 && g >= b + 16;
}

// 宽阳光海葵浅滩确认后，对 tidal_mask_small 边界紧邻的黄绿海藻水体做有界 8-连通补齐：
// 吸收远景边缘未被 beach_seg 覆盖的同源阳光海葵泛黄像素（防止推高 inland_grass_ratio），
// 同时以暖干沙（g < r+8 || g < b+10）与高饱和正翠绿草（is_beach_vivid_turf_grass_pixel）为硬断路，绝不跨沙蔓延至真草坪。
void expand_sunlit_seaweed_halo_in_tidal(const ImageView& small_180,
                                         const ImageView& hsv_180,
                                         const ImageView& hud_valid_180,
                                         const ImageView& deep_safe_180,
                                         const ImageView& pier_180,
                                         Image& tidal_180,
                                         int max_steps) {
    if (small_180.empty() || hsv_180.empty() || hud_valid_180.empty() || tidal_180.empty() || max_steps <= 0) {
        return;
    }
    const bool has_deep = (!deep_safe_180.empty() && deep_safe_180.width() == kWorkW && deep_safe_180.height() == kWorkH);
    const bool has_pier = (!pier_180.empty() && pier_180.width() == kWorkW && pier_180.height() == kWorkH);
    std::vector<int> dist(static_cast<std::size_t>(kWorkW * kWorkH), -1);
    std::vector<int> q;
    q.reserve(static_cast<std::size_t>(kWorkW * kWorkH / 4));
    for (int y = 0; y < kWorkH; ++y) {
        const std::uint8_t* tr = tidal_180.row(y);
        for (int x = 0; x < kWorkW; ++x) {
            if (tr[x] != 0) {
                const int idx = y * kWorkW + x;
                dist[static_cast<std::size_t>(idx)] = 0;
                q.push_back(idx);
            }
        }
    }
    for (std::size_t head = 0; head < q.size(); ++head) {
        const int idx = q[head];
        const int d = dist[static_cast<std::size_t>(idx)];
        if (d >= max_steps) continue;
        const int cx = idx % kWorkW;
        const int cy = idx / kWorkW;
        for (int dy = -1; dy <= 1; ++dy) {
            const int ny = cy + dy;
            if (ny < 0 || ny >= kWorkH) continue;
            const std::uint8_t* vr = hud_valid_180.row(ny);
            const std::uint8_t* br = small_180.row(ny);
            const std::uint8_t* hr = hsv_180.row(ny);
            const std::uint8_t* dr = has_deep ? deep_safe_180.row(ny) : nullptr;
            const std::uint8_t* pr = has_pier ? pier_180.row(ny) : nullptr;
            for (int dx = -1; dx <= 1; ++dx) {
                if (dx == 0 && dy == 0) continue;
                const int nx = cx + dx;
                if (nx < 0 || nx >= kWorkW) continue;
                const int nidx = ny * kWorkW + nx;
                if (dist[static_cast<std::size_t>(nidx)] >= 0) continue;
                if (vr[nx] == 0) continue;
                if (dr != nullptr && dr[nx] != 0) continue;
                if (pr != nullptr && pr[nx] != 0) continue;
                const int nb = br[nx * 3 + 0];
                const int ng = br[nx * 3 + 1];
                const int nr = br[nx * 3 + 2];
                const int nh = hr[nx * 3 + 0];
                const int ns = hr[nx * 3 + 1];
                const int nv = hr[nx * 3 + 2];
                if (is_beach_vivid_turf_grass_pixel(nb, ng, nr, nh, ns, nv)) continue;
                const bool is_sunlit_seaweed =
                    (nh >= 34 && nh <= 72 && ns >= 55 && ns <= 155 && nv >= 62 &&
                     ng >= nr + 8 && ng >= nb + 10);
                if (!is_sunlit_seaweed) continue;
                dist[static_cast<std::size_t>(nidx)] = d + 1;
                q.push_back(nidx);
            }
        }
    }
    for (int y = 0; y < kWorkH; ++y) {
        std::uint8_t* tr = tidal_180.row(y);
        for (int x = 0; x < kWorkW; ++x) {
            if (dist[static_cast<std::size_t>(y * kWorkW + x)] > 0) {
                tr[x] = 255;
            }
        }
    }
}

} // namespace petit::water_detail
