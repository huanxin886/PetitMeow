#include "petit/water_vision.hpp"
#include "water_internal.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

#include "petit/coastal_contour.hpp"

namespace petit::water_detail {

// 跨光照连通赶海浅滩补检（供黄昏晚霞、阴天、暗光等非晴天艳蓝海光照下阶段 1 冷绿松石未命中时调用）：
// - 以当前帧已确认海面掩膜（ONNX 或纯 C++ 深海）的中位色作为实时光照基准，避免写死晴天翠绿 HSV 区间；
// - 仅允许与海面同色且低亮暗的近岸浅水带 (<=28px@320w) 桥接模型低置信缝隙，暖红/亮粉干沙滩天然断路；
// - 从桥接后的海面边界向无干沙阻隔的暗橄榄/暗黄绿湿浅滩做 8-连通测地泛洪，严格隔离干沙背后的真草地（如黄星草地）；
// - ONNX 只读路径 (allow_nav_merge=false) 绝不修改 ocean/raw_deep/pier 掩膜，且全部 ROI 严格左右镜像对称。
void detect_cross_lighting_connected_tidal_flat(const ImageView& small,
                                                const ImageView& hsv,
                                                const ImageView& valid,
                                                const ImageView& obs_valid,
                                                int total_valid,
                                                int obs_total_valid,
                                                bool has_ocean_mask,
                                                bool has_pier_mask,
                                                bool allow_nav_merge,
                                                CoastalSceneSegment& out) {
    if (!has_ocean_mask) {
        return;
    }

    Image ocean_seed(kWorkW, kWorkH, 1, 0);
    std::vector<int> oc_bs;
    std::vector<int> oc_gs;
    std::vector<int> oc_rs;
    std::vector<int> oc_ss;
    std::vector<int> oc_vs;
    oc_bs.reserve(static_cast<std::size_t>(kWorkW * kWorkH / 4));
    oc_gs.reserve(static_cast<std::size_t>(kWorkW * kWorkH / 4));
    oc_rs.reserve(static_cast<std::size_t>(kWorkW * kWorkH / 4));
    oc_ss.reserve(static_cast<std::size_t>(kWorkW * kWorkH / 4));
    oc_vs.reserve(static_cast<std::size_t>(kWorkW * kWorkH / 4));

    for (int y = 0; y < kWorkH; ++y) {
        const std::uint8_t* vr = obs_valid.row(y);
        const std::uint8_t* orow = out.ocean.mask_small.row(y);
        const std::uint8_t* br = small.row(y);
        const std::uint8_t* hr = hsv.row(y);
        std::uint8_t* srow = ocean_seed.row(y);
        for (int x = 0; x < kWorkW; ++x) {
            if (vr[x] == 0 || orow[x] == 0) continue;
            srow[x] = 255;
            oc_bs.push_back(br[x * 3 + 0]);
            oc_gs.push_back(br[x * 3 + 1]);
            oc_rs.push_back(br[x * 3 + 2]);
            oc_ss.push_back(hr[x * 3 + 1]);
            oc_vs.push_back(hr[x * 3 + 2]);
        }
    }
    if (static_cast<int>(oc_bs.size()) < area_from_720(6000)) {
        return;
    }

    auto median_of = [](std::vector<int>& vals) -> int {
        const std::size_t mid = vals.size() / 2;
        std::nth_element(vals.begin(), vals.begin() + static_cast<std::ptrdiff_t>(mid), vals.end());
        return vals[mid];
    };
    const int oc_b = median_of(oc_bs);
    const int oc_g = median_of(oc_gs);
    const int oc_r = median_of(oc_rs);
    const int oc_s = median_of(oc_ss);
    const int oc_v = median_of(oc_vs);
    const int oc_rg = oc_r - oc_g;
    const int oc_br = oc_b - oc_r;

    // 仅在非晴天艳蓝海光照（黄昏暖红/暗棕海面、阴天低饱和海面或暗光/夜景海面）启用跨光照补检；
    // 晴天艳蓝海下仍严格由阶段 1 冷绿松石路径独占，确保晴天真草地零回归。
    const bool non_sunny_ocean = (oc_br < 35) || (oc_v <= 115) || (oc_s <= 125);
    if (!non_sunny_ocean) {
        return;
    }

    const std::vector<float> dist_to_ocean = compute_edt_l2(ocean_seed.view());
    if (dist_to_ocean.size() != static_cast<std::size_t>(kWorkW * kWorkH)) {
        return;
    }

    // 1. 同色近岸浅水桥接：吸收紧贴深海（<=28px@320w）且与海面中位色一致的低置信暗浅水，
    //    同时以 (R-G)<=oc_rg+6 与亮度上限硬截断暖红/亮粉干沙滩，绝不越过干沙隔离带。
    Image water_cand(kWorkW, kWorkH, 1, 0);
    std::vector<int> queue;
    queue.reserve(static_cast<std::size_t>(kWorkW * kWorkH / 3));
    Image ext_ocean(kWorkW, kWorkH, 1, 0);
    const int max_bridge_v = std::min(125, oc_v + 16);
    for (int y = 0; y < kWorkH; ++y) {
        const std::uint8_t* vr = obs_valid.row(y);
        const std::uint8_t* srow = ocean_seed.row(y);
        const std::uint8_t* prow = has_pier_mask ? out.pier_mask_small.row(y) : nullptr;
        const std::uint8_t* br = small.row(y);
        const std::uint8_t* hr = hsv.row(y);
        const float* dr = dist_to_ocean.data() + static_cast<std::size_t>(y * kWorkW);
        std::uint8_t* wrow = water_cand.row(y);
        std::uint8_t* erow = ext_ocean.row(y);
        for (int x = 0; x < kWorkW; ++x) {
            if (vr[x] == 0) continue;
            if (srow[x] != 0) {
                wrow[x] = 255;
                erow[x] = 255;
                queue.push_back(y * kWorkW + x);
                continue;
            }
            if (prow != nullptr && prow[x] != 0) continue;
            if (dr[x] > 28.0f) continue;
            const int b = br[x * 3 + 0];
            const int g = br[x * 3 + 1];
            const int r = br[x * 3 + 2];
            const int v = hr[x * 3 + 2];
            if (std::abs(r - oc_r) <= 16 && std::abs(g - oc_g) <= 14 && std::abs(b - oc_b) <= 14 &&
                (r - g) <= oc_rg + 6 && v <= max_bridge_v) {
                wrow[x] = 255;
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
            const std::uint8_t* wrow = water_cand.row(ny);
            std::uint8_t* erow = ext_ocean.row(ny);
            for (int dx = -1; dx <= 1; ++dx) {
                if (dx == 0 && dy == 0) continue;
                const int nx = cx + dx;
                if (nx < 0 || nx >= kWorkW) continue;
                if (erow[nx] != 0 || wrow[nx] == 0) continue;
                erow[nx] = 255;
                queue.push_back(ny * kWorkW + nx);
            }
        }
    }

    // 2. 跨光照湿浅滩候选（暗橄榄绿/暗黄绿/暗青绿海藻滩）+ 浅滩内部同海色湿水洼（仅维系滩内连通，不跨干沙）：
    //    暖红/黄干沙滩（H<28 或 R>G+2）与高明度亮黄星标（V>152）均被硬排除，构成绝对断路器。
    Image shoal_green(kWorkW, kWorkH, 1, 0);
    Image flat_cand(kWorkW, kWorkH, 1, 0);
    const int max_puddle_v = std::min(115, oc_v + 12);
    for (int y = 0; y < kWorkH; ++y) {
        const std::uint8_t* vr = obs_valid.row(y);
        const std::uint8_t* erow = ext_ocean.row(y);
        const std::uint8_t* prow = has_pier_mask ? out.pier_mask_small.row(y) : nullptr;
        const std::uint8_t* br = small.row(y);
        const std::uint8_t* hr = hsv.row(y);
        std::uint8_t* grow = shoal_green.row(y);
        std::uint8_t* crow = flat_cand.row(y);
        for (int x = 0; x < kWorkW; ++x) {
            if (vr[x] == 0 || erow[x] != 0) continue;
            if (prow != nullptr && prow[x] != 0) continue;
            const int b = br[x * 3 + 0];
            const int g = br[x * 3 + 1];
            const int r = br[x * 3 + 2];
            const int h = hr[x * 3 + 0];
            const int s = hr[x * 3 + 1];
            const int v = hr[x * 3 + 2];
            const bool is_dark_shoal_green =
                (h >= 28 && h <= 96 && s >= 46 && v >= 42 && v <= 152 && g >= r - 2 &&
                 ((g >= b + 12) || (h >= 68 && b >= r + 10 && g >= r + 10)));
            // 黄昏/金光浅水折射区中位亮度可达 V=153..192，以严格绿通道优势 (g>=r+10, g>=b+14) 与暖干沙/亮黄星标硬隔离。
            const bool is_sunset_golden_shallow =
                (h >= 34 && h <= 86 && s >= 60 && v > 152 && v <= 192 &&
                 (g - r) >= 10 && (g - b) >= 14);
            const bool is_shoal_green = is_dark_shoal_green || is_sunset_golden_shallow;
            if (is_shoal_green) {
                grow[x] = 255;
                crow[x] = 255;
                continue;
            }
            const bool is_wet_puddle =
                (std::abs(r - oc_r) <= 14 && std::abs(g - oc_g) <= 12 && std::abs(b - oc_b) <= 12 &&
                 (r - g) <= oc_rg + 6 && v <= max_puddle_v);
            if (is_wet_puddle) {
                crow[x] = 255;
            }
        }
    }

    // 3. 计算与扩展海面 5x5 邻域直接接壤的湿浅滩种子，并按 8-连通分量筛选（要求实面积>=6000@720p 且实贴边>=25px）。
    Image seed_mask(kWorkW, kWorkH, 1, 0);
    for (int y = 0; y < kWorkH; ++y) {
        const std::uint8_t* grow = shoal_green.row(y);
        std::uint8_t* srow = seed_mask.row(y);
        const int y0 = std::max(0, y - 2);
        const int y1 = std::min(kWorkH - 1, y + 2);
        for (int x = 0; x < kWorkW; ++x) {
            if (grow[x] == 0) continue;
            const int x0 = std::max(0, x - 2);
            const int x1 = std::min(kWorkW - 1, x + 2);
            bool touches_ocean = false;
            for (int yy = y0; yy <= y1 && !touches_ocean; ++yy) {
                const std::uint8_t* erow = ext_ocean.row(yy);
                for (int xx = x0; xx <= x1; ++xx) {
                    if (erow[xx] != 0) {
                        touches_ocean = true;
                        break;
                    }
                }
            }
            if (touches_ocean) {
                srow[x] = 255;
            }
        }
    }

    Image tidal_clean(kWorkW, kWorkH, 1, 0);
    std::vector<std::uint8_t> visited(static_cast<std::size_t>(kWorkW * kWorkH), 0);
    std::vector<int> comp_pts;
    comp_pts.reserve(4096);
    const int min_comp_olive_px = area_from_720(6000);
    for (int y = 0; y < kWorkH; ++y) {
        const std::uint8_t* srow = seed_mask.row(y);
        for (int x = 0; x < kWorkW; ++x) {
            const int start_idx = y * kWorkW + x;
            if (srow[x] == 0 || visited[static_cast<std::size_t>(start_idx)] != 0) continue;
            comp_pts.clear();
            visited[static_cast<std::size_t>(start_idx)] = 1;
            comp_pts.push_back(start_idx);
            int comp_olive = 0;
            int comp_contact = 0;
            for (std::size_t head = 0; head < comp_pts.size(); ++head) {
                const int idx = comp_pts[head];
                const int cx = idx % kWorkW;
                const int cy = idx / kWorkW;
                if (shoal_green.row(cy)[cx] != 0) ++comp_olive;
                if (seed_mask.row(cy)[cx] != 0) ++comp_contact;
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
                        comp_pts.push_back(nidx);
                    }
                }
            }
            if (comp_olive >= min_comp_olive_px && comp_contact >= 25) {
                for (int idx : comp_pts) {
                    tidal_clean.row(idx / kWorkW)[idx % kWorkW] = 255;
                }
            }
        }
    }

    // 在严格对称的 obs_valid 与居中脚部 ROI 内统计连通浅滩覆盖度，杜绝左右 HUD 偏置。
    const int fx0 = std::clamp(static_cast<int>(std::lround(kWorkW * 0.36)), 0, kWorkW - 1);
    const int fx1 = std::clamp(static_cast<int>(std::lround(kWorkW * 0.64)), fx0 + 1, kWorkW);
    const int fy0 = std::clamp(static_cast<int>(std::lround(kWorkH * 0.44)), 0, kWorkH - 1);
    const int fy1 = std::clamp(static_cast<int>(std::lround(kWorkH * 0.76)), fy0 + 1, kWorkH);
    int olive_tidal_px = 0;
    int feet_valid = 0;
    int feet_olive = 0;
    for (int y = 0; y < kWorkH; ++y) {
        const std::uint8_t* vr = obs_valid.row(y);
        const std::uint8_t* tr = tidal_clean.row(y);
        const std::uint8_t* gr = shoal_green.row(y);
        const bool in_fy = (y >= fy0 && y < fy1);
        for (int x = 0; x < kWorkW; ++x) {
            if (vr[x] == 0) continue;
            const bool is_olv_tidal = (tr[x] != 0 && gr[x] != 0);
            if (is_olv_tidal) ++olive_tidal_px;
            if (in_fy && x >= fx0 && x < fx1) {
                ++feet_valid;
                if (is_olv_tidal) ++feet_olive;
            }
        }
    }
    if (olive_tidal_px <= 0) {
        return;
    }

    // ONNX 只读路径下从最终浅滩掩膜中扣除已属模型海面与 HUD 屏蔽区的像素，避免重叠双计。
    if (!allow_nav_merge) {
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
        return;
    }

    const double olive_ratio = static_cast<double>(olive_tidal_px) / static_cast<double>(obs_total_valid);
    const double feet_olive_ratio =
        (feet_valid > 0) ? (static_cast<double>(feet_olive) / static_cast<double>(feet_valid)) : 0.0;
    const double full_tidal_ratio = static_cast<double>(tidal_px) / static_cast<double>(total_valid);
    // 实拍护城河：端点 A 礁石旁窄绿水带 olive_ratio <= 0.113，而真实黄昏海葵浅滩 olive_ratio >= 0.230 且脚下覆盖高。
    const bool on_flat =
        (olive_ratio >= 0.16 && feet_olive_ratio >= 0.20) ||
        (olive_ratio >= 0.24 && feet_olive_ratio >= 0.10);

    out.tidal_mask_small = std::move(tidal_clean);
    // 仅当确实踏滩或存在宽阔连通浅滩 (>=16%) 时上报 tidal_ratio / on_tidal_flat，
    // 防止普通沙滩/大礁石旁 3%~11% 的窄近岸浅水误拉高 tidal_ratio 触发误回切。
    if (on_flat || olive_ratio >= 0.16) {
        out.tidal_ratio = full_tidal_ratio;
        out.on_tidal_flat = on_flat;
    }
}

// 独立像素级识别夜间青绿星草内陆（不受 ONNX 将青绿星草误判为深海的循环屏蔽影响）：
// 夜间星草内陆发光黄星斑（高饱和亮黄：S>=115, V>=145, R-B>=65, G-B>=52），
// 严格排除白天/黄昏低饱和米黄沙滩与木码头阴影板材（实测 S≈95..101, V≈116..138, R-B≈46..52）。
bool is_night_star_flower_pixel(int b, int g, int r, int h, int s, int v) noexcept {
    return h >= 18 && h <= 40 && s >= 115 && v >= 145 &&
           r >= 140 && g >= 125 && (r - b) >= 65 && (g - b) >= 52 &&
           (r - g) >= -22 && (r - g) <= 42;
}

// 必须同时满足：
// 1) 无真实高饱和深海蓝锚点（H∈[94,116], S>=215, V>=115, B>=G+10, B>=R+40 占比 < 3%）；
// 2) 暗夜低亮度背景（meanV <= 134）+ 大片青绿星草底色（H∈[72,95], S>=78, V∈[45,155], G-R>=18, B-R>=18 占比 >= 22%）；
// 3) 排除居中角色圆与对称底角 HUD 后存在显著高饱和发光暖黄五角星斑（占比 >= 1.2% 或最大连通块 >= 45 px）。
bool is_night_star_grass_inland_raw(const ImageView& small,
                                    const ImageView& hsv,
                                    const ImageView& pier_mask) {
    if (small.empty() || hsv.empty()) {
        return false;
    }
    const bool has_pier = (!pier_mask.empty() && pier_mask.width() == kWorkW && pier_mask.height() == kWorkH);
    constexpr int kAvatarCx = kWorkW / 2;
    constexpr int kAvatarCy = 98;
    constexpr int kAvatarR2 = 22 * 22;

    std::vector<std::uint8_t> star_mask(static_cast<std::size_t>(kWorkW * kWorkH), 0);
    int valid_cnt = 0;
    long long v_sum = 0;
    int deep_blue_cnt = 0;
    int true_blue_sea_cnt = 0;
    int night_teal_cnt = 0;
    int pure_grass_cnt = 0;
    int star_cnt = 0;
    for (int y = 24; y < kWorkH; ++y) {
        const std::uint8_t* br = small.row(y);
        const std::uint8_t* hr = hsv.row(y);
        const std::uint8_t* prow = has_pier ? pier_mask.row(y) : nullptr;
        const int dy = y - kAvatarCy;
        for (int x = 0; x < kWorkW; ++x) {
            if ((x < 96 || x >= kWorkW - 96) && y >= 130) continue;
            if (prow != nullptr && prow[x] != 0) continue;
            ++valid_cnt;
            const int b = br[x * 3 + 0];
            const int g = br[x * 3 + 1];
            const int r = br[x * 3 + 2];
            const int h = hr[x * 3 + 0];
            const int s = hr[x * 3 + 1];
            const int v = hr[x * 3 + 2];
            v_sum += v;
            if (h >= 94 && h <= 116 && s >= 215 && v >= 115 && (b - g) >= 10 && (b - r) >= 40) {
                ++deep_blue_cnt;
            }
            // 同步覆盖晴天蓝海 (H∈[92,135], B-R>=10) 与暮色/阴暗低饱和冷青灰深海
            // (H∈[66,135], S∈[16,72], V∈[35,145], B-R>=2, G-R>=2；与高饱和绿草 S>=85 / 夜星草 S>=130 严格隔离)，
            // 杜绝暮色绿苔浅滩跨越 45% 门限时整片真深海被误判为内陆草地清零导致 53%<->0% 闪灭。
            const bool is_day_blue_sea =
                (h >= 92 && h <= 135 && s >= 20 && v >= 40 && (b - r) >= 10);
            const bool is_dusk_cool_sea =
                (h >= 66 && h <= 135 && s >= 16 && s <= 72 && v >= 35 && v <= 145 &&
                 (b - r) >= 2 && (g - r) >= 2);
            if (is_day_blue_sea || is_dusk_cool_sea) {
                ++true_blue_sea_cnt;
            }
            if (h >= 72 && h <= 95 && s >= 78 && v >= 45 && v <= 155 && (g - r) >= 18 && (b - r) >= 18) {
                ++night_teal_cnt;
            }
            if (h >= 34 && h <= 82 && s >= 65 && v >= 45 && (g - r) >= 8 && (g - b) >= 10) {
                ++pure_grass_cnt;
            }
            const int dx = x - kAvatarCx;
            if (dx * dx + dy * dy <= kAvatarR2) continue;
            if (is_night_star_flower_pixel(b, g, r, h, s, v)) {
                star_mask[static_cast<std::size_t>(y * kWorkW + x)] = 255;
                ++star_cnt;
            }
        }
    }
    if (valid_cnt < 60) {
        return false;
    }
    const double deep_blue_ratio = static_cast<double>(deep_blue_cnt) / static_cast<double>(valid_cnt);
    if (deep_blue_ratio >= 0.03) {
        return false;
    }
    const double pure_grass_ratio = static_cast<double>(pure_grass_cnt) / static_cast<double>(valid_cnt);
    const double true_blue_sea_ratio = static_cast<double>(true_blue_sea_cnt) / static_cast<double>(valid_cnt);
    // R126: 无真实蓝海锚点且大片纯绿草地（G 显著高于 R/B，无需依赖暖黄星斑），
    // 直接确认误入内陆草地并清零 ONNX 误分割的假海面/浅滩掩膜（实测纯草地 pure_grass=88%、true_blue_sea=6.7%，
    // 真海/浅滩帧 true_blue_sea=51%~62%）。
    if (pure_grass_ratio >= 0.45 && true_blue_sea_ratio < 0.12) {
        return true;
    }
    const double mean_v = static_cast<double>(v_sum) / static_cast<double>(valid_cnt);
    if (mean_v > 134.0) {
        return false;
    }
    const double night_teal_ratio = static_cast<double>(night_teal_cnt) / static_cast<double>(valid_cnt);
    if (night_teal_ratio < 0.22) {
        return false;
    }
    const double star_ratio = static_cast<double>(star_cnt) / static_cast<double>(valid_cnt);
    if (star_ratio >= 0.012) {
        return true;
    }
    if (star_cnt < 45) {
        return false;
    }
    std::vector<std::uint8_t> vis(static_cast<std::size_t>(kWorkW * kWorkH), 0);
    std::vector<int> q;
    q.reserve(256);
    for (int y = 24; y < kWorkH; ++y) {
        for (int x = 0; x < kWorkW; ++x) {
            const int start = y * kWorkW + x;
            if (star_mask[static_cast<std::size_t>(start)] == 0 || vis[static_cast<std::size_t>(start)] != 0) continue;
            q.clear();
            q.push_back(start);
            vis[static_cast<std::size_t>(start)] = 1;
            for (std::size_t qi = 0; qi < q.size(); ++qi) {
                const int cur = q[qi];
                const int cx = cur % kWorkW;
                const int cy = cur / kWorkW;
                for (int ddy = -1; ddy <= 1; ++ddy) {
                    const int ny = cy + ddy;
                    if (ny < 24 || ny >= kWorkH) continue;
                    for (int ddx = -1; ddx <= 1; ++ddx) {
                        const int nx = cx + ddx;
                        if (nx < 0 || nx >= kWorkW) continue;
                        const int ni = ny * kWorkW + nx;
                        if (vis[static_cast<std::size_t>(ni)] == 0 && star_mask[static_cast<std::size_t>(ni)] != 0) {
                            vis[static_cast<std::size_t>(ni)] = 1;
                            q.push_back(ni);
                        }
                    }
                }
            }
            if (static_cast<int>(q.size()) >= 45) {
                return true;
            }
        }
    }
    return false;
}

// 识别夜间青绿星草内陆（如林间/星草谷）：仅在无真实深海锚点时生效，
// 依靠「大片青绿草坪底色 + 排除居中角色圆与对称底角 HUD 后的暖黄五角星斑连通块」与海葵浅滩严格分离。
bool is_night_star_grass_inland(const ImageView& small,
                                const ImageView& hsv,
                                const ImageView& /*hud_valid*/,
                                const ImageView& ocean_mask,
                                const ImageView& pier_mask,
                                double raw_deep_ocean_ratio) {
    if (small.empty() || hsv.empty()) {
        return false;
    }
    if (raw_deep_ocean_ratio >= 0.015) {
        return is_night_star_grass_inland_raw(small, hsv, pier_mask);
    }
    const bool has_ocean = (!ocean_mask.empty() && ocean_mask.width() == kWorkW && ocean_mask.height() == kWorkH);
    const bool has_pier = (!pier_mask.empty() && pier_mask.width() == kWorkW && pier_mask.height() == kWorkH);
    constexpr int kAvatarCx = kWorkW / 2;
    constexpr int kAvatarCy = 98;
    constexpr int kAvatarR2 = 22 * 22;

    std::vector<std::uint8_t> star_mask(static_cast<std::size_t>(kWorkW * kWorkH), 0);
    int valid_non_water = 0;
    long long v_sum = 0;
    int night_teal_cnt = 0;
    int star_cnt = 0;
    // 严格使用左右镜像对称的有效观测域（仅屏蔽顶部 24 行 HUD、对称底角摇杆/疾跑钮区与居中角色剪影），
    // 避免左侧非对称备忘录挖空造成 L/R 镜像结果不一致。
    for (int y = 24; y < kWorkH; ++y) {
        const std::uint8_t* br = small.row(y);
        const std::uint8_t* hr = hsv.row(y);
        const std::uint8_t* orow = has_ocean ? ocean_mask.row(y) : nullptr;
        const std::uint8_t* prow = has_pier ? pier_mask.row(y) : nullptr;
        const int dy = y - kAvatarCy;
        for (int x = 0; x < kWorkW; ++x) {
            if ((x < 96 || x >= kWorkW - 96) && y >= 130) continue;
            if (orow != nullptr && orow[x] != 0) continue;
            if (prow != nullptr && prow[x] != 0) continue;
            ++valid_non_water;
            const int b = br[x * 3 + 0];
            const int g = br[x * 3 + 1];
            const int r = br[x * 3 + 2];
            const int h = hr[x * 3 + 0];
            const int s = hr[x * 3 + 1];
            const int v = hr[x * 3 + 2];
            v_sum += v;
            if (h >= 72 && h <= 98 && s >= 78 && v >= 45 && v <= 150 && (g - r) >= 18 && (b - r) >= 18) {
                ++night_teal_cnt;
            }
            const int dx = x - kAvatarCx;
            if (dx * dx + dy * dy <= kAvatarR2) continue;
            if (is_night_star_flower_pixel(b, g, r, h, s, v)) {
                star_mask[static_cast<std::size_t>(y * kWorkW + x)] = 255;
                ++star_cnt;
            }
        }
    }
    if (valid_non_water < 60) {
        return false;
    }
    const double mean_v = static_cast<double>(v_sum) / static_cast<double>(valid_non_water);
    if (mean_v > 134.0) {
        return false;
    }
    const double night_teal_ratio = static_cast<double>(night_teal_cnt) / static_cast<double>(valid_non_water);
    if (night_teal_ratio < 0.22) {
        return false;
    }
    const double star_ratio = static_cast<double>(star_cnt) / static_cast<double>(valid_non_water);
    if (star_ratio >= 0.008) {
        return true;
    }
    if (star_cnt < 45) {
        return false;
    }
    std::vector<std::uint8_t> vis(static_cast<std::size_t>(kWorkW * kWorkH), 0);
    std::vector<int> q;
    q.reserve(256);
    for (int y = 24; y < kWorkH; ++y) {
        for (int x = 0; x < kWorkW; ++x) {
            const int start = y * kWorkW + x;
            if (star_mask[static_cast<std::size_t>(start)] == 0 || vis[static_cast<std::size_t>(start)] != 0) continue;
            q.clear();
            q.push_back(start);
            vis[static_cast<std::size_t>(start)] = 1;
            for (std::size_t qi = 0; qi < q.size(); ++qi) {
                const int cur = q[qi];
                const int cx = cur % kWorkW;
                const int cy = cur / kWorkW;
                for (int ddy = -1; ddy <= 1; ++ddy) {
                    const int ny = cy + ddy;
                    if (ny < 24 || ny >= kWorkH) continue;
                    for (int ddx = -1; ddx <= 1; ++ddx) {
                        const int nx = cx + ddx;
                        if (nx < 0 || nx >= kWorkW) continue;
                        const int ni = ny * kWorkW + nx;
                        if (vis[static_cast<std::size_t>(ni)] == 0 && star_mask[static_cast<std::size_t>(ni)] != 0) {
                            vis[static_cast<std::size_t>(ni)] = 1;
                            q.push_back(ni);
                        }
                    }
                }
            }
            if (static_cast<int>(q.size()) >= 45) {
                return true;
            }
        }
    }
    return false;
}

} // namespace petit::water_detail
