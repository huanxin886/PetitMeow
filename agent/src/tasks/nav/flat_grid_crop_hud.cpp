// 平面网格拼接视口与 HUD 子模块：负责安全视口裁剪、静态 HUD 掩膜、区域负荷开关检测、绿线信号提取及黑洞/黑边修补。
#include "flat_grid_stitch_internal.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <utility>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/nav/flat_grid_stitch.hpp"
#include "petit/nav/spherical_stitch.hpp"
#include "petit/types.hpp"

namespace petit::nav {

namespace {

Rect active_16_9_rect(const ImageView& frame_bgr) {
    const int fw = frame_bgr.width();
    const int fh = frame_bgr.height();
    if (fw <= 0 || fh <= 0) return {};
    const Insets ins = CoordMapper::detect_pillarbox_insets(frame_bgr);
    const int x0 = std::clamp(ins.left, 0, fw - 1);
    const int y0 = std::clamp(ins.top, 0, fh - 1);
    const int w = std::max(1, fw - x0 - std::max(0, ins.right));
    const int h = std::max(1, fh - y0 - std::max(0, ins.bottom));
    return {x0, y0, w, h};
}

Rect map_1280_in_active(const Rect& act, int rx, int ry, int rw, int rh, int fw, int fh) {
    if (act.empty()) return {};
    const double sx = static_cast<double>(act.w) / 1280.0;
    const double sy = static_cast<double>(act.h) / 720.0;
    const int x0 = act.x + static_cast<int>(std::lround(rx * sx));
    const int y0 = act.y + static_cast<int>(std::lround(ry * sy));
    const int w = std::max(1, static_cast<int>(std::lround(rw * sx)));
    const int h = std::max(1, static_cast<int>(std::lround(rh * sy)));
    return Rect{x0, y0, w, h}.clamped(fw, fh);
}

} // namespace

namespace flat_grid_detail {

// 提取绿色区域负荷网格线的高通增强响应（模糊前保留有符号色差，使海面上的半透明绿网格线同样产生清晰高通脊峰）。
std::vector<float> extract_green_grid_signal(const ImageView& bgr,
                                             std::vector<std::uint8_t>* out_raw_line_mask) {
    const int w = bgr.width();
    const int h = bgr.height();
    const int ch = bgr.channels();
    const std::size_t n = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    std::vector<float> raw_g(n, 0.0f);
    std::vector<std::uint8_t> valid_px(n, 0);

    for (int y = 0; y < h; ++y) {
        const std::uint8_t* row = bgr.row(y);
        const std::size_t roff = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        for (int x = 0; x < w; ++x) {
            const std::uint8_t* p = row + static_cast<std::size_t>(x) * static_cast<std::size_t>(ch);
            const int b = p[0];
            const int g = p[1];
            const int r = p[2];
            const int mx = std::max({b, g, r});
            if (mx <= 10) continue;
            valid_px[roff + static_cast<std::size_t>(x)] = 1;
            raw_g[roff + static_cast<std::size_t>(x)] =
                static_cast<float>(g) + 0.40f * static_cast<float>(r) - 1.40f * static_cast<float>(b);
        }
    }

    const std::vector<float> smooth = detail::gaussian_blur_f32_reflect(raw_g, w, h, 3.6);
    std::vector<float> sig(n, 0.0f);
    if (out_raw_line_mask != nullptr) {
        out_raw_line_mask->assign(n, 0);
    }

    for (int y = 0; y < h; ++y) {
        const std::uint8_t* row = bgr.row(y);
        const std::size_t roff = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        const std::size_t ym3 = static_cast<std::size_t>(std::max(0, y - 3)) * static_cast<std::size_t>(w);
        const std::size_t yp3 = static_cast<std::size_t>(std::min(h - 1, y + 3)) * static_cast<std::size_t>(w);
        for (int x = 0; x < w; ++x) {
            const std::size_t idx = roff + static_cast<std::size_t>(x);
            if (valid_px[idx] == 0) continue;
            const std::uint8_t* p = row + static_cast<std::size_t>(x) * static_cast<std::size_t>(ch);
            const int b = p[0];
            const int g = p[1];
            const int r = p[2];
            const float diff2d = raw_g[idx] - smooth[idx];
            // 叠加 1D 细脊线响应（跨 ±3px 正交邻域），大幅增强真机半透明 1.5~2px 区域负荷绿网格线在浅草/广场/海面上的信噪比。
            const float ridge_x =
                raw_g[idx] - 0.5f * (raw_g[roff + static_cast<std::size_t>(std::max(0, x - 3))] +
                                     raw_g[roff + static_cast<std::size_t>(std::min(w - 1, x + 3))]);
            const float ridge_y = raw_g[idx] - 0.5f * (raw_g[ym3 + static_cast<std::size_t>(x)] +
                                                       raw_g[yp3 + static_cast<std::size_t>(x)]);
            const float diff = std::max(diff2d, 0.85f * std::max(ridge_x, ridge_y));
            const bool is_blue_water = (b > r + 24 && b >= g - 4);
            if (!is_blue_water) {
                if (diff > 3.5f && g >= 88 && g >= b + 10 && g >= r - 32) {
                    sig[idx] = diff;
                    if (out_raw_line_mask != nullptr && diff > 11.5f) {
                        (*out_raw_line_mask)[idx] = 255;
                    }
                }
            } else {
                // 海面半透明绿线：仅贡献微弱周期投影而不计入树冠屏蔽掩膜。
                if (diff > 8.5f && g >= 78 && g >= r + 26) {
                    sig[idx] = 0.65f * diff;
                }
            }
        }
    }
    return sig;
}

// 构造真机 M 大地图裁剪框内的完整静态 HUD 掩膜（1=屏蔽静态 UI）：
// 1) 左下角「友邻/设施/房屋」页签胶囊与阴影：x <= 0.442, y >= 0.634
// 2) 右上角「梨子星」半透明星球名与关闭钮下沿：x >= 0.882, y <= 0.268
// 3) 顶栏/底栏残留 6px 图标唇边：y < 0.104 或 y > 0.782
std::vector<std::uint8_t> build_real_map_hud_mask_in_crop(const ImageView& frame_bgr, const Rect& crop) {
    if (frame_bgr.empty() || crop.empty()) return {};
    const Rect act = active_16_9_rect(frame_bgr);
    if (act.w < 640 || act.h < 360) return {};
    std::vector<std::uint8_t> mask(static_cast<std::size_t>(crop.w) * static_cast<std::size_t>(crop.h), 0);

    auto mark_global_rect = [&](int gx0, int gy0, int gx1, int gy1) {
        const int ix0 = std::max(crop.x, gx0) - crop.x;
        const int iy0 = std::max(crop.y, gy0) - crop.y;
        const int ix1 = std::min(crop.right(), gx1) - crop.x;
        const int iy1 = std::min(crop.bottom(), gy1) - crop.y;
        if (ix1 <= ix0 || iy1 <= iy0) return;
        for (int y = iy0; y < iy1; ++y) {
            std::uint8_t* mr = mask.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(crop.w);
            for (int x = ix0; x < ix1; ++x) mr[x] = 1;
        }
    };

    // 1. 左下角「友邻/设施/房屋」胶囊
    mark_global_rect(act.x,
                     act.y + static_cast<int>(std::lround(act.h * 0.634)),
                     act.x + static_cast<int>(std::lround(act.w * 0.442)),
                     act.bottom());
    // 2. 右上角「梨子星」标题及右上关闭按钮下唇
    mark_global_rect(act.x + static_cast<int>(std::lround(act.w * 0.882)),
                     act.y,
                     act.right(),
                     act.y + static_cast<int>(std::lround(act.h * 0.268)));
    // 3. 顶/底 6px UI 唇边
    mark_global_rect(act.x, act.y, act.right(), act.y + static_cast<int>(std::lround(act.h * 0.104)));
    mark_global_rect(act.x, act.y + static_cast<int>(std::lround(act.h * 0.782)), act.right(), act.bottom());
    return mask;
}

std::vector<std::uint8_t> erode_binary_box_u8(const std::vector<std::uint8_t>& src_nonzero,
                                              int w,
                                              int h,
                                              int radius) {
    const std::size_t n = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    if (w <= 0 || h <= 0 || src_nonzero.size() != n) return {};
    if (radius <= 0) {
        std::vector<std::uint8_t> out(n, 0);
        for (std::size_t i = 0; i < n; ++i) out[i] = (src_nonzero[i] != 0) ? 255 : 0;
        return out;
    }
    std::vector<std::uint8_t> tmp(n, 0);
    for (int y = 0; y < h; ++y) {
        const std::size_t roff = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        std::vector<int> pref(static_cast<std::size_t>(w + 1), 0);
        for (int x = 0; x < w; ++x) {
            pref[static_cast<std::size_t>(x + 1)] =
                pref[static_cast<std::size_t>(x)] + ((src_nonzero[roff + static_cast<std::size_t>(x)] == 0) ? 1 : 0);
        }
        for (int x = 0; x < w; ++x) {
            const int x0 = std::max(0, x - radius);
            const int x1 = std::min(w - 1, x + radius);
            if (pref[static_cast<std::size_t>(x1 + 1)] - pref[static_cast<std::size_t>(x0)] == 0) {
                tmp[roff + static_cast<std::size_t>(x)] = 1;
            }
        }
    }
    std::vector<std::uint8_t> out(n, 0);
    std::vector<int> col_pref(static_cast<std::size_t>(h + 1), 0);
    for (int x = 0; x < w; ++x) {
        col_pref[0] = 0;
        for (int y = 0; y < h; ++y) {
            col_pref[static_cast<std::size_t>(y + 1)] =
                col_pref[static_cast<std::size_t>(y)] +
                ((tmp[static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(x)] == 0)
                     ? 1
                     : 0);
        }
        for (int y = 0; y < h; ++y) {
            const int y0 = std::max(0, y - radius);
            const int y1 = std::min(h - 1, y + radius);
            if (col_pref[static_cast<std::size_t>(y1 + 1)] - col_pref[static_cast<std::size_t>(y0)] == 0) {
                out[static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(x)] = 255;
            }
        }
    }
    return out;
}

} // namespace flat_grid_detail

Rect FlatGridCropSpec::resolve_crop(const ImageView& frame_bgr) const {
    if (frame_bgr.empty()) return {};
    const Rect act = active_16_9_rect(frame_bgr);
    if (act.w < 64 || act.h < 48) {
        return {0, 0, frame_bgr.width(), frame_bgr.height()};
    }
    const int cx0 = act.x + static_cast<int>(std::lround(act.w * std::clamp(x0_ratio, 0.0, 0.45)));
    const int cy0 = act.y + static_cast<int>(std::lround(act.h * std::clamp(y0_ratio, 0.0, 0.45)));
    const int cx1 = act.x + static_cast<int>(std::lround(act.w * std::clamp(x1_ratio, 0.55, 1.0)));
    const int cy1 = act.y + static_cast<int>(std::lround(act.h * std::clamp(y1_ratio, 0.50, 1.0)));
    return Rect{cx0, cy0, std::max(16, cx1 - cx0), std::max(16, cy1 - cy0)}
        .clamped(frame_bgr.width(), frame_bgr.height());
}

Rect FlatGridCropSpec::resolve_bottom_left_hud_in_crop(const ImageView& frame_bgr,
                                                       const Rect& crop) const {
    if (frame_bgr.empty() || crop.empty()) return {};
    const Rect act = active_16_9_rect(frame_bgr);
    if (act.w < 640 || act.h < 360) return {};
    // 47 帧真机时域标准差实测：左下角「友邻/设施/房屋」固定胶囊页签及底阴影覆盖活跃 16:9 视口 x ∈ [0, 0.442], y ∈ [0.634, 1.0]。
    const int hx0 = act.x;
    const int hy0 = act.y + static_cast<int>(std::lround(act.h * 0.634));
    const int hx1 = act.x + static_cast<int>(std::lround(act.w * 0.442));
    const int hy1 = act.bottom();
    const int ix0 = std::max(crop.x, hx0) - crop.x;
    const int iy0 = std::max(crop.y, hy0) - crop.y;
    const int ix1 = std::min(crop.right(), hx1) - crop.x;
    const int iy1 = std::min(crop.bottom(), hy1) - crop.y;
    if (ix1 <= ix0 || iy1 <= iy0) return {};
    return {ix0, iy0, ix1 - ix0, iy1 - iy0};
}

RegionLoadSwitchState detect_region_load_switch(const ImageView& frame_bgr, Point* out_switch_center) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return RegionLoadSwitchState::NotFound;
    const int fw = frame_bgr.width();
    const int fh = frame_bgr.height();
    if (fw < 640 || fh < 360) return RegionLoadSwitchState::NotFound;

    const Rect act = active_16_9_rect(frame_bgr);
    // 1280x720 实测：「区域负荷显示」文字在 (950,32,124,30)，右侧胶囊拨动开关在 (1084,28,70,38)，中心 (1119,47)。
    const Rect label_roi = map_1280_in_active(act, 944, 26, 134, 42, fw, fh);
    const Rect pill_roi = map_1280_in_active(act, 1082, 26, 74, 42, fw, fh);
    if (label_roi.empty() || pill_roi.w < 16 || pill_roi.h < 10) {
        return RegionLoadSwitchState::NotFound;
    }
    if (out_switch_center != nullptr) {
        *out_switch_center = pill_roi.center();
    }

    // 校验文字区存在高亮度白/浅米色笔画 + 深色地图顶栏底，过滤无 UI 的合成测试画布。
    int label_bright = 0;
    int label_dark = 0;
    const int ch = frame_bgr.channels();
    for (int y = label_roi.y; y < label_roi.bottom(); ++y) {
        const std::uint8_t* row = frame_bgr.row(y);
        for (int x = label_roi.x; x < label_roi.right(); ++x) {
            const std::uint8_t* p = row + static_cast<std::size_t>(x) * static_cast<std::size_t>(ch);
            std::uint8_t h = 0, s = 0, v = 0;
            bgr_to_hsv_pixel(p[0], p[1], p[2], h, s, v);
            if (s <= 65 && v >= 165) ++label_bright;
            // 真机大地图顶栏为半透明深色遮罩，当底下恰好是浅青海水或亮黄沙滩时混合后 V≈80..128（合成纯白画布 V>=235 仍为 0）。
            if (v <= 130) ++label_dark;
        }
    }
    const int label_area = std::max(1, label_roi.area());
    if (label_bright < std::max(14, label_area / 28) || label_dark < label_area / 7) {
        return RegionLoadSwitchState::NotFound;
    }

    // 严格仅凭胶囊开关自身像素判定开关态（严禁掺入整图绿线启发式，防止关闭态因草地条纹误判已开启而漏点！）：
    // 关闭态：圆钮（高亮度低饱和白圆）在左半区，底轨为低饱和暗灰棕；
    // 开启态：底轨填充暖黄绿高亮 (active_warm_green)，且白色圆钮移至右半区。
    const int mid_x = pill_roi.x + pill_roi.w / 2;
    int active_warm_green = 0;
    int left_knob_px = 0;
    int right_knob_px = 0;
    const int iy0 = pill_roi.y + pill_roi.h / 5;
    const int iy1 = pill_roi.bottom() - pill_roi.h / 5;
    for (int y = iy0; y < iy1; ++y) {
        const std::uint8_t* row = frame_bgr.row(y);
        for (int x = pill_roi.x + 3; x < pill_roi.right() - 3; ++x) {
            const std::uint8_t* p = row + static_cast<std::size_t>(x) * static_cast<std::size_t>(ch);
            std::uint8_t h = 0, s = 0, v = 0;
            bgr_to_hsv_pixel(p[0], p[1], p[2], h, s, v);
            if (h >= 16 && h <= 85 && s >= 72 && v >= 132) {
                ++active_warm_green;
            }
            if (v >= 165 && s <= 72) {
                if (x < mid_x) ++left_knob_px;
                else ++right_knob_px;
            }
        }
    }
    const int inner_area = std::max(1, (pill_roi.w - 6) * std::max(1, iy1 - iy0));
    const double green_ratio = static_cast<double>(active_warm_green) / static_cast<double>(inner_area);
    if (green_ratio >= 0.14 ||
        (green_ratio >= 0.06 && right_knob_px >= std::max(10, inner_area / 9) &&
         right_knob_px > left_knob_px * 3 / 2)) {
        return RegionLoadSwitchState::On;
    }
    return RegionLoadSwitchState::Off;
}

Image repair_pano_black_holes(const ImageView& pano_bgr, int max_passes) {
    if (pano_bgr.empty() || pano_bgr.channels() < 3) return {};
    Image out = (pano_bgr.channels() == 3) ? Image::from_view(pano_bgr) : to_bgr24(pano_bgr);
    const int w = out.width();
    const int h = out.height();
    const std::size_t n = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);

    auto is_black_at = [&](int x, int y) -> bool {
        const std::uint8_t* p = out.row(y) + static_cast<std::size_t>(x) * 3u;
        return std::max({p[0], p[1], p[2]}) <= 4u;
    };

    // 4-连通标记从画布外边界可达的外部黑背景，仅修补被有效像素包围的内部黑缝/黑洞。
    std::vector<std::uint8_t> ext_black(n, 0);
    std::vector<int> q;
    q.reserve(static_cast<std::size_t>(2 * (w + h)));
    auto seed_if_black = [&](int x, int y) {
        const std::size_t idx = static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(x);
        if (ext_black[idx] == 0 && is_black_at(x, y)) {
            ext_black[idx] = 1;
            q.push_back(static_cast<int>(idx));
        }
    };
    for (int x = 0; x < w; ++x) {
        seed_if_black(x, 0);
        seed_if_black(x, h - 1);
    }
    for (int y = 0; y < h; ++y) {
        seed_if_black(0, y);
        seed_if_black(w - 1, y);
    }
    static constexpr int kDx4[4] = {-1, 1, 0, 0};
    static constexpr int kDy4[4] = {0, 0, -1, 1};
    for (std::size_t head = 0; head < q.size(); ++head) {
        const int cur = q[head];
        const int cx = cur % w;
        const int cy = cur / w;
        for (int d = 0; d < 4; ++d) {
            const int nx = cx + kDx4[d];
            const int ny = cy + kDy4[d];
            if (nx < 0 || ny < 0 || nx >= w || ny >= h) continue;
            const std::size_t nidx = static_cast<std::size_t>(ny) * static_cast<std::size_t>(w) +
                                     static_cast<std::size_t>(nx);
            if (ext_black[nidx] == 0 && is_black_at(nx, ny)) {
                ext_black[nidx] = 1;
                q.push_back(static_cast<int>(nidx));
            }
        }
    }

    // 内部黑洞采用 BFS 波前从洞口有效像素逐层向内均值填充（O(洞像素)），
    // 确保大尺寸角色/遮挡空洞也能就近用地面/浅海色补全，避免残余黑洞落入外海填充被刷成深海蓝。
    const int eff_passes = (max_passes > 0) ? max_passes : 6;
    std::vector<std::uint8_t> hole_mask(n, 0);
    std::vector<int> q_cur;
    for (int y = 1; y + 1 < h; ++y) {
        const std::size_t roff = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        for (int x = 1; x + 1 < w; ++x) {
            const std::size_t idx = roff + static_cast<std::size_t>(x);
            if (ext_black[idx] == 0 && is_black_at(x, y)) {
                hole_mask[idx] = 1;
            }
        }
    }
    for (int y = 1; y + 1 < h; ++y) {
        const std::size_t roff = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        for (int x = 1; x + 1 < w; ++x) {
            const std::size_t idx = roff + static_cast<std::size_t>(x);
            if (hole_mask[idx] == 0) continue;
            bool touch_valid = false;
            for (int dy = -1; dy <= 1 && !touch_valid; ++dy) {
                for (int dx = -1; dx <= 1; ++dx) {
                    if (dx == 0 && dy == 0) continue;
                    if (!is_black_at(x + dx, y + dy)) {
                        touch_valid = true;
                        break;
                    }
                }
            }
            if (touch_valid) {
                hole_mask[idx] = 2;
                q_cur.push_back(static_cast<int>(idx));
            }
        }
    }
    // 对调用方显式请求小步数（如单测验证局部补洞）时仍按波前扩展，最多覆盖整张图内部黑洞。
    const int wave_limit = (eff_passes <= 6) ? std::max(w, h) : eff_passes;
    std::vector<int> q_next;
    for (int wave = 0; wave < wave_limit && !q_cur.empty(); ++wave) {
        q_next.clear();
        std::vector<std::pair<int, std::array<std::uint8_t, 3>>> updates;
        updates.reserve(q_cur.size());
        for (const int cur : q_cur) {
            const int x = cur % w;
            const int y = cur / w;
            int sb = 0, sg = 0, sr = 0, cnt = 0;
            for (int dy = -1; dy <= 1; ++dy) {
                const int ny = y + dy;
                if (ny < 0 || ny >= h) continue;
                for (int dx = -1; dx <= 1; ++dx) {
                    if (dx == 0 && dy == 0) continue;
                    const int nx = x + dx;
                    if (nx < 0 || nx >= w) continue;
                    if (!is_black_at(nx, ny)) {
                        const std::uint8_t* np = out.row(ny) + static_cast<std::size_t>(nx) * 3u;
                        sb += np[0];
                        sg += np[1];
                        sr += np[2];
                        ++cnt;
                    }
                }
            }
            if (cnt >= 1) {
                updates.push_back({cur,
                                   {static_cast<std::uint8_t>(sb / cnt),
                                    static_cast<std::uint8_t>(sg / cnt),
                                    static_cast<std::uint8_t>(sr / cnt)}});
            }
        }
        for (const auto& [cur, bgr] : updates) {
            const int x = cur % w;
            const int y = cur / w;
            out.set_bgr(x, y, bgr[0], bgr[1], bgr[2]);
            hole_mask[static_cast<std::size_t>(cur)] = 0;
        }
        for (const auto& [cur, _] : updates) {
            const int x = cur % w;
            const int y = cur / w;
            for (int d = 0; d < 4; ++d) {
                const int nx = x + kDx4[d];
                const int ny = y + kDy4[d];
                if (nx <= 0 || ny <= 0 || nx + 1 >= w || ny + 1 >= h) continue;
                const std::size_t nidx = static_cast<std::size_t>(ny) * static_cast<std::size_t>(w) +
                                         static_cast<std::size_t>(nx);
                if (hole_mask[nidx] == 1) {
                    hole_mask[nidx] = 2;
                    q_next.push_back(static_cast<int>(nidx));
                }
            }
        }
        q_cur.swap(q_next);
    }
    return out;
}

Image fill_pano_exterior_black_margins(const ImageView& pano_bgr) {
    if (pano_bgr.empty() || pano_bgr.channels() < 3) return {};
    Image out = (pano_bgr.channels() == 3) ? Image::from_view(pano_bgr) : to_bgr24(pano_bgr);
    const int w = out.width();
    const int h = out.height();
    const std::size_t n = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);

    auto is_ocean_bgr = [](std::uint8_t b, std::uint8_t g, std::uint8_t r) -> bool {
        // 深海/浅海呈青蓝或深蓝色（B 明显高于 R 且不偏黄沙/绿草）。
        return static_cast<int>(b) > static_cast<int>(r) + 14 &&
               static_cast<int>(b) >= static_cast<int>(g) - 10;
    };

    std::vector<int> dist(n, -1);
    std::vector<std::uint8_t> ocean_seed(n, 0);
    std::size_t valid_count = 0;
    std::size_t black_count = 0;
    for (int y = 0; y < h; ++y) {
        const std::size_t roff = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        const std::uint8_t* row = out.row(y);
        for (int x = 0; x < w; ++x) {
            const std::uint8_t* p = row + static_cast<std::size_t>(x) * 3u;
            if (std::max({p[0], p[1], p[2]}) > 4u) {
                dist[roff + static_cast<std::size_t>(x)] = 0;
                if (is_ocean_bgr(p[0], p[1], p[2])) {
                    ocean_seed[roff + static_cast<std::size_t>(x)] = 1;
                }
                ++valid_count;
            } else {
                ++black_count;
            }
        }
    }
    if (valid_count == 0 || black_count == 0) return out;

    static constexpr int kDx4[4] = {-1, 1, 0, 0};
    static constexpr int kDy4[4] = {0, 0, -1, 1};

    // 严格仅标记与画布外边界 4-连通的外部黑边，绝不将岛内未填补空洞刷成深海蓝！
    std::vector<std::uint8_t> ext_black(n, 0);
    std::vector<int> ext_q;
    ext_q.reserve(static_cast<std::size_t>(2 * (w + h)));
    auto seed_ext = [&](int x, int y) {
        const std::size_t idx = static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(x);
        if (dist[idx] == -1 && ext_black[idx] == 0) {
            ext_black[idx] = 1;
            ext_q.push_back(static_cast<int>(idx));
        }
    };
    for (int x = 0; x < w; ++x) {
        seed_ext(x, 0);
        seed_ext(x, h - 1);
    }
    for (int y = 0; y < h; ++y) {
        seed_ext(0, y);
        seed_ext(w - 1, y);
    }
    for (std::size_t head = 0; head < ext_q.size(); ++head) {
        const int cur = ext_q[head];
        const int cx = cur % w;
        const int cy = cur / w;
        for (int d = 0; d < 4; ++d) {
            const int nx = cx + kDx4[d];
            const int ny = cy + kDy4[d];
            if (nx < 0 || ny < 0 || nx >= w || ny >= h) continue;
            const std::size_t nidx = static_cast<std::size_t>(ny) * static_cast<std::size_t>(w) +
                                     static_cast<std::size_t>(nx);
            if (dist[nidx] == -1 && ext_black[nidx] == 0) {
                ext_black[nidx] = 1;
                ext_q.push_back(static_cast<int>(nidx));
            }
        }
    }
    for (std::size_t i = 0; i < n; ++i) {
        if (dist[i] == -1 && ext_black[i] == 0) {
            // 内部残余黑洞不参与外海填色，保持 dist=0 以阻断深海色向岛内扩散。
            dist[i] = 0;
        }
    }
    if (ext_q.empty()) return out;

    // 采样紧邻外围黑边的有效像素中位深海色（优先取海洋像素，严禁将海滩黄沙/草地外推到外海黑边）。
    std::vector<int> oc_b, oc_g, oc_r;
    std::vector<int> all_b, all_g, all_r;
    oc_b.reserve(static_cast<std::size_t>(2 * (w + h)));
    oc_g.reserve(static_cast<std::size_t>(2 * (w + h)));
    oc_r.reserve(static_cast<std::size_t>(2 * (w + h)));
    all_b.reserve(static_cast<std::size_t>(2 * (w + h)));
    all_g.reserve(static_cast<std::size_t>(2 * (w + h)));
    all_r.reserve(static_cast<std::size_t>(2 * (w + h)));

    std::vector<int> frontier;
    frontier.reserve(std::min<std::size_t>(black_count, static_cast<std::size_t>(4 * (w + h))));
    for (int y = 0; y < h; ++y) {
        const std::size_t roff = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        for (int x = 0; x < w; ++x) {
            const std::size_t idx = roff + static_cast<std::size_t>(x);
            if (dist[idx] == 0) {
                bool on_border = (x == 0 || y == 0 || x + 1 == w || y + 1 == h);
                if (!on_border) {
                    for (int d = 0; d < 4; ++d) {
                        const int nx = x + kDx4[d];
                        const int ny = y + kDy4[d];
                        if (dist[static_cast<std::size_t>(ny) * static_cast<std::size_t>(w) +
                                 static_cast<std::size_t>(nx)] == -1) {
                            on_border = true;
                            break;
                        }
                    }
                }
                if (on_border) {
                    const std::uint8_t* p = out.row(y) + static_cast<std::size_t>(x) * 3u;
                    all_b.push_back(p[0]);
                    all_g.push_back(p[1]);
                    all_r.push_back(p[2]);
                    if (ocean_seed[idx] != 0) {
                        oc_b.push_back(p[0]);
                        oc_g.push_back(p[1]);
                        oc_r.push_back(p[2]);
                    }
                }
                continue;
            }
            bool adj_valid = false;
            for (int d = 0; d < 4; ++d) {
                const int nx = x + kDx4[d];
                const int ny = y + kDy4[d];
                if (nx >= 0 && ny >= 0 && nx < w && ny < h &&
                    dist[static_cast<std::size_t>(ny) * static_cast<std::size_t>(w) +
                         static_cast<std::size_t>(nx)] == 0) {
                    adj_valid = true;
                    break;
                }
            }
            if (adj_valid) {
                dist[idx] = 1;
                frontier.push_back(static_cast<int>(idx));
            }
        }
    }

    auto median_u8 = [](std::vector<int>& v, std::uint8_t fb) -> std::uint8_t {
        if (v.empty()) return fb;
        const std::size_t mid = v.size() / 2u;
        std::nth_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(mid), v.end());
        return static_cast<std::uint8_t>(std::clamp(v[mid], 0, 255));
    };
    const bool has_ocean = oc_b.size() >= 16u;
    const std::uint8_t fill_b = has_ocean ? median_u8(oc_b, 85) : median_u8(all_b, 85);
    const std::uint8_t fill_g = has_ocean ? median_u8(oc_g, 55) : median_u8(all_g, 55);
    const std::uint8_t fill_r = has_ocean ? median_u8(oc_r, 15) : median_u8(all_r, 15);

    // 仅从有效海洋像素平滑过渡到统一深海基准色（28px 平滑衰落），彻底杜绝沙滩外推与 45° 对角拼缝。
    constexpr double kFadeDist = 28.0;
    std::vector<int> next_frontier;
    int level = 1;
    while (!frontier.empty()) {
        next_frontier.clear();
        const double t = std::clamp(static_cast<double>(level) / kFadeDist, 0.0, 1.0);
        const double fade = t * t * (3.0 - 2.0 * t); // smoothstep -> 1.0 (纯深海基准色)
        for (const int cur : frontier) {
            const int x = cur % w;
            const int y = cur / w;
            if (fade >= 0.999) {
                out.set_bgr(x, y, fill_b, fill_g, fill_r);
            } else {
                int sb = 0, sg = 0, sr = 0, cnt = 0;
                for (int dy = -1; dy <= 1; ++dy) {
                    const int ny = y + dy;
                    if (ny < 0 || ny >= h) continue;
                    const std::size_t nroff = static_cast<std::size_t>(ny) * static_cast<std::size_t>(w);
                    const std::uint8_t* nrow = out.row(ny);
                    for (int dx = -1; dx <= 1; ++dx) {
                        if (dx == 0 && dy == 0) continue;
                        const int nx = x + dx;
                        if (nx < 0 || nx >= w) continue;
                        const std::size_t nidx = nroff + static_cast<std::size_t>(nx);
                        const int nd = dist[nidx];
                        if (nd >= 0 && nd < level) {
                            if (has_ocean && nd == 0 && ocean_seed[nidx] == 0) {
                                sb += fill_b;
                                sg += fill_g;
                                sr += fill_r;
                            } else {
                                const std::uint8_t* np = nrow + static_cast<std::size_t>(nx) * 3u;
                                sb += np[0];
                                sg += np[1];
                                sr += np[2];
                            }
                            ++cnt;
                        }
                    }
                }
                if (cnt > 0) {
                    const double lb = static_cast<double>(sb) / static_cast<double>(cnt);
                    const double lg = static_cast<double>(sg) / static_cast<double>(cnt);
                    const double lr = static_cast<double>(sr) / static_cast<double>(cnt);
                    const double ob = (1.0 - fade) * lb + fade * static_cast<double>(fill_b);
                    const double og = (1.0 - fade) * lg + fade * static_cast<double>(fill_g);
                    const double or_ = (1.0 - fade) * lr + fade * static_cast<double>(fill_r);
                    out.set_bgr(x, y,
                                static_cast<std::uint8_t>(std::clamp(std::lround(ob), 0L, 255L)),
                                static_cast<std::uint8_t>(std::clamp(std::lround(og), 0L, 255L)),
                                static_cast<std::uint8_t>(std::clamp(std::lround(or_), 0L, 255L)));
                } else {
                    out.set_bgr(x, y, fill_b, fill_g, fill_r);
                }
            }
            for (int d = 0; d < 4; ++d) {
                const int nx = x + kDx4[d];
                const int ny = y + kDy4[d];
                if (nx < 0 || ny < 0 || nx >= w || ny >= h) continue;
                const std::size_t nidx = static_cast<std::size_t>(ny) * static_cast<std::size_t>(w) +
                                         static_cast<std::size_t>(nx);
                if (dist[nidx] == -1) {
                    dist[nidx] = level + 1;
                    next_frontier.push_back(static_cast<int>(nidx));
                }
            }
        }
        frontier.swap(next_frontier);
        ++level;
    }
    return out;
}

} // namespace petit::nav
