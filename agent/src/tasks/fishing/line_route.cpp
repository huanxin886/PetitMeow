#include "line_route_internal.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <vector>

#include "petit/coastal_contour.hpp"
#include "petit/fishing_tuning_profile.hpp"
#include "petit/nav/white_line_navigator.hpp"
#include "petit/paving.hpp"
#include "water_mask_common.hpp"

namespace petit {

using namespace line_route_detail;

std::optional<OfftrackReacquirePlan> check_offtrack_reacquire(const ImageView& line_mask,
                                                              Point feet,
                                                              double scale,
                                                              double heading,
                                                              int preferred_side_sign,
                                                              const CoordMapper* mapper) {
    if (line_mask.empty() || line_mask.channels() != 1 || !std::isfinite(scale) || scale <= 0.0 ||
        !std::isfinite(heading)) {
        return std::nullopt;
    }
    const int src_w = line_mask.width();
    const int src_h = line_mask.height();
    const int grid_step = std::max(1, static_cast<int>(std::lround(4.0 * scale)));
    const int sw = std::max(16, src_w / grid_step);
    const int sh = std::max(16, src_h / grid_step);
    const double cell_to_720 = static_cast<double>(grid_step) / scale;

    Image ribbon = align_binary_mask_nearest(line_mask, sw, sh);
    // 屏蔽 HUD 四周边缘与角色躯干，防止人物白衣/UI 干扰脱线重获。
    const Rect safe = mapper ? mapper->safe_rect().clamped(src_w, src_h) : Rect{0, 0, src_w, src_h};
    const int hl = std::clamp((safe.x + px(safe.w * 0.05)) / grid_step, 0, sw);
    const int hr = std::clamp((safe.right() - px(safe.w * 0.06)) / grid_step, hl, sw);
    const int ht = std::clamp((safe.y + px(safe.h * 0.06)) / grid_step, 0, sh);
    const int hb = std::clamp((safe.bottom() - px(safe.h * 0.04)) / grid_step, ht, sh);
    const int px_s = std::clamp(feet.x / grid_step, 0, sw - 1);
    const int py_s = std::clamp(feet.y / grid_step, 0, sh - 1);
    const int bx0 = std::clamp(px_s - std::max(2, static_cast<int>(std::lround(28.0 / cell_to_720))), 0, sw - 1);
    const int bx1 = std::clamp(px_s + std::max(2, static_cast<int>(std::lround(28.0 / cell_to_720))), 0, sw - 1);
    const int by0 = std::clamp(py_s - std::max(4, static_cast<int>(std::lround(72.0 / cell_to_720))), 0, sh - 1);
    const int by1 = std::clamp(py_s + std::max(1, static_cast<int>(std::lround(12.0 / cell_to_720))), 0, sh - 1);
    for (int y = 0; y < sh; ++y) {
        std::uint8_t* row = ribbon.row(y);
        if (y < ht || y >= hb) {
            std::fill_n(row, sw, std::uint8_t{0});
            continue;
        }
        for (int x = 0; x < sw; ++x) {
            if (x < hl || x >= hr || (x >= bx0 && x <= bx1 && y >= by0 && y <= by1)) {
                row[x] = 0;
            }
        }
    }

    const std::size_t n_cells = static_cast<std::size_t>(sw) * static_cast<std::size_t>(sh);
    std::vector<std::uint8_t> visited(n_cells, 0);
    std::vector<Point> comp;

    bool found_best = false;
    double best_dmin_720 = std::numeric_limits<double>::infinity();
    OfftrackReacquirePlan best_plan{};

    for (int y = ht; y < hb; ++y) {
        for (int x = hl; x < hr; ++x) {
            const std::size_t idx = static_cast<std::size_t>(y) * static_cast<std::size_t>(sw) + static_cast<std::size_t>(x);
            if (ribbon.row(y)[x] == 0 || visited[idx] != 0) continue;
            comp.clear();
            comp.push_back({x, y});
            visited[idx] = 1;
            int x0 = x, x1 = x, y0 = y, y1 = y;
            for (std::size_t qi = 0; qi < comp.size(); ++qi) {
                const Point q = comp[qi];
                for (int dy = -1; dy <= 1; ++dy) {
                    const int ny = q.y + dy;
                    if (ny < ht || ny >= hb) continue;
                    const std::uint8_t* rr = ribbon.row(ny);
                    for (int dx = -1; dx <= 1; ++dx) {
                        if (dx == 0 && dy == 0) continue;
                        const int nx = q.x + dx;
                        if (nx < hl || nx >= hr) continue;
                        const std::size_t ni =
                            static_cast<std::size_t>(ny) * static_cast<std::size_t>(sw) + static_cast<std::size_t>(nx);
                        if (rr[nx] == 0 || visited[ni] != 0) continue;
                        visited[ni] = 1;
                        comp.push_back({nx, ny});
                        x0 = std::min(x0, nx);
                        x1 = std::max(x1, nx);
                        y0 = std::min(y0, ny);
                        y1 = std::max(y1, ny);
                    }
                }
            }
            const int area = static_cast<int>(comp.size());
            const double bw_720 = static_cast<double>(x1 - x0 + 1) * cell_to_720;
            const double bh_720 = static_cast<double>(y1 - y0 + 1) * cell_to_720;
            const double span_720 = std::hypot(bw_720, bh_720);
            if (area < 18 || span_720 < 100.0) {
                continue;
            }
            double dmin_720 = std::numeric_limits<double>::infinity();
            Point nearest_cell{};
            int left_count = 0;
            int right_count = 0;
            for (const Point& pt : comp) {
                const double d = std::hypot(static_cast<double>(pt.x - px_s) * cell_to_720,
                                            static_cast<double>(pt.y - py_s) * cell_to_720);
                if (d < dmin_720) {
                    dmin_720 = d;
                    nearest_cell = pt;
                }
                if (pt.x < px_s - 4) ++left_count;
                if (pt.x > px_s + 4) ++right_count;
            }
            if (dmin_720 > 280.0) {
                continue;
            }
            // 对齐 #578：严格拒收脚下窄直尾（dmin < 85px 或横向宽度 < 180px），仅在真正拐弯冲出草地时重获。
            if (dmin_720 < 85.0 || bw_720 < 180.0) {
                continue;
            }
            int sign = 1;
            const int sx_px = nearest_cell.x * grid_step;
            const int sy_px = nearest_cell.y * grid_step;
            if (preferred_side_sign < 0 && left_count >= 6) {
                sign = -1;
            } else if (preferred_side_sign > 0 && right_count >= 6) {
                sign = 1;
            } else if (std::abs(right_count - left_count) >= 4) {
                sign = (right_count > left_count) ? 1 : -1;
            } else {
                sign = (sx_px >= feet.x) ? 1 : -1;
            }
            if (!found_best || dmin_720 < best_dmin_720) {
                found_best = true;
                best_dmin_720 = dmin_720;
                best_plan.found = true;
                best_plan.at_dead_end = false;
                best_plan.side_sign = sign;
                best_plan.bearing_deg = static_cast<double>(sign) * 95.0;
                best_plan.dist_to_line_px = dmin_720 * scale;
                best_plan.reach_px = std::min(span_720, 200.0) * scale;
                best_plan.seed_xy = {sx_px, sy_px};
                best_plan.target_xy = {
                    std::clamp(feet.x + static_cast<int>(std::lround(sign * 180.0 * scale)), 0, src_w - 1),
                    sy_px,
                };
                // 屏幕坐标系 +Y 向下：朝目标弯臂种子点行进以便重回白线。
                best_plan.angle = angle(feet, best_plan.seed_xy);
            }
        }
    }
    if (!found_best) {
        return std::nullopt;
    }
    return best_plan;
}

LineObservation observe_route(const ImageView& frame,
                              const CoordMapper& mapper,
                              double heading,
                              std::string_view material,
                              std::string_view custom_hsv,
                              int server_minute,
                              int sunrise,
                              int sunset,
                              bool wood_stations,
                              bool returning,
                              const ImageView& neural_white_line_mask,
                              const ImageView& water_mask,
                              const ImageView& neural_soil_mask,
                              bool prefer_neural_white_line,
                              bool pre_fused_white_line) {
    LineObservation out{};
    if (frame.empty() || frame.channels() < 3 || frame.width() != mapper.frame_width() ||
        frame.height() != mapper.frame_height() || !std::isfinite(heading)) {
        return out;
    }
    out.feet = route_feet(mapper);
    const double scale = mapper.safe_rect().h / 720.0;
    const Rect safe = mapper.safe_rect();
    const int r = px(205.0 * scale);
    const int x0 = std::max(safe.x, out.feet.x - r);
    const int y0 = std::max(safe.y, out.feet.y - r);
    const Rect roi{x0,
                   y0,
                   std::min(safe.right(), out.feet.x + r) - x0,
                   std::min(safe.bottom(), out.feet.y + r) - y0};
    if (r < 40 || roi.empty() || roi.clamped(frame.width(), frame.height()) != roi) {
        return out;
    }

    const LineLight light = LineLight::from_clock(server_minute, sunrise, sunset);
    const bool painted = (material == "white_line");
    WhiteLineScene painted_scene{};
    Image line;
    if (painted) {
        const bool has_neural_wl = !neural_white_line_mask.empty() && neural_white_line_mask.channels() == 1;
        const bool has_neural_soil = !neural_soil_mask.empty() && neural_soil_mask.channels() == 1;
        if (prefer_neural_white_line && (has_neural_wl || has_neural_soil)) {
            // 当调用方已传入同帧预融合白线或 4 类神经白线直通掩膜时，跳过重复全时段 CV 融合。
            if (pre_fused_white_line && has_neural_wl) {
                line = align_binary_mask_nearest(neural_white_line_mask, frame.width(), frame.height());
            } else {
                // 统一接入全时段白线感知（White-Patch 归一化 + 局部 Z-score 亮脊 + AI 语义与耕土种子门控），
                // 让白线鱼塘 / 白线砍树 / 白线采花全部共享同一套早晨/白天/黄昏/夜晚全时段自适应掩膜，彻底摆脱时钟阈值。
                line = nav::fuse_all_day_white_line_mask(
                    frame, neural_white_line_mask, water_mask, &mapper, neural_soil_mask);
            }
            // 4 类模型与耕土引导掩膜均会将角色身体判为 background，从而在脚下沿 heading 方向切出约 60–110px 断口；
            // 仅当脚下被遮挡且前/后两侧沿航向走廊内均存在可靠白线端点（排除真死路与脱线）时，按无水线段桥接该人体遮挡断口。
            if (!line.empty()) {
                const int lw = line.width();
                const int lh = line.height();
                const int foot_r = std::max(4, px(16.0 * scale));
                int foot_px = 0;
                for (int y = std::max(roi.y, out.feet.y - foot_r);
                     y < std::min(roi.bottom(), out.feet.y + foot_r + 1); ++y) {
                    const std::uint8_t* lrow = line.row(y);
                    for (int x = std::max(roi.x, out.feet.x - foot_r);
                         x < std::min(roi.right(), out.feet.x + foot_r + 1); ++x) {
                        if (lrow[x] != 0) ++foot_px;
                    }
                }
                // 宽帽/披风/长裙经常在脚底仍露出一截白线 (foot_px >= 6) 时，把脚前 18..64px 的躯干/帽檐段彻底遮断，
                // 导致前后两段白线断开、Track 只能连到脚后段而误报 Lost；同步检测脚前躯干走廊断口。
                const double ux = std::cos(heading);
                const double uy = std::sin(heading);
                int torso_px = 0;
                if (foot_px >= 6) {
                    const double torso_along_min = 18.0 * scale;
                    const double torso_along_max = 64.0 * scale;
                    const double torso_across_max = 28.0 * scale;
                    const int scan_r = px(72.0 * scale);
                    for (int y = std::max(roi.y, out.feet.y - scan_r);
                         y < std::min(roi.bottom(), out.feet.y + scan_r + 1); ++y) {
                        const std::uint8_t* lrow = line.row(y);
                        const double dy = static_cast<double>(y - out.feet.y);
                        for (int x = std::max(roi.x, out.feet.x - scan_r);
                             x < std::min(roi.right(), out.feet.x + scan_r + 1); ++x) {
                            if (lrow[x] == 0) continue;
                            const double dx = static_cast<double>(x - out.feet.x);
                            const double along = ux * dx + uy * dy;
                            if (along < torso_along_min || along > torso_along_max) continue;
                            const double across = std::abs(-uy * dx + ux * dy);
                            if (across <= torso_across_max) {
                                ++torso_px;
                            }
                        }
                    }
                }
                if (foot_px < 6 || torso_px < 6) {
                    // 适配宽帽/披风/长裙等长服饰遮挡（实机可达 ~180px）：放宽前后搜索与桥接总跨距，
                    // 同时严格施加 across <= 68px、foot_to_bridge <= 36px 与共线航向角 <= 0.58 rad，
                    // 并禁止跨开放水域桥接，绝不误桥到对面平行白线或真死路。
                    const LineRouteProfile& lr = active_line_route_profile();
                    const double max_across = lr.bridge_max_across_720 * scale;
                    const double min_ahead = (foot_px < 6) ? (16.0 * scale) : (64.0 * scale);
                    const double max_ahead = lr.bridge_max_ahead_720 * scale;
                    const double min_behind = (foot_px < 6) ? (8.0 * scale) : (-12.0 * scale);
                    const double max_behind = lr.bridge_max_behind_720 * scale;
                    const double max_bridge_span = lr.bridge_max_span_720 * scale;
                    const double max_foot_to_bridge = lr.bridge_max_foot_dist_720 * scale;
                    const double max_bridge_angle_diff_rad = lr.bridge_max_angle_diff_rad;
                    bool has_ahead = false;
                    bool has_behind = false;
                    double best_ahead_score = 1e9;
                    double best_behind_score = 1e9;
                    Point ahead_pt{};
                    Point behind_pt{};
                    for (int y = roi.y; y < roi.bottom(); ++y) {
                        const std::uint8_t* lrow = line.row(y);
                        const double dy = static_cast<double>(y - out.feet.y);
                        for (int x = roi.x; x < roi.right(); ++x) {
                            if (lrow[x] == 0) continue;
                            const double dx = static_cast<double>(x - out.feet.x);
                            const double signed_across = -uy * dx + ux * dy;
                            const double across = std::abs(signed_across);
                            if (across > max_across) continue;
                            const double along = ux * dx + uy * dy;
                            const double d = std::hypot(dx, dy);
                            const double score = d + 1.5 * across;
                            if (along >= min_ahead && along <= max_ahead && score < best_ahead_score) {
                                best_ahead_score = score;
                                ahead_pt = {x, y};
                                has_ahead = true;
                            } else if (along <= -min_behind && along >= -max_behind && score < best_behind_score) {
                                best_behind_score = score;
                                behind_pt = {x, y};
                                has_behind = true;
                            }
                        }
                    }
                    // 用端点邻域质心计算真实中心线横向偏移，防止白线半宽缩减相邻平行线的真实间距。
                    auto local_center = [&](Point seed) -> Point {
                        const int cr = std::max(3, px(8.0 * scale));
                        double sx = 0.0;
                        double sy = 0.0;
                        int cnt = 0;
                        for (int yy = std::max(roi.y, seed.y - cr); yy <= std::min(roi.bottom() - 1, seed.y + cr); ++yy) {
                            const std::uint8_t* lrow = line.row(yy);
                            for (int xx = std::max(roi.x, seed.x - cr); xx <= std::min(roi.right() - 1, seed.x + cr); ++xx) {
                                if (lrow[xx] != 0) {
                                    sx += static_cast<double>(xx);
                                    sy += static_cast<double>(yy);
                                    ++cnt;
                                }
                            }
                        }
                        if (cnt <= 0) return seed;
                        return {static_cast<int>(std::lround(sx / cnt)), static_cast<int>(std::lround(sy / cnt))};
                    };
                    const Point ahead_ctr = has_ahead ? local_center(ahead_pt) : ahead_pt;
                    const Point behind_ctr = has_behind ? local_center(behind_pt) : behind_pt;
                    const double ahead_ctr_across =
                        -uy * static_cast<double>(ahead_ctr.x - out.feet.x) +
                        ux * static_cast<double>(ahead_ctr.y - out.feet.y);
                    const double behind_ctr_across =
                        -uy * static_cast<double>(behind_ctr.x - out.feet.x) +
                        ux * static_cast<double>(behind_ctr.y - out.feet.y);
                    const double span = (has_ahead && has_behind) ? distance(ahead_ctr, behind_ctr) : 1e9;
                    const double foot_to_bridge =
                        (has_ahead && has_behind && span > 1e-3)
                            ? std::abs(static_cast<double>(ahead_ctr.x - behind_ctr.x) *
                                           static_cast<double>(out.feet.y - behind_ctr.y) -
                                       static_cast<double>(ahead_ctr.y - behind_ctr.y) *
                                           static_cast<double>(out.feet.x - behind_ctr.x)) /
                                  span
                            : 1e9;
                    const bool collinear = has_ahead && has_behind &&
                                           std::abs(ahead_ctr_across) <= max_across &&
                                           std::abs(behind_ctr_across) <= max_across &&
                                           span <= max_bridge_span &&
                                           foot_to_bridge <= max_foot_to_bridge &&
                                           diff(angle(behind_ctr, ahead_ctr), heading) <= max_bridge_angle_diff_rad;
                    if (collinear) {
                        const Image wa_full = (!water_mask.empty() && water_mask.channels() == 1)
                                                  ? build_soil_protected_water_mask(water_mask, neural_soil_mask, lw, lh)
                                                  : Image{};
                        const int steps = std::max(8, static_cast<int>(std::ceil(span)));
                        int wet_samples = 0;
                        if (!wa_full.empty()) {
                            for (int s_i = 0; s_i <= steps; ++s_i) {
                                const double t = static_cast<double>(s_i) / static_cast<double>(steps);
                                const int cx = std::clamp(
                                    static_cast<int>(std::lround(behind_pt.x + t * (ahead_pt.x - behind_pt.x))),
                                    0, lw - 1);
                                const int cy = std::clamp(
                                    static_cast<int>(std::lround(behind_pt.y + t * (ahead_pt.y - behind_pt.y))),
                                    0, lh - 1);
                                if (wa_full.row(cy)[cx] != 0) {
                                    ++wet_samples;
                                }
                            }
                        }
                        if (wet_samples * 100 <= (steps + 1) * 35) {
                            const int half_w = std::max(2, px(3.0 * scale));
                            for (int s_i = 0; s_i <= steps; ++s_i) {
                                const double t = static_cast<double>(s_i) / static_cast<double>(steps);
                                const int cx = static_cast<int>(std::lround(behind_pt.x + t * (ahead_pt.x - behind_pt.x)));
                                const int cy = static_cast<int>(std::lround(behind_pt.y + t * (ahead_pt.y - behind_pt.y)));
                                for (int dy = -half_w; dy <= half_w; ++dy) {
                                    const int py = cy + dy;
                                    if (py < roi.y || py >= roi.bottom()) continue;
                                    std::uint8_t* lrow = line.row(py);
                                    const std::uint8_t* wrow = wa_full.empty() ? nullptr : wa_full.row(py);
                                    for (int dx = -half_w; dx <= half_w; ++dx) {
                                        const int px_i = cx + dx;
                                        if (px_i < roi.x || px_i >= roi.right()) continue;
                                        if (wrow != nullptr && wrow[px_i] != 0) continue;
                                        lrow[px_i] = 255;
                                    }
                                }
                            }
                        }
                    }
                }
            }
            if (has_neural_soil) {
                out.mask = align_binary_mask_nearest(neural_soil_mask, frame.width(), frame.height());
                if (!water_mask.empty() && water_mask.channels() == 1) {
                    const Image wa_full = align_binary_mask_nearest(water_mask, frame.width(), frame.height());
                    subtract_binary_mask_inplace(out.mask, wa_full.view());
                }
            }
            if (wood_stations) {
                // 砍树 AI 白线模式仍需要 roi_hsv_720 与土路掩膜供路旁沙土砖站点检测。
                painted_scene = extract_white_line_scene(frame, roi, light, scale);
                if (has_neural_soil &&
                    count_nonzero(neural_soil_mask) >= scale_mask_px_threshold_720(neural_soil_mask, 600) &&
                    !painted_scene.soil_720.empty()) {
                    const Image full_soil = align_binary_mask_nearest(neural_soil_mask, frame.width(), frame.height());
                    const ImageView soil_roi = full_soil.view().subview(roi);
                    painted_scene.soil_720 = resize(
                        soil_roi, painted_scene.soil_720.width(), painted_scene.soil_720.height(), InterpMode::Nearest);
                }
                if (!line.empty() && !painted_scene.line_720.empty()) {
                    const ImageView ai_line_roi = line.view().subview(roi);
                    const Image ai_line_720 = align_binary_mask_nearest(
                        ai_line_roi, painted_scene.line_720.width(), painted_scene.line_720.height());
                    or_binary_mask_inplace(painted_scene.line_720, ai_line_720.view());
                }
                if (out.mask.empty()) {
                    out.mask = painted_scene.road_full;
                }
            }
        } else {
            painted_scene = extract_white_line_scene(frame, roi, light, scale);
            line = painted_scene.line_full;
            out.mask = painted_scene.road_full;
            const bool has_inland_aux = has_neural_wl || !water_mask.empty() || has_neural_soil;
            if (has_inland_aux) {
                if (line.empty()) {
                    line = Image(frame.width(), frame.height(), 1, 0);
                }
                const Image fused = fuse_inland_white_line_mask(
                    frame, neural_white_line_mask, water_mask, &mapper, /*include_soil_sandwich=*/true, neural_soil_mask);
                or_binary_mask_inplace(line, fused.view());
                // 若融合后 ROI 内仍过稀少，保留雪原石板路白线并集兜底。
                if (count_nonzero(line.view(), roi) < 60) {
                    const Image slate = extract_snow_slate_white_line(frame, roi, scale);
                    or_binary_mask_inplace(line, slate.view());
                }
                if (!water_mask.empty() && water_mask.channels() == 1) {
                    const Image wa_line = build_soil_protected_water_mask(
                        water_mask, neural_soil_mask, frame.width(), frame.height());
                    if (!wa_line.empty()) {
                        subtract_binary_mask_inplace(line, wa_line.view());
                    }
                    if (!out.mask.empty()) {
                        const Image wa_full = align_binary_mask_nearest(water_mask, frame.width(), frame.height());
                        subtract_binary_mask_inplace(out.mask, wa_full.view());
                    }
                }
            }
        }
    } else {
        line = detect_paving(frame, out.feet, material, custom_hsv, &out.mask);
    }
    if (line.empty()) return out;

    // #646 角色装扮/翅膀/手持物排除区（66x168px 720p 归一化）：仅保留跨出侧边 >=16px、
    // 跨出顶端 >=52px（受 ROI 上界截断时适配顶边）或跨出脚底 >=16px 的真实路线连通分量。
    if (material == "white_line" && !roi.empty()) {
        const int half_w = std::max(12, px(66.0 * scale));
        const int top_h = std::max(24, px(168.0 * scale));
        const int bot_h = std::max(4, px(12.0 * scale));
        const int ex0 = std::clamp(out.feet.x - half_w, roi.x, roi.right() - 1);
        const int ex1 = std::clamp(out.feet.x + half_w, ex0, roi.right() - 1);
        const int ey0 = std::clamp(out.feet.y - top_h, roi.y, roi.bottom() - 1);
        const int ey1 = std::clamp(out.feet.y + bot_h, ey0, roi.bottom() - 1);
        const int lat_ext = std::max(4, px(16.0 * scale));
        const int top_room = std::max(0, (ey0 - roi.y) - px(4.0 * scale));
        // 移动端 ROI 半径 205px（ey0 距顶边仅 37px），顶端跨出阈值适配为 min(24px, top_room)，
        // 避免将未触及 ROI 顶边 4px 内的真实前方窄路/虚线段误当装扮清除。
        const int top_ext = (top_room > 0) ? std::min(px(24.0 * scale), top_room) : 0;
        const int bot_ext = std::max(4, px(16.0 * scale));

        std::vector<std::uint8_t> visited(static_cast<std::size_t>(roi.w) * static_cast<std::size_t>(roi.h), 0);
        std::vector<Point> queue;
        std::vector<Point> comp;
        queue.reserve(512);
        comp.reserve(512);
        for (int sy = ey0; sy <= ey1; ++sy) {
            const std::uint8_t* row = line.row(sy);
            for (int sx = ex0; sx <= ex1; ++sx) {
                if (row[sx] == 0) continue;
                const std::size_t seed_idx =
                    static_cast<std::size_t>(sy - roi.y) * static_cast<std::size_t>(roi.w) +
                    static_cast<std::size_t>(sx - roi.x);
                if (visited[seed_idx] != 0) continue;

                visited[seed_idx] = 1;
                queue.clear();
                comp.clear();
                queue.push_back(Point{sx, sy});
                int min_x = sx, max_x = sx, min_y = sy, max_y = sy;
                for (std::size_t qi = 0; qi < queue.size(); ++qi) {
                    const Point cur = queue[qi];
                    comp.push_back(cur);
                    min_x = std::min(min_x, cur.x);
                    max_x = std::max(max_x, cur.x);
                    min_y = std::min(min_y, cur.y);
                    max_y = std::max(max_y, cur.y);
                    for (int dy = -1; dy <= 1; ++dy) {
                        const int ny = cur.y + dy;
                        if (ny < roi.y || ny >= roi.bottom()) continue;
                        const std::uint8_t* nrow = line.row(ny);
                        for (int dx = -1; dx <= 1; ++dx) {
                            if (dx == 0 && dy == 0) continue;
                            const int nx = cur.x + dx;
                            if (nx < roi.x || nx >= roi.right()) continue;
                            if (nrow[nx] == 0) continue;
                            const std::size_t nidx =
                                static_cast<std::size_t>(ny - roi.y) * static_cast<std::size_t>(roi.w) +
                                static_cast<std::size_t>(nx - roi.x);
                            if (visited[nidx] != 0) continue;
                            visited[nidx] = 1;
                            queue.push_back(Point{nx, ny});
                        }
                    }
                }

                const bool extends_side = (min_x <= ex0 - lat_ext) || (max_x >= ex1 + lat_ext);
                const bool extends_top = (top_ext > 0) && (min_y <= ey0 - top_ext);
                const bool extends_bot = (max_y >= out.feet.y + bot_ext);
                const int comp_w = max_x - min_x + 1;
                const int comp_h = max_y - min_y + 1;
                // 窄单宽纵向白线若在上方 170..200px 处被树冠遮断，仍明显跨出角色头顶且呈细长条带，避免误裁。
                const int slender_top_ext = (top_room > 0) ? std::min(px(20.0 * scale), top_room) : 0;
                const bool slender_vertical_line =
                    (slender_top_ext > 0) && (min_y <= ey0 - slender_top_ext) &&
                    (comp_w <= std::max(10, px(28.0 * scale))) &&
                    (comp_h >= std::max(36, px(96.0 * scale)));
                if (!extends_side && !extends_top && !extends_bot && !slender_vertical_line) {
                    for (const Point& pt : comp) {
                        line.row(pt.y)[pt.x] = 0;
                    }
                }
            }
        }
    }

    const Track track(line.view(), roi, out.feet, scale, heading, returning);
    if (track.points.size() < 8) return out;

    out.nearest = track.nearest;
    out.heading = heading;
    ArmRing near_ring = track.arms(49.0, scale);
    ArmRing far_ring = track.arms(103.0, scale);
    // 修复 [H-03]：任一检测环 48 扇区满载（saturated）立即返回 Ambiguous，彻底消灭反转航向缺陷。
    if (near_ring.saturated || far_ring.saturated) {
        out.status = RouteStatus::Ambiguous;
        return out;
    }

    auto& near = near_ring.points;
    auto& far = far_ring.points;
    const auto is_incoming = [&](Point p) { return diff(angle(out.nearest, p), heading) > 1.92; };
    const auto incoming = std::max_element(near.begin(), near.end(), [&](Point a, Point b) {
        return diff(angle(out.nearest, a), heading) < diff(angle(out.nearest, b), heading);
    });
    const bool separates_at_corner =
        near.size() == 2 &&
        diff(angle(out.nearest, *incoming), heading) > 1.35 &&
        diff(angle(out.nearest, *incoming), heading) -
            diff(angle(out.nearest, incoming == near.begin() ? near.back() : near.front()), heading) > 0.65;
    if (incoming != near.end() && (is_incoming(*incoming) || separates_at_corner)) {
        const int back = track.arm_component(*incoming);
        if (back != 0 && std::none_of(near.begin(), near.end(), [&](const Point& p) {
                return &p != &*incoming && track.arm_component(p) == back;
            })) {
            far.erase(std::remove_if(far.begin(), far.end(), [&](Point p) {
                          return track.arm_component(p) == back;
                      }),
                      far.end());
        }
        near.erase(incoming);
    }
    if (near.size() > 1 || far.size() > 1) {
        out.status = RouteStatus::Ambiguous;
        return out;
    }
    if (near.empty()) {
        if (!far.empty()) return out;
        // 对齐 #578 短弯侧臂防误判终点：在声明 End 前检查脚旁/脚后略下方是否有单侧延续的 90° 侧臂。
        const int side_y0 = std::clamp(out.feet.y - px(28.0 * scale), roi.y, roi.bottom() - 1);
        const int side_y1 = std::clamp(out.feet.y + px(88.0 * scale), side_y0 + 1, roi.bottom());
        const int min_lat = px(56.0 * scale);
        int left_px = 0, right_px = 0;
        int left_min_x = out.feet.x, right_max_x = out.feet.x;
        double left_sum_x = 0.0, left_sum_y = 0.0;
        double right_sum_x = 0.0, right_sum_y = 0.0;
        for (int y = side_y0; y < side_y1; ++y) {
            const std::uint8_t* lrow = line.row(y);
            for (int x = roi.x; x < roi.right(); ++x) {
                if (lrow[x] == 0) continue;
                const int dx = x - out.feet.x;
                if (dx <= -min_lat) {
                    ++left_px;
                    left_min_x = std::min(left_min_x, x);
                    left_sum_x += static_cast<double>(x);
                    left_sum_y += static_cast<double>(y);
                } else if (dx >= min_lat) {
                    ++right_px;
                    right_max_x = std::max(right_max_x, x);
                    right_sum_x += static_cast<double>(x);
                    right_sum_y += static_cast<double>(y);
                }
            }
        }
        const int side_min_area = std::max(80, px(140.0 * scale * scale));
        const int side_min_reach = px(130.0 * scale);
        const bool has_left_arm = (left_px >= side_min_area && (out.feet.x - left_min_x) >= side_min_reach);
        const bool has_right_arm = (right_px >= side_min_area && (right_max_x - out.feet.x) >= side_min_reach);
        if (has_left_arm != has_right_arm) {
            const Point side_target = has_left_arm
                                          ? Point{px(left_sum_x / left_px), px(left_sum_y / left_px)}
                                          : Point{px(right_sum_x / right_px), px(right_sum_y / right_px)};
            const double side_ang = angle(out.feet, side_target);
            if (diff(side_ang, heading) <= 2.25) {
                out.status = RouteStatus::Follow;
                out.bend = true;
                out.angle = side_ang;
                out.heading = side_ang;
                return out;
            }
        }

        const ArmRing behind = track.arms(65.0, scale);
        if (behind.saturated) {
            out.status = RouteStatus::Ambiguous;
            return out;
        }
        if (std::count_if(behind.points.begin(), behind.points.end(), is_incoming) == 1 &&
            distance(out.feet, out.nearest) < scale * 24.0) {
            out.status = RouteStatus::End;
            if (painted && wood_stations && !(returning && distance(out.nearest, out.feet) > scale * 22.0)) {
                find_station(out, painted_scene, heading, light);
            }
        }
        return out;
    }

    const double tangent = angle(out.nearest, near.front());
    if (diff(tangent, heading) > 2.22) return out;
    out.heading = tangent;
    out.target_xy = near.front();
    if (!far.empty()) {
        out.preview_xy = far.front();
    }
    out.bend = far.empty() || diff(tangent, heading) > 0.42 ||
               diff(tangent, angle(out.nearest, far.front())) > 0.24;
    const Point target = out.bend ? near.front() : far.front();
    const bool off_center_returning = returning && distance(out.nearest, out.feet) > scale * 22.0;
    if (off_center_returning) {
        out.bend = true;
    }
    if (distance(target, out.feet) < scale * 12.0) return out;
    out.angle = angle(out.feet, target);
    if (diff(out.angle, heading) > 2.25) return out;
    out.status = RouteStatus::Follow;
    // 修复 [H-08]：回线偏离中心 > 22*scale 时屏蔽站点识别，防止两侧沙土误杀为 Ambiguous。
    if (painted && wood_stations && !off_center_returning) {
        find_station(out, painted_scene, tangent, light);
    }
    return out;
}

} // namespace petit
