#include "petit/nav/pose_estimator.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "petit/nav/map_player_locator.hpp"
#include "player_locator_detail.hpp"

namespace petit::nav {

namespace {

using namespace pl_detail;

// 在浮动名字框正下方精确分离：
// 1) 角色棕/橙棕 3D 体素「小方块」作为真实站立坐标 foot_px（彻底消除不同缩放档位下橙三角偏心误差）；
// 2) 围绕小方块 360° 环绕的亮橙朝向三角（或微型橙点）结合「小方块 -> 箭头」向量解算真实朝向角 yaw_deg。
PlayerArrowHit search_below_name_label(const HsvLabCache& c,
                                       const Rect& box,
                                       double scale,
                                       double arrow_foot_offset_px,
                                       bool* out_has_char_blob) {
    const double ncx = box.x + box.w * 0.5;
    const double ncy = box.y + box.h * 0.5;
    const double ref_h = std::max(14.0 * scale, static_cast<double>(box.h));
    const double exp_oy = ncy + 1.74 * ref_h;

    PlayerArrowHit fb{};
    fb.tier = PlayerLocateTier::NameOnly;
    fb.yaw_known = false;
    fb.foot_px = {std::clamp(ncx, 0.0, static_cast<double>(c.w - 1)),
                  std::clamp(exp_oy, 0.0, static_cast<double>(c.h - 1))};
    fb.centroid_px = fb.foot_px;
    fb.bbox_px = box;
    fb.confidence = 0.40;
    if (out_has_char_blob) *out_has_char_blob = false;

    // 1. 在名字正下方居中列检索角色棕/橙棕「小方块」（显式排除高饱和高明度亮橙方向三角像素，防止三角与小方块粘连）。
    const double cube_half_w = std::max({18.0 * scale, ref_h * 0.90, box.w * 0.35});
    const Rect cube_roi = Rect{
        static_cast<int>(std::floor(ncx - cube_half_w)),
        std::max(0, box.bottom() + 1),
        static_cast<int>(std::ceil(2.0 * cube_half_w)),
        static_cast<int>(std::ceil(std::max(54.0 * scale, ref_h * 3.10))),
    }.clamped(c.w, c.h);
    if (cube_roi.w < 6 || cube_roi.h < 6) return fb;

    const Rect bg_r = Rect{cube_roi.x - 16, cube_roi.y - 4, cube_roi.w + 32, cube_roi.h + 16}.clamped(c.w, c.h);
    std::vector<std::uint8_t> bg_l, bg_a, bg_b;
    bg_l.reserve(static_cast<std::size_t>(bg_r.w * bg_r.h));
    bg_a.reserve(bg_l.capacity());
    bg_b.reserve(bg_l.capacity());
    for (int y = bg_r.y; y < bg_r.bottom(); ++y) {
        for (int x = bg_r.x; x < bg_r.right(); ++x) {
            if (x >= cube_roi.x && x < cube_roi.right() && y >= cube_roi.y && y < cube_roi.bottom()) continue;
            const std::size_t idx = c.at(x, y);
            bg_l.push_back(c.l_u8[idx]);
            bg_a.push_back(c.a_u8[idx]);
            bg_b.push_back(c.b_u8[idx]);
        }
    }
    if (bg_l.empty()) {
        for (int y = cube_roi.y; y < cube_roi.bottom(); ++y) {
            for (int x = cube_roi.x; x < cube_roi.right(); ++x) {
                const std::size_t idx = c.at(x, y);
                bg_l.push_back(c.l_u8[idx]);
                bg_a.push_back(c.a_u8[idx]);
                bg_b.push_back(c.b_u8[idx]);
            }
        }
    }
    const double med_bl = median_u8(bg_l);
    const double med_ba = median_u8(bg_a);
    const double med_bb = median_u8(bg_b);

    Image cube_mask(cube_roi.w, cube_roi.h, PixelFormat::Gray8, 0);
    for (int y = 0; y < cube_roi.h; ++y) {
        std::uint8_t* cr = cube_mask.row(y);
        for (int x = 0; x < cube_roi.w; ++x) {
            const std::size_t idx = c.at(cube_roi.x + x, cube_roi.y + y);
            const std::uint8_t hh = c.h_u8[idx];
            const std::uint8_t ss = c.s_u8[idx];
            const std::uint8_t vv = c.v_u8[idx];
            const std::uint8_t aa = c.a_u8[idx];
            const std::uint8_t bb = c.b_u8[idx];
            // 剥离亮橙方向箭头（H∈[5,22], S>=135, V>=196, LAB a>=142, b>=164），确保面朝北时夹在名字与小方块之间的橙三角不与小方块合并。
            const bool is_bright_arrow_orange =
                (hh >= 5 && hh <= 22 && ss >= 135 && vv >= 196 && aa >= 142 && bb >= 164);
            if (is_bright_arrow_orange) continue;

            // M 图角色「小方块」实测色域：暖棕/橙棕色 3D 方块顶面与正面 (H∈[7,34], S∈[42,200], V∈[72,226]) 或相对地面显著色差立体块。
            const bool is_tan_brown_cube =
                (hh >= 7 && hh <= 34 && ss >= 42 && ss <= 205 && vv >= 72 && vv <= 228 &&
                 aa >= 129 && bb >= 135);
            const double dl = static_cast<double>(c.l_u8[idx]) - med_bl;
            const double da = static_cast<double>(aa) - med_ba;
            const double db = static_cast<double>(bb) - med_bb;
            const double de = std::sqrt(dl * dl + da * da + db * db);
            if (is_tan_brown_cube || (de >= 22.0 && vv >= 52 && vv <= 228)) {
                cr[x] = 255;
            }
        }
    }

    std::optional<Vec2d> char_xy;
    double char_foot_y = 0.0;
    Rect char_bbox{};
    const int cube_area_min = std::max(16, static_cast<int>(std::lround(20.0 * scale * scale)));
    const int cube_area_max = std::min(static_cast<int>(0.72 * static_cast<double>(cube_roi.w * cube_roi.h)),
                                       std::max(900, static_cast<int>(std::lround(960.0 * scale * scale))));
    double best_cube_score = -1.0;
    for (const auto& st : connected_components(cube_mask.view())) {
        if (st.area < cube_area_min || st.area > cube_area_max) continue;
        if (st.w < 4 || st.h < 4) continue;
        const double aspect = static_cast<double>(st.w) / static_cast<double>(st.h);
        if (aspect < 0.40 || aspect > 2.40) continue;
        const double fill = static_cast<double>(st.area) / static_cast<double>(st.w * st.h);
        if (fill < 0.40) continue;

        const double gx = cube_roi.x + st.x + st.w * 0.5;
        const double gy = cube_roi.y + st.y + st.h * 0.5;
        if (std::abs(gx - ncx) > std::max(16.0 * scale, 1.15 * ref_h)) continue;

        // 统计小方块内部暖棕像素占比，使真角色棕橙小方块显著优于地面阴影碎斑。
        int warm_px = 0;
        for (int yy = st.y; yy < st.y + st.h; ++yy) {
            const std::uint8_t* mr = cube_mask.row(yy);
            for (int xx = st.x; xx < st.x + st.w; ++xx) {
                if (mr[xx] == 0) continue;
                const std::size_t gidx = c.at(cube_roi.x + xx, cube_roi.y + yy);
                if (c.h_u8[gidx] >= 7 && c.h_u8[gidx] <= 34 && c.s_u8[gidx] >= 42 &&
                    c.a_u8[gidx] >= 129 && c.b_u8[gidx] >= 135) {
                    ++warm_px;
                }
            }
        }
        const double warm_ratio = static_cast<double>(warm_px) / static_cast<double>(std::max(1, st.area));
        const double squareness = 1.0 / (1.0 + std::abs(std::log(aspect)));
        const double center_pen = 1.0 + std::abs(gx - ncx) / std::max(8.0, 0.5 * ref_h) +
                                  0.35 * std::abs(gy - (box.bottom() + 1.35 * ref_h)) / std::max(10.0, ref_h);
        const double cube_sc = fill * squareness * (0.45 + 0.95 * warm_ratio) / center_pen;
        if (cube_sc > best_cube_score) {
            best_cube_score = cube_sc;
            char_xy = {gx, gy};
            char_foot_y = cube_roi.y + st.y + 0.65 * st.h;
            char_bbox = {cube_roi.x + st.x, cube_roi.y + st.y, st.w, st.h};
        }
    }
    if (out_has_char_blob) *out_has_char_blob = char_xy.has_value();

    // 2. 在 360° 宽窗口内检索亮橙方向三角（最大放大 '+' 下橙三角面积可达 ~700..1500px，上限放宽至 2500*s^2）。
    const double rx_half = std::max({54.0 * scale, ref_h * 3.10, box.w * 0.95});
    const int sy0 = std::max(0, box.y - static_cast<int>(std::lround(10.0 * scale)));
    const int sy1 = std::min(c.h, box.bottom() + static_cast<int>(std::ceil(std::max(78.0 * scale, ref_h * 4.10))));
    const Rect sroi = Rect{
        static_cast<int>(std::floor(ncx - rx_half)),
        sy0,
        static_cast<int>(std::ceil(2.0 * rx_half)),
        std::max(8, sy1 - sy0),
    }.clamped(c.w, c.h);

    Image om(sroi.w, sroi.h, PixelFormat::Gray8, 0);
    Image om_bevel(sroi.w, sroi.h, PixelFormat::Gray8, 0);
    for (int y = 0; y < sroi.h; ++y) {
        std::uint8_t* orow = om.row(y);
        std::uint8_t* brow = om_bevel.row(y);
        for (int x = 0; x < sroi.w; ++x) {
            const std::size_t idx = c.at(sroi.x + x, sroi.y + y);
            // 已有棕小方块锚点时收紧饱和度/明度避免把棕小方块本体并入橙三角掩膜。
            const bool is_orange = char_xy.has_value()
                                       ? (c.h_u8[idx] >= 5 && c.h_u8[idx] <= 23 && c.s_u8[idx] >= 115 &&
                                          c.v_u8[idx] >= 182 && c.a_u8[idx] >= 138 && c.b_u8[idx] >= 158)
                                       : (c.h_u8[idx] >= 4 && c.h_u8[idx] <= 24 && c.s_u8[idx] >= 85 &&
                                          c.v_u8[idx] >= 150 && c.a_u8[idx] >= 134 && c.b_u8[idx] >= 145);
            if (is_orange) {
                orow[x] = 255;
                brow[x] = 255;
            } else if (c.h_u8[idx] >= 6 && c.h_u8[idx] <= 24 && c.s_u8[idx] >= 150 &&
                       c.v_u8[idx] >= 165 && c.a_u8[idx] >= 132 && c.b_u8[idx] >= 172) {
                // 仅作核心橙三角邻域补全用的金黄斜边像素，避免吞入棕小方块本体。
                brow[x] = 255;
            }
        }
    }
    const int a_lo = std::max(5, static_cast<int>(std::lround(6.0 * scale * scale)));
    const int a_hi = std::max(2400, static_cast<int>(std::lround(2500.0 * scale * scale)));
    const int big_thr = std::max(28, static_cast<int>(std::lround(32.0 * scale * scale)));

    std::vector<std::uint8_t> vis(static_cast<std::size_t>(sroi.w * sroi.h), 0);
    std::vector<Point> pts;
    double best_sc = -1.0;
    PlayerArrowHit best_o{};

    const Vec2d anchor_xy = char_xy.value_or(Vec2d{ncx, exp_oy});
    for (int y = 0; y < sroi.h; ++y) {
        for (int x = 0; x < sroi.w; ++x) {
            const auto sidx = static_cast<std::size_t>(y * sroi.w + x);
            if (om.row(y)[x] == 0 || vis[sidx] != 0) continue;
            vis[sidx] = 1;
            pts.clear();
            pts.push_back({x, y});
            double sx = 0.0, sy = 0.0;
            int min_x = x, max_x = x, min_y = y, max_y = y;
            std::vector<std::uint8_t> av, vv;
            for (std::size_t head = 0; head < pts.size(); ++head) {
                const Point p = pts[head];
                sx += p.x;
                sy += p.y;
                min_x = std::min(min_x, p.x);
                max_x = std::max(max_x, p.x);
                min_y = std::min(min_y, p.y);
                max_y = std::max(max_y, p.y);
                const std::size_t gidx = c.at(sroi.x + p.x, sroi.y + p.y);
                av.push_back(c.a_u8[gidx]);
                vv.push_back(c.v_u8[gidx]);
                for (int d = 0; d < 8; ++d) {
                    const int nx = p.x + kDx8[d];
                    const int ny = p.y + kDy8[d];
                    if (nx < 0 || ny < 0 || nx >= sroi.w || ny >= sroi.h) continue;
                    const auto nidx = static_cast<std::size_t>(ny * sroi.w + nx);
                    if (vis[nidx] == 0 && om.row(ny)[nx] != 0) {
                        vis[nidx] = 1;
                        pts.push_back({nx, ny});
                    }
                }
            }
            const int ka = static_cast<int>(pts.size());
            if (ka < a_lo || ka > a_hi) continue;
            const double ox = sroi.x + sx / static_cast<double>(ka);
            const double oy = sroi.y + sy / static_cast<double>(ka);
            const double dist_anchor = std::hypot(ox - anchor_xy.x, oy - anchor_xy.y);
            if (char_xy.has_value() && dist_anchor > std::max(44.0 * scale, 2.8 * ref_h)) continue;

            const double ma = median_u8(av);
            const double mv = median_u8(vv);
            const double sc = (ma - 128.0) * (mv / 255.0) * (1.0 + std::min(2.2, ka / 18.0)) /
                              (1.0 + dist_anchor / std::max(12.0, ref_h));
            if (sc <= best_sc) continue;
            best_sc = sc;

            PlayerArrowHit cand{};
            cand.centroid_px = {ox, oy};
            cand.apex_px = {ox, oy};
            cand.area_px = ka;
            cand.bbox_px = {sroi.x + min_x, sroi.y + min_y, max_x - min_x + 1, max_y - min_y + 1};
            cand.confidence = std::clamp(sc / 38.0, 0.42, 0.97);

            std::optional<double> vec_yaw;
            if (char_xy.has_value()) {
                const double dxc = ox - char_xy->x;
                const double dyc = oy - char_xy->y;
                if (std::hypot(dxc, dyc) >= 3.0 * scale) {
                    vec_yaw = normalize_angle_deg(std::atan2(dxc, -dyc) * kRadToDeg);
                }
            }

            if (ka >= big_thr) {
                // 从已检出核心橙三角种子向相邻金黄斜边有界补全，修复斜边缺失导致的航向偏斜。
                std::vector<Point> shape_pts = pts;
                double shape_sx = sx, shape_sy = sy;
                int smin_x = min_x, smax_x = max_x, smin_y = min_y, smax_y = max_y;
                const int gx0 = std::max(0, min_x - 4);
                const int gx1 = std::min(sroi.w - 1, max_x + 4);
                const int gy0 = std::max(0, min_y - 4);
                const int gy1 = std::min(sroi.h - 1, max_y + 4);
                const int grow_w = gx1 - gx0 + 1;
                const int grow_h = gy1 - gy0 + 1;
                std::vector<std::uint8_t> gvis(static_cast<std::size_t>(grow_w * grow_h), 0);
                for (const Point& sp : pts) {
                    gvis[static_cast<std::size_t>((sp.y - gy0) * grow_w + (sp.x - gx0))] = 1;
                }
                const std::size_t max_shape = static_cast<std::size_t>(ka) * 2u;
                for (std::size_t head = 0; head < shape_pts.size() && shape_pts.size() < max_shape; ++head) {
                    const Point p = shape_pts[head];
                    for (int d = 0; d < 8; ++d) {
                        const int nx = p.x + kDx8[d];
                        const int ny = p.y + kDy8[d];
                        if (nx < gx0 || nx > gx1 || ny < gy0 || ny > gy1) continue;
                        const std::size_t lidx = static_cast<std::size_t>((ny - gy0) * grow_w + (nx - gx0));
                        if (gvis[lidx] != 0 || om_bevel.row(ny)[nx] == 0) continue;
                        gvis[lidx] = 1;
                        shape_pts.push_back({nx, ny});
                        shape_sx += nx;
                        shape_sy += ny;
                        smin_x = std::min(smin_x, nx);
                        smax_x = std::max(smax_x, nx);
                        smin_y = std::min(smin_y, ny);
                        smax_y = std::max(smax_y, ny);
                        if (shape_pts.size() >= max_shape) break;
                    }
                }
                std::vector<Point> gpts;
                gpts.reserve(shape_pts.size());
                for (const Point& p : shape_pts) gpts.push_back({sroi.x + p.x, sroi.y + p.y});
                const double g_ox = sroi.x + shape_sx / static_cast<double>(shape_pts.size());
                const double g_oy = sroi.y + shape_sy / static_cast<double>(shape_pts.size());
                TriangleYawResult tri = extract_yaw_from_points(gpts, g_ox, g_oy);
                double use_ox = g_ox, use_oy = g_oy;
                if (!tri.valid || (static_cast<double>(shape_pts.size()) / std::max(1.0, tri.hull_area)) < 0.72) {
                    gpts.clear();
                    gpts.reserve(pts.size());
                    for (const Point& p : pts) gpts.push_back({sroi.x + p.x, sroi.y + p.y});
                    tri = extract_yaw_from_points(gpts, ox, oy);
                    use_ox = ox;
                    use_oy = oy;
                } else {
                    cand.centroid_px = {g_ox, g_oy};
                    cand.area_px = static_cast<int>(shape_pts.size());
                    cand.bbox_px = {sroi.x + smin_x, sroi.y + smin_y, smax_x - smin_x + 1, smax_y - smin_y + 1};
                }
                if (tri.valid) {
                    cand.apex_px = tri.apex;
                    if (vec_yaw.has_value() && std::abs(angle_diff_deg(tri.yaw_deg, *vec_yaw)) > 75.0) {
                        // 极扁橙三角在小方块正上方/侧方偶发顶角歧义时，以「小方块 -> 橙箭头」真实几何向量为准。
                        cand.yaw_deg = *vec_yaw;
                    } else {
                        cand.yaw_deg = tri.yaw_deg;
                    }
                    if (char_xy.has_value()) {
                        cand.foot_px = {char_xy->x, char_foot_y};
                    } else {
                        const double rad = cand.yaw_deg * kDegToRad;
                        const double foot_off = (arrow_foot_offset_px >= 0.0)
                                                    ? arrow_foot_offset_px
                                                    : (kFeetBackOffsetRatio * std::sqrt(static_cast<double>(cand.area_px)));
                        cand.foot_px = {use_ox - std::sin(rad) * foot_off, use_oy + std::cos(rad) * foot_off};
                    }
                    cand.tier = PlayerLocateTier::Arrow;
                    cand.yaw_known = true;
                    best_o = std::move(cand);
                    continue;
                }
            }

            // 橙箭头较小或扁平未解出三切线时：直接用小方块坐标 + 小方块指向橙箭头的朝向向量！
            cand.foot_px = char_xy.has_value() ? Vec2d{char_xy->x, char_foot_y} : Vec2d{ox, oy};
            cand.tier = vec_yaw.has_value() ? PlayerLocateTier::Arrow : PlayerLocateTier::MicroOrange;
            cand.yaw_known = vec_yaw.has_value();
            if (vec_yaw.has_value()) {
                cand.yaw_deg = *vec_yaw;
            }
            best_o = std::move(cand);
        }
    }

    if (best_sc > 0.0) {
        if (char_xy.has_value() && !char_bbox.empty()) {
            const int ux0 = std::min(best_o.bbox_px.x, char_bbox.x);
            const int uy0 = std::min(best_o.bbox_px.y, char_bbox.y);
            const int ux1 = std::max(best_o.bbox_px.right(), char_bbox.right());
            const int uy1 = std::max(best_o.bbox_px.bottom(), char_bbox.bottom());
            best_o.bbox_px = {ux0, uy0, ux1 - ux0, uy1 - uy0};
        }
        return best_o;
    }

    if (char_xy.has_value()) {
        fb.foot_px = {char_xy->x, std::min(static_cast<double>(c.h - 1), char_foot_y)};
        fb.centroid_px = *char_xy;
        fb.bbox_px = char_bbox.empty() ? box : char_bbox;
        fb.confidence = 0.62;
    } else {
        fb.foot_px = {std::clamp(ncx - (ncx - c.w * 0.5) * 0.035, 0.0, static_cast<double>(c.w - 1)),
                      std::min(static_cast<double>(c.h - 1), exp_oy)};
        fb.centroid_px = fb.foot_px;
    }
    return fb;
}

} // namespace

using namespace pl_detail;

AdaptivePlayerLocateResult locate_player_adaptive(
    const ImageView& map_bgr,
    const NameOcrCallback& name_ocr_cb,
    const FullOcrCallback& full_ocr_cb,
    std::string_view self_player_name,
    std::string_view planet_name,
    double arrow_foot_offset_px,
    std::optional<Vec2d> predicted_px,
    std::optional<bool> apply_ui_mask) {
    AdaptivePlayerLocateResult out{};
    if (map_bgr.empty() || map_bgr.width() < 32 || map_bgr.height() < 32) return out;
    Image owned;
    ImageView view = map_bgr;
    if (map_bgr.channels() != 3) {
        owned = to_bgr24(map_bgr);
        view = owned.view();
    }

    const int w = view.width();
    const int h = view.height();
    bool is_full = false;
    const Rect act = active_16_9_frame_rect(view, apply_ui_mask, &is_full);
    const Rect vp = viewport_rect_for_frame(act, is_full);
    const double scale = is_full ? (static_cast<double>(act.h) / 720.0)
                                 : std::max(0.5, static_cast<double>(h) / 398.0);
    const std::string target = clean_name_token(self_player_name, {}, /*allow_single_char=*/true);

    // Tier 1: 大橙朝向三角（area >= 35）。
    std::vector<PlayerArrowHit> cands = detect_all_map_player_arrows(view, arrow_foot_offset_px, apply_ui_mask);
    if (name_ocr_cb) {
        for (auto& cand : cands) {
            const Rect nroi = estimate_name_roi(cand.centroid_px.x, cand.centroid_px.y,
                                                std::sqrt(static_cast<double>(std::max(1, cand.area_px))), w, h);
            if (!nroi.empty()) {
                cand.matched_name = clean_name_token(name_ocr_cb(view, nroi), planet_name, /*allow_single_char=*/true);
            }
        }
    }

    const HsvLabCache c = HsvLabCache::build(view);
    std::vector<OffscreenArrowHit> offscreens;

    // PR #303 + PR #54 米白描边铭牌锚定 + 抗暗角/景深模糊橙三角 PCA 双轴三阶偏度 + 离屏白三角统一检测。
    {
        MapCropOcrReader crop_reader;
        if (name_ocr_cb) {
            crop_reader = [&](const ImageView& fr, const Rect& roi) -> std::string {
                return name_ocr_cb(fr, roi);
            };
        }
        const auto pr303 = locate_map_player(
            view, target, crop_reader, /*enable_global_fallback=*/false, apply_ui_mask, planet_name);
        const double merge_tol = std::max(34.0, 38.0 * scale);
        for (const auto& det : pr303.all_detections) {
            if (det.state == MapPlayerLocateState::InView && det.orange_arrow.has_value()) {
                const auto& oa = *det.orange_arrow;
                PlayerArrowHit ph{};
                ph.centroid_px = oa.centroid;
                ph.apex_px = oa.tip;
                ph.foot_px = det.player_pos;
                ph.yaw_deg = normalize_angle_deg(oa.compass_heading_deg);
                ph.confidence = det.confidence;
                ph.area_px = oa.area;
                ph.bbox_px = oa.bbox;
                ph.matched_name = det.name_text;
                ph.tier = PlayerLocateTier::Arrow;
                ph.yaw_known = true;

                bool merged = false;
                for (auto& old : cands) {
                    const double d_foot = std::hypot(old.foot_px.x - ph.foot_px.x, old.foot_px.y - ph.foot_px.y);
                    const double d_cent = std::hypot(old.centroid_px.x - ph.centroid_px.x,
                                                     old.centroid_px.y - ph.centroid_px.y);
                    if (std::min(d_foot, d_cent) <= merge_tol) {
                        if (old.matched_name.empty() && !ph.matched_name.empty()) {
                            old.matched_name = ph.matched_name;
                        }
                        if (det.has_character_cube || ph.confidence >= old.confidence - 0.05) {
                            old.foot_px = ph.foot_px;
                            old.yaw_deg = ph.yaw_deg;
                            old.apex_px = ph.apex_px;
                            old.yaw_known = true;
                            old.confidence = std::max(old.confidence, ph.confidence);
                        }
                        merged = true;
                        break;
                    }
                }
                if (!merged) cands.push_back(std::move(ph));
            } else if (det.state == MapPlayerLocateState::OffScreen && det.white_arrow.has_value()) {
                const auto& wa = *det.white_arrow;
                OffscreenArrowHit oh{};
                const double ax = std::abs(wa.direction_vec.x);
                const double ay = std::abs(wa.direction_vec.y);
                if (ax >= 0.35 && ay >= 0.35) {
                    oh.direction = OffscreenDirection::Corner;
                } else if (ax >= ay) {
                    oh.direction = (wa.direction_vec.x >= 0.0) ? OffscreenDirection::East : OffscreenDirection::West;
                } else {
                    oh.direction = (wa.direction_vec.y >= 0.0) ? OffscreenDirection::South : OffscreenDirection::North;
                }
                oh.edge_px = wa.centroid;
                oh.dir_xy = unit_vec2(wa.direction_vec.x, wa.direction_vec.y);
                oh.confidence = wa.confidence;
                oh.arrow_bbox_px = wa.bbox;
                oh.name_bbox_px = det.nameplate_bbox.value_or(wa.bbox);
                oh.matched_name = det.name_text;
                oh.from_ocr = !det.name_text.empty();
                offscreens.push_back(std::move(oh));
            }
        }
    }

    // OCR 联合扫描：边缘白色小箭头 -> 名字下棕色小方块 + 橙色朝向三角 -> 贴边名牌兜底。
    if (full_ocr_cb) {
        const double ex_lo = is_full ? (act.x + 138.0 * scale) : (vp.x + 24.0 * scale);
        const double ex_hi = is_full ? (act.right() - 138.0 * scale) : (vp.right() - 24.0 * scale);
        const double ey_lo = is_full ? (act.y + 96.0 * scale) : (vp.y + 26.0 * scale);
        const double ey_hi = is_full ? (act.y + 486.0 * scale) : (vp.bottom() - 24.0 * scale);

        for (const auto& oh : full_ocr_cb(view, vp)) {
            if (oh.score > 0.0 && oh.score < 0.42) continue;
            if (oh.box.w < 5 || oh.box.h < 5 || oh.box.w > static_cast<int>(act.w * 0.36) ||
                oh.box.h > static_cast<int>(act.h * 0.16)) {
                continue;
            }
            const Rect box = oh.box.clamped(w, h);
            if (in_fixed_ui_zone(box.x + box.w * 0.5, box.y + box.h * 0.5, act, is_full)) continue;
            const auto [ok_badge, b_sc] = is_floating_name_badge(c, box);
            if (!ok_badge) continue;
            const bool allow_1char = (!target.empty() || oh.score >= 0.58 || oh.score == 0.0);
            const std::string txt = clean_name_token(oh.text, planet_name, allow_1char);
            if (txt.empty()) continue;

            const double ocr_sc = (oh.score > 0.0) ? std::clamp(oh.score, 0.0, 1.0) : 0.85;
            if (auto arr = find_edge_arrow_near_box(c, box, vp, scale); arr.has_value()) {
                arr->matched_name = txt;
                const double sim_b = target.empty() ? 0.0 : (0.5 * fuzzy_name_sim(txt, target));
                arr->confidence = std::clamp(0.4 * ocr_sc + 0.3 * b_sc + 0.3 * arr->confidence + sim_b, 0.0, 1.0);
                offscreens.push_back(std::move(*arr));
                continue;
            }

            bool has_char = false;
            PlayerArrowHit sub_hit = search_below_name_label(c, box, scale, arrow_foot_offset_px, &has_char);
            sub_hit.matched_name = txt;
            const double sim_t = target.empty() ? 0.0 : fuzzy_name_sim(txt, target);

            // 贴边纯文字浮动标签（下方无小方块/无橙箭头）按离屏停靠指示处理，继续滑向屏幕内侧再读坐标！
            if (sub_hit.tier == PlayerLocateTier::NameOnly) {
                const double edx = (box.x <= ex_lo ? -1.0 : 0.0) + (box.right() >= ex_hi ? 1.0 : 0.0);
                const double edy = (box.y <= ey_lo ? -1.0 : 0.0) + (box.bottom() >= ey_hi ? 1.0 : 0.0);
                if (edx != 0.0 || edy != 0.0) {
                    if ((!target.empty() && sim_t >= 0.60) || (target.empty() && ocr_sc >= 0.72)) {
                        OffscreenArrowHit o{};
                        o.direction = (edx != 0.0 && edy != 0.0)
                                          ? OffscreenDirection::Corner
                                          : (edx > 0.0 ? OffscreenDirection::East
                                                       : (edx < 0.0 ? OffscreenDirection::West
                                                                    : (edy > 0.0 ? OffscreenDirection::South
                                                                                 : OffscreenDirection::North)));
                        o.edge_px = {box.x + box.w * 0.5, box.y + box.h * 0.5};
                        o.dir_xy = unit_vec2(edx, edy);
                        o.confidence = std::clamp(0.45 + (target.empty() ? ocr_sc * 0.45 : sim_t * 0.5), 0.0, 1.0);
                        o.arrow_bbox_px = box;
                        o.name_bbox_px = box;
                        o.matched_name = txt;
                        o.from_ocr = true;
                        offscreens.push_back(std::move(o));
                    }
                    continue;
                }
                if (!has_char && sim_t < 0.80) continue;
            }

            // 与已检出大橙三角重合时：合并昵称，且一旦确认名字正下方存在角色棕色「小方块」(has_char)，
            // 立即将 foot_px 升级为小方块的精确落脚坐标！
            bool merged = false;
            const double merge_tol = std::max(34.0, 38.0 * scale);
            for (auto& old : cands) {
                const double d_foot = std::hypot(old.foot_px.x - sub_hit.foot_px.x, old.foot_px.y - sub_hit.foot_px.y);
                const double d_cent = std::hypot(old.centroid_px.x - sub_hit.centroid_px.x,
                                                 old.centroid_px.y - sub_hit.centroid_px.y);
                if (std::min(d_foot, d_cent) <= merge_tol) {
                    if (old.matched_name.empty() ||
                        (!target.empty() && fuzzy_name_sim(txt, target) > fuzzy_name_sim(old.matched_name, target))) {
                        old.matched_name = txt;
                    }
                    if (has_char) {
                        old.foot_px = sub_hit.foot_px;
                        if (sub_hit.yaw_known) {
                            old.yaw_deg = sub_hit.yaw_deg;
                            old.yaw_known = true;
                        }
                    }
                    merged = true;
                    break;
                }
            }
            if (!merged) cands.push_back(std::move(sub_hit));
        }
    } else if (cands.empty()) {
        // 无 OCR 回调时的纯视觉 Tier 2 微型橙点（6<=area<35）兜底：要求正上方存在白字暗描边浮动标签以隔离树果点。
        const std::vector<std::uint8_t> roi_mask = build_search_roi_mask(w, h, act, is_full);
        Image micro_m(w, h, PixelFormat::Gray8, 0);
        for (int y = 0; y < h; ++y) {
            std::uint8_t* mr = micro_m.row(y);
            for (int x = 0; x < w; ++x) {
                const std::size_t idx = c.at(x, y);
                if (roi_mask[idx] == 0) continue;
                if (c.h_u8[idx] >= 6 && c.h_u8[idx] <= 22 && c.s_u8[idx] >= 110 && c.v_u8[idx] >= 170 &&
                    c.a_u8[idx] >= 138 && c.b_u8[idx] >= 160) {
                    mr[x] = 255;
                }
            }
        }
        const int a_lo = std::max(6, static_cast<int>(std::lround(6.0 * scale * scale)));
        const int a_hi = std::max(34, static_cast<int>(std::lround(35.0 * scale * scale)) - 1);
        for (const auto& st : connected_components(micro_m.view())) {
            if (st.area < a_lo || st.area > a_hi) continue;
            const double ox = st.x + st.w * 0.5;
            const double oy = st.y + st.h * 0.5;
            const Rect above = Rect{
                static_cast<int>(std::floor(ox - 32.0 * scale)),
                static_cast<int>(std::floor(oy - 58.0 * scale)),
                static_cast<int>(std::ceil(64.0 * scale)),
                static_cast<int>(std::ceil(36.0 * scale)),
            }.clamped(w, h);
            const auto [has_badge, b_sc] = is_floating_name_badge(c, above);
            if (!has_badge) continue;
            bool has_char = false;
            PlayerArrowHit mh = search_below_name_label(c, above, scale, arrow_foot_offset_px, &has_char);
            if (!has_char && mh.tier == PlayerLocateTier::NameOnly) {
                mh.centroid_px = {ox, oy};
                mh.apex_px = {ox, oy};
                mh.foot_px = {ox, oy};
                mh.area_px = st.area;
                mh.bbox_px = {st.x, st.y, st.w, st.h};
                mh.tier = PlayerLocateTier::MicroOrange;
            }
            mh.confidence = std::clamp(0.45 + 0.35 * b_sc, 0.45, 0.85);
            cands.push_back(std::move(mh));
        }
    }

    for (auto& vis : scan_visual_offscreen_arrows(c, vp, act, scale, is_full)) {
        bool dup = false;
        for (const auto& r : offscreens) {
            if (rects_close_px(vis.arrow_bbox_px, r.arrow_bbox_px, 28.0 * scale) ||
                rects_close_px(vis.name_bbox_px, r.name_bbox_px, 42.0 * scale)) {
                dup = true;
                break;
            }
        }
        if (!dup) offscreens.push_back(std::move(vis));
    }
    std::sort(offscreens.begin(), offscreens.end(), [](const OffscreenArrowHit& a, const OffscreenArrowHit& b) {
        return a.confidence > b.confidence;
    });

    out.candidates = cands;
    out.offscreen_hits = offscreens;

    // 若离屏命中（带白色小箭头）的昵称与本机昵称强一致，将其置首并记录 identity_match_index，
    // 优先标记 offscreen 触发顺本人箭头滑进屏幕内侧，绝不因置信度次位而误跟他人方向。
    if (!offscreens.empty() && !target.empty()) {
        std::optional<std::size_t> best_off_idx;
        double best_off_sim = 0.0;
        for (std::size_t i = 0; i < offscreens.size(); ++i) {
            if (offscreens[i].matched_name.empty()) continue;
            const double sim = fuzzy_name_sim(offscreens[i].matched_name, target);
            if (sim >= 0.78 &&
                (!best_off_idx.has_value() || sim > best_off_sim + 1e-6 ||
                 (std::abs(sim - best_off_sim) <= 1e-6 &&
                  offscreens[i].confidence > offscreens[*best_off_idx].confidence))) {
                best_off_sim = sim;
                best_off_idx = i;
            }
        }
        if (best_off_idx.has_value()) {
            if (*best_off_idx != 0u) {
                std::swap(out.offscreen_hits[0], out.offscreen_hits[*best_off_idx]);
            }
            out.identity_match_index = 0u;
            out.offscreen = true;
            out.tier = PlayerLocateTier::Offscreen;
            return out;
        }
    }

    if (!cands.empty()) {
        if (!target.empty()) {
            std::optional<std::size_t> best_i;
            double best_sim = 0.0;
            bool any_named = false;
            for (std::size_t i = 0; i < cands.size(); ++i) {
                if (cands[i].matched_name.empty()) continue;
                any_named = true;
                const double sim = fuzzy_name_sim(cands[i].matched_name, target);
                if (sim > best_sim + 1e-6 || (std::abs(sim - best_sim) <= 1e-6 && best_i.has_value() &&
                                              cands[i].confidence > cands[*best_i].confidence)) {
                    best_sim = sim;
                    best_i = i;
                }
            }
            if (best_i.has_value() && best_sim >= 0.50) {
                out.found = true;
                out.player = cands[*best_i];
                out.player.identity_confirmed = true;
                out.tier = out.player.tier;
                return out;
            }
            // 防雷分流：仅在单候选且无异名冲突（OCR 漏识）时保留降级定位且标记 identity_confirmed=false；
            // 若检出明确异名候选或多候选均未命中本人，强制拒识，绝不回退锁定他人！
            if (!any_named && cands.size() == 1u) {
                out.found = true;
                out.player = cands.front();
                out.player.identity_confirmed = false;
                out.tier = out.player.tier;
                return out;
            }
        } else {
            if (predicted_px.has_value() && cands.size() >= 2u) {
                std::sort(cands.begin(), cands.end(), [&](const PlayerArrowHit& a, const PlayerArrowHit& b) {
                    const double da = std::hypot(a.foot_px.x - predicted_px->x, a.foot_px.y - predicted_px->y);
                    const double db = std::hypot(b.foot_px.x - predicted_px->x, b.foot_px.y - predicted_px->y);
                    return (std::abs(da - db) > 1e-3) ? (da < db) : (a.confidence > b.confidence);
                });
            } else {
                auto tier_rank = [](PlayerLocateTier t) {
                    if (t == PlayerLocateTier::Arrow) return 3;
                    if (t == PlayerLocateTier::MicroOrange) return 2;
                    if (t == PlayerLocateTier::NameOnly) return 1;
                    return 0;
                };
                std::sort(cands.begin(), cands.end(), [&](const PlayerArrowHit& a, const PlayerArrowHit& b) {
                    const int ra = tier_rank(a.tier);
                    const int rb = tier_rank(b.tier);
                    return (ra != rb) ? (ra > rb) : (a.confidence > b.confidence);
                });
            }
            out.found = true;
            out.tier = cands.front().tier;
            out.player = cands.front();
            return out;
        }
    }

    if (!offscreens.empty()) {
        if (!target.empty()) {
            std::optional<std::size_t> best_off_idx;
            double best_off_sim = 0.0;
            bool any_named_off = false;
            for (std::size_t i = 0; i < out.offscreen_hits.size(); ++i) {
                if (out.offscreen_hits[i].matched_name.empty()) continue;
                any_named_off = true;
                const double sim = fuzzy_name_sim(out.offscreen_hits[i].matched_name, target);
                if (sim >= 0.50 && (!best_off_idx.has_value() || sim > best_off_sim + 1e-6)) {
                    best_off_sim = sim;
                    best_off_idx = i;
                }
            }
            if (best_off_idx.has_value()) {
                if (*best_off_idx != 0u) {
                    std::swap(out.offscreen_hits[0], out.offscreen_hits[*best_off_idx]);
                }
                out.identity_match_index = 0u;
                out.offscreen = true;
                out.tier = PlayerLocateTier::Offscreen;
            } else if (!any_named_off && out.offscreen_hits.size() == 1u) {
                // 单人岛离屏 OCR 漏识：允许单无名离屏箭头引导。
                out.offscreen = true;
                out.tier = PlayerLocateTier::Offscreen;
            }
        } else {
            out.offscreen = true;
            out.tier = PlayerLocateTier::Offscreen;
        }
    }
    return out;
}

} // namespace petit::nav
