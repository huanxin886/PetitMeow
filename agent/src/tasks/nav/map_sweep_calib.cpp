#include "petit/nav/task_nav_actions.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "petit/common/vision/mask_ops.hpp"
#include "petit/grid_diff_localizer.hpp"
#include "petit/nav/camera_control.hpp"
#include "petit/nav/flat_grid_stitch.hpp"
#include "petit/nav/homography_stitch.hpp"
#include "petit/nav/nav_session.hpp"
#include "petit/nav/pose_estimator.hpp"
#include "petit/nav/route_planner.hpp"
#include "petit/nav/spherical_stitch.hpp"
#include "petit/virtual_joystick.hpp"
#include "nav_sweep_internal.hpp"
#include "../task_internal.hpp"

namespace petit::nav::detail {

namespace {

constexpr int kMaxAdaptiveRows = 12;
constexpr int kMaxAdaptiveCols = 10;
constexpr double kAdaptiveLandThresh = 0.12;
constexpr double kAdaptiveCornerRetryThresh = 0.14;
constexpr int kAdaptiveBandPx = 28;
constexpr double kStripUnchangedMadThresh = 1.5;
constexpr double kCalibStopSettleS = 0.28;
constexpr double kCalibTurnSettleS = 0.08;
constexpr double kCalibSprintTapSettleS = 0.08;

int adaptive_band_px_for_frame(int fh) {
    if (fh <= 0) return kAdaptiveBandPx;
    return std::max(12, static_cast<int>(std::lround(static_cast<double>(kAdaptiveBandPx) * (static_cast<double>(fh) / 720.0))));
}

std::optional<Rect> player_mask_from_hit(const std::optional<PlayerArrowHit>& hit, int w, int h) {
    if (!hit.has_value()) return std::nullopt;
    // 扫图屏蔽仅接收高置信实体箭头且位于地图安全视口内（拒绝 MicroOrange 树果误检与底部 UI 框）。
    if (hit->tier != PlayerLocateTier::Arrow || hit->area_px < 60 || hit->confidence < 0.65) {
        return std::nullopt;
    }
    const Rect& b = hit->bbox_px;
    const double cx = b.x + b.w * 0.5;
    const double cy = b.y + b.h * 0.5;
    if (cy < h * 0.08 || cy > h * 0.785 || cx < w * 0.06 || cx > w * 0.96) {
        return std::nullopt;
    }
    const double s = std::max(0.5, static_cast<double>(h) / 720.0);
    // 紧凑覆盖角色箭头、小方块与上方浮动名牌胶囊，避免无谓遮挡大片邻近地表。
    const int pad_x = static_cast<int>(std::lround(56.0 * s));
    const int pad_top = static_cast<int>(std::lround(78.0 * s));
    const int pad_bot = static_cast<int>(std::lround(34.0 * s));
    return Rect{b.x - pad_x, b.y - pad_top, b.w + 2 * pad_x, b.h + pad_top + pad_bot}.clamped(w, h);
}

// 无惯性大地图拖动：委托 nav_session::swipe_controlled_no_inertia（12 步 + 80ms 终停，Accessibility >=400ms）。
void swipe_map_no_inertia(TaskContext& ctx, int x0, int y0, int x1, int y1, int dur_ms) {
    swipe_controlled_no_inertia(ctx, x0, y0, x1, y1, dur_ms, 12, 0.08, 400);
}

Rect viewport_roi_for_border(int fw, int fh) {
    if (fw >= 640 && fh >= 360) {
        const Rect roi = resolve_spherical_spec_for_frame(SphericalUnwarpSpec{}, fw, fh).roi.clamped(fw, fh);
        if (!roi.empty()) return roi;
    }
    return {0, 0, fw, fh};
}

bool is_strip_unchanged(const ImageView& prev, const ImageView& cur, const Rect& vp_roi) {
    if (prev.empty() || cur.empty() || prev.width() != cur.width() || prev.height() != cur.height()) return false;
    return common::mean_absdiff_roi_gray(prev, cur, vp_roi, /*step=*/1, /*fallback=*/255.0) <
           kStripUnchangedMadThresh;
}

std::optional<PlayerArrowHit> detect_player_for_mask(const ImageView& frame,
                                                     const NameOcrCallback& name_cb,
                                                     const FullOcrCallback& full_cb,
                                                     std::string& io_self_name,
                                                     double foot_offset_px) {
    const auto loc = locate_player_adaptive(frame, name_cb, full_cb, io_self_name, {}, foot_offset_px);
    if (!loc.found) return std::nullopt;
    if (io_self_name.empty() && !loc.player.matched_name.empty()) {
        io_self_name = loc.player.matched_name;
    }
    return loc.player;
}

} // namespace

CalibTurnResult turn_camera_for_calib(TaskContext& ctx,
                                      VirtualJoystick& joy,
                                      double delta_deg,
                                      double deg_per_px) {
    CalibTurnResult res{};
    const double dpp = std::clamp(deg_per_px, 0.08, 0.45);
    double rem = normalize_angle_deg(delta_deg);
    const int max_iters = std::clamp(
        static_cast<int>(std::ceil(std::abs(rem) / (180.0 * dpp))) + 2, 8, 24);
    SegmentedYawConfig cfg{};
    cfg.max_seg_px = 180.0;
    cfg.min_rem_px = std::max(3.0, 3.0 / dpp);
    cfg.steps = 8;
    cfg.step_dt_s = 0.025;
    cfg.inter_seg_wait_s = 0.12;
    cfg.max_segments = max_iters;
    cfg.stop_on_drag_fail = true;

    bool moved = false;
    (void)drag_yaw_degrees(
        joy,
        rem,
        dpp,
        cfg,
        [&]() { return ctx.should_stop(); },
        [&](double s) { sleep_interruptible(ctx, s); },
        [&](double step_px, bool ok) {
            if (!ok) return;
            const double applied = step_px * dpp;
            res.applied_deg += applied;
            ++res.drags_succeeded;
            moved = true;
            rem -= applied;
        });
    if (moved && !ctx.should_stop()) {
        sleep_interruptible(ctx, kCalibTurnSettleS);
    }
    res.remaining_deg = rem;
    res.completed = (!ctx.should_stop() && std::abs(rem) < 3.0);
    return res;
}

namespace {

bool walk_leg_guarded_calib(TaskContext& ctx,
                            VirtualJoystick& joy,
                            double duration_s,
                            double stick_mag,
                            bool sprint_tap,
                            double& out_elapsed_s) {
    out_elapsed_s = 0.0;
    VisualOdometry2D vo;
    StallDetector stall(4, 1.0, 0.15);
    auto prev_cap = ctx.frames->capture();
    const double mag = std::clamp(stick_mag, 0.25, 1.0);
    const bool multitouch = joy.is_multitouch();

    // 手机端奔跑键机制：需在按住左摇杆移动的同时持续长按冲刺圆钮 (960,575)（长按满 3s 才会松手不中断）；
    // 多指模式下先推左摇杆再以 contact 2 全程按住冲刺键测纯奔跑速度，结束时由 joy.release_all() 统一释放。
    const double hold_start_s = ctx.clock ? ctx.clock->now_s() : 0.0;
    if (sprint_tap && !ctx.should_stop()) {
        if (multitouch) {
            (void)joy.push(-VirtualJoystick::kPi * 0.5, mag);
            (void)joy.begin_sprint_hold("sprint_button", 0.04, false);
            sleep_interruptible(ctx, 0.03);
        } else {
            (void)joy.begin_sprint_hold("sprint_button", 0.04, false);
            sleep_interruptible(ctx, kCalibSprintTapSettleS);
        }
    }

    const double move_start_s = (sprint_tap && !multitouch && ctx.clock) ? ctx.clock->now_s() : hold_start_s;
    double nominal_s = 0.0;
    bool stalled = false;
    while (nominal_s + 1e-4 < duration_s && !ctx.should_stop()) {
        const double rem = multitouch && ctx.clock
                               ? std::max(0.0, duration_s - std::max(nominal_s, ctx.clock->now_s() - move_start_s))
                               : (duration_s - nominal_s);
        if (rem <= 1e-4) break;
        const double dt = std::min(0.25, rem);
        const bool release_now = (rem <= 0.25 + 1e-4);
        (void)joy.step_move(-VirtualJoystick::kPi * 0.5, mag, dt, release_now);
        nominal_s += dt;
        if (release_now || ctx.should_stop()) break;
        auto cur_cap = ctx.frames->capture();
        if (prev_cap.ok() && !prev_cap.value.empty() && cur_cap.ok() && !cur_cap.value.empty()) {
            const auto obs = vo.estimate(prev_cap.value.view(), cur_cap.value.view());
            if (stall.update(true, obs)) {
                stalled = true;
                break;
            }
        }
        prev_cap = std::move(cur_cap);
    }
    joy.release_all();
    const double hold_end_s = ctx.clock ? ctx.clock->now_s() : move_start_s;
    // 多点触控下摇杆在 capture+VO 期间保持按下，精确到松杆时刻取挂钟与名义时长较大值，
    // 并扣除起步死区（步行 0.195s / 疾跑 0.095s）以得到真实稳态移速，避免短段标定系统性偏低。
    if (multitouch && ctx.clock && hold_end_s > move_start_s) {
        const double raw_el = std::clamp(std::max(nominal_s, hold_end_s - move_start_s), nominal_s, duration_s + 1.5);
        const double deadtime = sprint_tap ? 0.095 : 0.195;
        out_elapsed_s = std::max(0.25, raw_el - deadtime);
    } else {
        out_elapsed_s = nominal_s;
    }
    // 松开摇杆后停稳等待角色惯性收脚，再开 M 图读取坐标以消除滑行误差。
    if (!ctx.should_stop()) {
        sleep_interruptible(ctx, kCalibStopSettleS);
    }
    return stalled;
}

std::optional<PlayerArrowHit> probe_calib_pose(TaskContext& ctx,
                                               const IslandMeta& meta,
                                               const Pose2D& pred,
                                               const CalibrationData& calib,
                                               bool assume_min_zoom,
                                               double grace_s,
                                               const ImageView& pano_bgr) {
    return reprobe_player_on_map(ctx, meta, pred, calib, assume_min_zoom, grace_s, nullptr, pano_bgr);
}

} // namespace

// 固定网格蛇形拖扫（fixed_grid 回退与 1x1 快速单帧路径）。
Result<SweepCaptureResult> capture_fixed_serpentine_tiles(TaskContext& ctx,
                                                          int cols,
                                                          int rows,
                                                          double overlap_ratio,
                                                          double foot_offset_px,
                                                          std::string& io_self_name) {
    cols = std::clamp(cols, 1, kMaxAdaptiveCols);
    rows = std::clamp(rows, 1, kMaxAdaptiveRows);
    const double overlap = std::clamp(overlap_ratio, 0.35, 0.80);

    auto first = ctx.frames->capture();
    if (!first.ok() || first.value.empty()) {
        return Result<SweepCaptureResult>::failure("抓拍大地图中心帧失败");
    }

    SweepCaptureResult out{};
    out.center_frame = first.value;
    out.eff_rows = rows;
    out.eff_cols = cols;
    out.south_stop_reason = "fixed_grid";

    const int fw = out.center_frame.width();
    const int fh = out.center_frame.height();
    const Rect vp_roi = viewport_roi_for_border(fw, fh);
    const int band_px = adaptive_band_px_for_frame(fh);
    const auto name_cb = make_name_ocr_cb(ctx);
    const auto full_cb = make_full_ocr_cb(ctx);

    if (cols == 1 && rows == 1) {
        const auto ahit = detect_player_for_mask(out.center_frame.view(), name_cb, full_cb,
                                                 io_self_name, foot_offset_px);
        out.tiles.push_back({out.center_frame, 0, 0, player_mask_from_hit(ahit, fw, fh)});
        out.border_ratios = compute_outer_border_land_ratios(out.tiles, band_px, vp_roi);
        return Result<SweepCaptureResult>::success(std::move(out));
    }

    // 按实际地图裁剪视口 vp_roi 收紧步幅（保留 >= 55~62% 重叠抗球面边缘拉伸），全程无惯性拖动。
    const double eff_step_ratio = std::clamp((1.0 - overlap) * 0.90, 0.16, 0.56);
    const int step_x = std::clamp(static_cast<int>(std::lround(vp_roi.w * eff_step_ratio * 0.5)),
                                  20, std::max(20, vp_roi.w * 19 / 100));
    const int step_y = std::clamp(static_cast<int>(std::lround(vp_roi.h * eff_step_ratio * 0.5)),
                                  16, std::max(16, vp_roi.h * 20 / 100));
    const int cx = vp_roi.x + vp_roi.w / 2;
    const int cy = vp_roi.y + vp_roi.h / 2;
    const int min_x = std::min(cx, vp_roi.x + 8);
    const int max_x = std::max(cx, vp_roi.right() - 8);
    const int min_y = std::min(cy, vp_roi.y + 8);
    const int max_y = std::max(cy, vp_roi.bottom() - 8);

    auto pan_delta = [&](int dc, int dr) {
        while (dc != 0 && !ctx.should_stop()) {
            const int s = (dc > 0) ? 1 : -1;
            const int x0 = std::clamp(cx + s * step_x, min_x, max_x);
            const int x1 = std::clamp(cx - s * step_x, min_x, max_x);
            swipe_map_no_inertia(ctx, x0, cy, x1, cy, 280);
            sleep_interruptible(ctx, 0.28);
            dc -= s;
        }
        while (dr != 0 && !ctx.should_stop()) {
            const int s = (dr > 0) ? 1 : -1;
            const int y0 = std::clamp(cy + s * step_y, min_y, max_y);
            const int y1 = std::clamp(cy - s * step_y, min_y, max_y);
            swipe_map_no_inertia(ctx, cx, y0, cx, y1, 280);
            sleep_interruptible(ctx, 0.28);
            dr -= s;
        }
    };

    int cur_c = cols / 2;
    int cur_r = rows / 2;
    pan_delta(0 - cur_c, 0 - cur_r);
    cur_c = 0;
    cur_r = 0;

    out.tiles.reserve(static_cast<std::size_t>(cols * rows));
    for (int r = 0; r < rows && !ctx.should_stop(); ++r) {
        const bool rev = (r % 2) != 0;
        for (int step_i = 0; step_i < cols && !ctx.should_stop(); ++step_i) {
            const int c = rev ? (cols - 1 - step_i) : step_i;
            pan_delta(c - cur_c, r - cur_r);
            cur_c = c;
            cur_r = r;

            auto cap = ctx.frames->capture();
            if (!cap.ok() || cap.value.empty()) {
                return Result<SweepCaptureResult>::failure("蛇形扫图截屏失败");
            }
            const auto ahit = detect_player_for_mask(cap.value.view(), name_cb, full_cb,
                                                     io_self_name, foot_offset_px);
            out.tiles.push_back({std::move(cap.value), c, r, player_mask_from_hit(ahit, fw, fh)});
        }
    }
    if (ctx.should_stop()) {
        return Result<SweepCaptureResult>::failure("任务已停止");
    }
    out.border_ratios = compute_outer_border_land_ratios(out.tiles, band_px, vp_roi);
    return Result<SweepCaptureResult>::success(std::move(out));
}

// 四边见海自适应全岛蛇形扫图（上限 12x10）：
// 含东侧先外扩防阶梯缺口、球面边角触底回中段列 mid_c 重试与 1 行北侧回滑兜底。
Result<SweepCaptureResult> capture_adaptive_ocean_tiles(TaskContext& ctx,
                                                        int base_cols,
                                                        int base_rows,
                                                        double overlap_ratio,
                                                        double foot_offset_px,
                                                        std::string& io_self_name) {
    if (base_cols <= 1 && base_rows <= 1) {
        return capture_fixed_serpentine_tiles(ctx, 1, 1, overlap_ratio, foot_offset_px, io_self_name);
    }

    const int b_cols = std::clamp(base_cols, 1, kMaxAdaptiveCols);
    const int b_rows = std::clamp(base_rows, 1, kMaxAdaptiveRows);
    const double overlap = std::clamp(overlap_ratio, 0.35, 0.80);

    auto first = ctx.frames->capture();
    if (!first.ok() || first.value.empty()) {
        return Result<SweepCaptureResult>::failure("抓拍大地图中心帧失败");
    }

    SweepCaptureResult out{};
    out.center_frame = first.value;

    const int fw = out.center_frame.width();
    const int fh = out.center_frame.height();
    const Rect vp_roi = viewport_roi_for_border(fw, fh);
    const int band_px = adaptive_band_px_for_frame(fh);
    const auto name_cb = make_name_ocr_cb(ctx);
    const auto full_cb = make_full_ocr_cb(ctx);

    // 围绕裁剪视口中心收紧步幅（保留 >= 55~62% 重叠抗球面边缘拉伸；720p 下 H<=426px, V<=160px, big_V<=175px）。
    const double step_ratio = std::clamp((1.0 - overlap) * 0.90, 0.16, 0.56);
    const int half_h = std::clamp(static_cast<int>(std::lround(vp_roi.w * step_ratio * 0.5)),
                                  32, std::max(32, vp_roi.w * 19 / 100));
    const int half_v = std::clamp(static_cast<int>(std::lround(vp_roi.h * step_ratio * 0.5)),
                                  24, std::max(24, vp_roi.h * 20 / 100));
    const int big_hv = std::clamp(half_v + std::max(8, static_cast<int>(std::lround(10.0 * fh / 720.0))),
                                  half_v, std::max(half_v, vp_roi.h * 22 / 100));
    const int cx = vp_roi.x + vp_roi.w / 2;
    const int cy = vp_roi.y + vp_roi.h / 2;
    const int min_x = std::min(cx, vp_roi.x + 8);
    const int max_x = std::max(cx, vp_roi.right() - 8);
    const int min_y = std::min(cy, vp_roi.y + 8);
    const int max_y = std::max(cy, vp_roi.bottom() - 8);

    auto swipe_dir = [&](int dr, int dc, int hv_px, bool record_step) {
        const int dur = record_step ? 320 : 280;
        const double settle = record_step ? 0.28 : 0.22;
        if (dc > 0) {
            swipe_map_no_inertia(ctx,
                                 std::clamp(cx + half_h, min_x, max_x), cy,
                                 std::clamp(cx - half_h, min_x, max_x), cy, dur);
        } else if (dc < 0) {
            swipe_map_no_inertia(ctx,
                                 std::clamp(cx - half_h, min_x, max_x), cy,
                                 std::clamp(cx + half_h, min_x, max_x), cy, dur);
        } else if (dr > 0) {
            swipe_map_no_inertia(ctx,
                                 cx, std::clamp(cy + hv_px, min_y, max_y),
                                 cx, std::clamp(cy - hv_px, min_y, max_y), dur);
        } else {
            swipe_map_no_inertia(ctx,
                                 cx, std::clamp(cy - hv_px, min_y, max_y),
                                 cx, std::clamp(cy + hv_px, min_y, max_y), dur);
        }
        sleep_interruptible(ctx, settle);
    };

    // 基于中心帧（及后续新帧）执行暖黄昏色温门控，确保日间绿草岛绝不误停扫、黄昏外圈纯海瓦片可准确停扫。
    bool island_is_sunset = is_warm_sunset_map_scene(out.center_frame.subview(vp_roi));
    auto tile_border_land = [&](const Image& frame, int side) -> double {
        const ImageView vp = frame.subview(vp_roi);
        if (!island_is_sunset && is_warm_sunset_map_scene(vp)) {
            island_is_sunset = true;
        }
        return border_land_ratio(vp, side, band_px, std::optional<bool>(island_is_sunset));
    };

    // 先从初始居中视野锚定至西北角（最多各推 b_cols/2 + 1、b_rows/2 + 1 步，见海或触顶/左即停）。
    Image cur = out.center_frame;
    for (int s = 0; s < std::max(1, b_cols / 2 + 1) && !ctx.should_stop(); ++s) {
        if (tile_border_land(cur, /*side=W*/ 2) < kAdaptiveLandThresh) break;
        swipe_dir(0, -1, half_v, false);
        auto cap = ctx.frames->capture();
        if (!cap.ok() || cap.value.empty() || is_strip_unchanged(cur.view(), cap.value.view(), vp_roi)) break;
        cur = std::move(cap.value);
    }
    for (int s = 0; s < std::max(1, b_rows / 2 + 1) && !ctx.should_stop(); ++s) {
        if (tile_border_land(cur, /*side=N*/ 0) < kAdaptiveLandThresh) break;
        swipe_dir(-1, 0, half_v, false);
        auto cap = ctx.frames->capture();
        if (!cap.ok() || cap.value.empty() || is_strip_unchanged(cur.view(), cap.value.view(), vp_roi)) break;
        cur = std::move(cap.value);
    }
    if (ctx.should_stop()) {
        return Result<SweepCaptureResult>::failure("任务已停止");
    }

    int cur_r = 0, cur_c = 0;
    int min_c = 0, max_c = 0;
    int min_r = 0, max_r = 0;
    std::map<std::pair<int, int>, std::size_t> captured;
    auto record_tile = [&](const Image& img, int r, int c) {
        if (captured.count({r, c}) != 0) return;
        const auto ahit = detect_player_for_mask(img.view(), name_cb, full_cb,
                                                 io_self_name, foot_offset_px);
        const std::size_t tidx = out.tiles.size();
        captured[{r, c}] = tidx;
        out.tiles.push_back({img, c, r, player_mask_from_hit(ahit, fw, fh)});
        if (ahit.has_value()) {
            // 优先保留最靠近画面中心且置信度最高的瓦片玩家命中，供角色在南岸/画外时也能触发三速自动标定。
            const double cx_f = fw * 0.5;
            const double cy_f = fh * 0.44;
            const double d_new = std::hypot(ahit->foot_px.x - cx_f, ahit->foot_px.y - cy_f);
            bool take = !out.player_tile_hit.has_value();
            if (!take) {
                const double d_old = std::hypot(out.player_tile_hit->foot_px.x - cx_f,
                                                out.player_tile_hit->foot_px.y - cy_f);
                take = (d_new + 24.0 < d_old) ||
                       (std::abs(d_new - d_old) <= 24.0 && ahit->confidence > out.player_tile_hit->confidence);
            }
            if (take) {
                out.player_tile_idx = tidx;
                out.player_tile_hit = ahit;
            }
        }
        min_c = std::min(min_c, c);
        max_c = std::max(max_c, c);
        min_r = std::min(min_r, r);
        max_r = std::max(max_r, r);
        if (!(r >= 0 && r < b_rows && c >= 0 && c < b_cols)) ++out.expanded_tiles;
    };
    record_tile(cur, 0, 0);

    bool aborted = false;
    auto move_step = [&](int dr, int dc, bool record, int hv_override = -1) -> bool {
        if (ctx.should_stop()) {
            aborted = true;
            return false;
        }
        const int hv = (hv_override > 0) ? hv_override : half_v;
        swipe_dir(dr, dc, hv, record);
        auto cap = ctx.frames->capture();
        if (!cap.ok() || cap.value.empty()) {
            aborted = true;
            return false;
        }
        if (is_strip_unchanged(cur.view(), cap.value.view(), vp_roi)) {
            return false;
        }
        cur = std::move(cap.value);
        cur_r += dr;
        cur_c += dc;
        if (record) record_tile(cur, cur_r, cur_c);
        return true;
    };

    auto walk_to_col = [&](int target_c, bool record_new) -> bool {
        while (cur_c != target_c && !aborted) {
            const int sc = (target_c > cur_c) ? 1 : -1;
            const bool rec = record_new && (captured.count({cur_r, cur_c + sc}) == 0);
            bool moved = move_step(0, sc, rec);
            if (aborted) return false;
            if (!moved) {
                const int side = (sc > 0) ? 3 : 2; // 3=E, 2=W
                if (tile_border_land(cur, side) >= kAdaptiveLandThresh) {
                    moved = move_step(0, sc, rec);
                    if (aborted) return false;
                }
                if (!moved) return false;
            }
        }
        return !aborted;
    };

    auto extend_side = [&](int dc) {
        const int side = (dc > 0) ? 3 : 2;
        while (!aborted && !ctx.should_stop()) {
            const int nxt_c = cur_c + dc;
            if ((nxt_c < min_c || nxt_c > max_c) && (max_c - min_c + 1) >= kMaxAdaptiveCols) break;
            if (tile_border_land(cur, side) < kAdaptiveLandThresh) break;
            const bool rec = (captured.count({cur_r, nxt_c}) == 0);
            if (!move_step(0, dc, rec)) break;
        }
    };

    auto sweep_row = [&](bool prefer_east, bool skip_init_west) {
        const int lo_c = min_c;
        const int hi_c = std::max(max_c, b_cols - 1);
        if (cur_c <= lo_c) {
            if (!skip_init_west) extend_side(-1);
            if (!aborted && walk_to_col(hi_c, true)) extend_side(1);
        } else if (cur_c >= hi_c) {
            // 岛屿中段宽于北端时先向东扩扫至见海再折返向西，彻底消除东北阶梯缺口。
            extend_side(1);
            if (!aborted && walk_to_col(lo_c, true)) extend_side(-1);
        } else {
            const int d_west = cur_c - lo_c;
            const int d_east = hi_c - cur_c;
            const bool first_east = (d_west == d_east) ? prefer_east : (d_east < d_west);
            const int near_c = first_east ? hi_c : lo_c;
            const int far_c = first_east ? lo_c : hi_c;
            const int near_dc = first_east ? 1 : -1;
            const int far_dc = first_east ? -1 : 1;
            if (!aborted && walk_to_col(near_c, true)) extend_side(near_dc);
            if (!aborted && walk_to_col(far_c, true)) extend_side(far_dc);
        }
    };

    out.south_stop_reason = "ocean_reached";
    while (!aborted && !ctx.should_stop()) {
        sweep_row((cur_r % 2) == 0, cur_r == 0);
        if (aborted || ctx.should_stop()) {
            out.south_stop_reason = "aborted";
            break;
        }

        std::vector<std::pair<int, double>> row_items;
        bool has_south_land = false;
        for (const auto& [rc, idx] : captured) {
            if (rc.first != cur_r) continue;
            const double rv = tile_border_land(out.tiles[idx].bgr, /*side=S*/ 1);
            row_items.push_back({rc.second, rv});
            if (rv >= kAdaptiveLandThresh) has_south_land = true;
        }

        const bool in_base = (cur_r + 1) < b_rows;
        const int total_rows = max_r - min_r + 1;
        if (!in_base) {
            if (!has_south_land) {
                out.south_stop_reason = "ocean_reached";
                break;
            }
            if (total_rows >= kMaxAdaptiveRows) {
                out.south_stop_reason = "max_rows_limit";
                break;
            }
        }

        bool moved_s = move_step(1, 0, true);
        if (aborted) {
            out.south_stop_reason = "aborted";
            break;
        }
        if (!moved_s) {
            // 球面边角触底防早停：若同行中段底边仍见陆地 (>=0.14)，先横移至最靠近 mid_c 的列再尝试南移。
            double mid_c = static_cast<double>(cur_c);
            if (!row_items.empty()) {
                int lo = row_items.front().first, hi = row_items.front().first;
                for (const auto& it : row_items) {
                    lo = std::min(lo, it.first);
                    hi = std::max(hi, it.first);
                }
                mid_c = 0.5 * static_cast<double>(lo + hi);
            }
            std::optional<int> retry_c;
            for (const auto& [c, rv] : row_items) {
                if (c == cur_c || rv < kAdaptiveCornerRetryThresh) continue;
                if (!retry_c.has_value() || std::abs(c - mid_c) < std::abs(*retry_c - mid_c)) {
                    retry_c = c;
                }
            }
            if (retry_c.has_value()) {
                const int orig_c = cur_c;
                (void)walk_to_col(*retry_c, false);
                if (!aborted && cur_c != orig_c) {
                    moved_s = move_step(1, 0, true);
                    if (!aborted && !moved_s && big_hv > half_v) {
                        moved_s = move_step(1, 0, true, big_hv);
                    }
                }
            } else {
                bool cur_has_land = false;
                for (const auto& [c, rv] : row_items) {
                    if (c == cur_c && rv >= kAdaptiveCornerRetryThresh) cur_has_land = true;
                }
                if (cur_has_land && big_hv > half_v) {
                    moved_s = move_step(1, 0, true, big_hv);
                }
            }
            if (!moved_s) {
                out.south_stop_reason = has_south_land ? "physical_edge" : "ocean_reached";
                break;
            }
        }
    }

    // 北侧 1 行回滑兜底：若最北行顶边仍见陆地且未达 max_rows，回推至最北行后向上再试 1 行。
    bool top_trunc = false;
    for (const auto& [rc, idx] : captured) {
        if (rc.first == min_r &&
            tile_border_land(out.tiles[idx].bgr, /*side=N*/ 0) >= kAdaptiveLandThresh) {
            top_trunc = true;
            break;
        }
    }
    if (!aborted && !ctx.should_stop() && top_trunc && (max_r - min_r + 1) < kMaxAdaptiveRows) {
        bool back_ok = true;
        while (cur_r > min_r && !ctx.should_stop()) {
            const Image prev_cur = cur;
            swipe_dir(-1, 0, half_v, false);
            auto cap = ctx.frames->capture();
            if (!cap.ok() || cap.value.empty()) {
                back_ok = false;
                break;
            }
            cur = std::move(cap.value);
            --cur_r;
            if (is_strip_unchanged(prev_cur.view(), cur.view(), vp_roi) ||
                is_strip_unchanged(out.tiles.front().bgr.view(), cur.view(), vp_roi)) {
                break;
            }
        }
        if (back_ok && move_step(-1, 0, true)) {
            sweep_row(cur_c <= min_c, false);
        }
    }

    if (ctx.should_stop()) {
        return Result<SweepCaptureResult>::failure("任务已停止");
    }

    // 统一归零 grid_row / grid_col 下标以适配下游拼接器。
    for (auto& t : out.tiles) {
        t.grid_col -= min_c;
        t.grid_row -= min_r;
    }
    out.eff_rows = max_r - min_r + 1;
    out.eff_cols = max_c - min_c + 1;
    out.border_ratios = compute_outer_border_land_ratios(out.tiles, band_px, vp_roi);
    return Result<SweepCaptureResult>::success(std::move(out));
}

struct FlatGridHpFeature {
    int w = 0;
    int h = 0;
    std::vector<float> f1;
    int w2 = 0;
    int h2 = 0;
    std::vector<float> f2;
    bool valid() const {
        return w >= 64 && h >= 48 && w2 >= 32 && h2 >= 24 &&
               f1.size() == static_cast<std::size_t>(w * h) &&
               f2.size() == static_cast<std::size_t>(w2 * h2);
    }
};

// 高通无 HUD 特征图（避开左缩放条、右标题栏及底左「友邻/设施/房屋」页签 y>=0.634）：
// 先将原始亮度+绿色色度图下采样到 2x，再分别在 2x（9x9 盒滤）与 1x（15x15 盒滤）上做高通，
// 既彻底抹除屏幕空间暗角/光照渐变，又避免对零均值高通图做低通下采样导致 1px 绿网信号抵消。
Rect compute_flat_grid_inner_roi(int fw, int fh, const Rect& safe_crop) {
    const int inner_x0 = std::max(safe_crop.x + 12, static_cast<int>(std::lround(fw * 0.090)));
    const int inner_x1 = std::min(safe_crop.right() - 12, static_cast<int>(std::lround(fw * 0.875)));
    const int inner_y0 = std::max(safe_crop.y + 10, static_cast<int>(std::lround(fh * 0.115)));
    const int inner_y1 = std::min(safe_crop.bottom() - 10, static_cast<int>(std::lround(fh * 0.610)));
    return Rect{inner_x0, inner_y0, std::max(0, inner_x1 - inner_x0),
                std::max(0, inner_y1 - inner_y0)}
        .clamped(fw, fh);
}

void compute_box_highpass(const std::vector<float>& raw, int w, int h, int rad, std::vector<float>& out_hp) {
    const std::size_t n = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    std::vector<float> tmp(n, 0.0f);
    std::vector<float> pref(static_cast<std::size_t>(std::max(w, h) + 1), 0.0f);
    for (int y = 0; y < h; ++y) {
        const float* rr = raw.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        float* tr = tmp.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        pref[0] = 0.0f;
        for (int x = 0; x < w; ++x) pref[static_cast<std::size_t>(x + 1)] = pref[static_cast<std::size_t>(x)] + rr[x];
        for (int x = 0; x < w; ++x) {
            const int x0 = std::max(0, x - rad);
            const int x1 = std::min(w - 1, x + rad);
            tr[x] = (pref[static_cast<std::size_t>(x1 + 1)] - pref[static_cast<std::size_t>(x0)]) /
                    static_cast<float>(x1 - x0 + 1);
        }
    }
    out_hp.assign(n, 0.0f);
    for (int x = 0; x < w; ++x) {
        pref[0] = 0.0f;
        for (int y = 0; y < h; ++y) {
            pref[static_cast<std::size_t>(y + 1)] =
                pref[static_cast<std::size_t>(y)] + tmp[static_cast<std::size_t>(y * w + x)];
        }
        for (int y = 0; y < h; ++y) {
            const int y0 = std::max(0, y - rad);
            const int y1 = std::min(h - 1, y + rad);
            const float blur_v =
                (pref[static_cast<std::size_t>(y1 + 1)] - pref[static_cast<std::size_t>(y0)]) /
                static_cast<float>(y1 - y0 + 1);
            const std::size_t idx = static_cast<std::size_t>(y * w + x);
            out_hp[idx] = raw[idx] - blur_v;
        }
    }
}

FlatGridHpFeature make_flat_grid_hp_feature(const ImageView& frame_full, const Rect& inner_roi) {
    FlatGridHpFeature out_f{};
    if (frame_full.empty() || inner_roi.w < 64 || inner_roi.h < 48 ||
        inner_roi.right() > frame_full.width() || inner_roi.bottom() > frame_full.height()) {
        return out_f;
    }
    const int iw = inner_roi.w;
    const int ih = inner_roi.h;
    const std::size_t n1 = static_cast<std::size_t>(iw) * static_cast<std::size_t>(ih);
    std::vector<float> raw1(n1, 0.0f);
    const int ch = frame_full.channels();
    for (int y = 0; y < ih; ++y) {
        const std::uint8_t* src = frame_full.row(inner_roi.y + y) + inner_roi.x * ch;
        float* dst = raw1.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(iw);
        if (ch >= 3) {
            for (int x = 0; x < iw; ++x) {
                const float b = static_cast<float>(src[x * ch + 0]);
                const float g = static_cast<float>(src[x * ch + 1]);
                const float r = static_cast<float>(src[x * ch + 2]);
                const float gray = 0.114f * b + 0.587f * g + 0.299f * r;
                const float chroma = g - 0.5f * (r + b);
                dst[x] = gray + 1.2f * chroma;
            }
        } else {
            for (int x = 0; x < iw; ++x) dst[x] = static_cast<float>(src[x]);
        }
    }
    const int w2 = iw / 2;
    const int h2 = ih / 2;
    std::vector<float> raw2(static_cast<std::size_t>(w2) * static_cast<std::size_t>(h2), 0.0f);
    for (int y = 0; y < h2; ++y) {
        const float* r0 = raw1.data() + static_cast<std::size_t>((y * 2) * iw);
        const float* r1 = raw1.data() + static_cast<std::size_t>((y * 2 + 1) * iw);
        float* dr = raw2.data() + static_cast<std::size_t>(y * w2);
        for (int x = 0; x < w2; ++x) {
            dr[x] = 0.25f * (r0[x * 2] + r0[x * 2 + 1] + r1[x * 2] + r1[x * 2 + 1]);
        }
    }
    out_f.w = iw;
    out_f.h = ih;
    out_f.w2 = w2;
    out_f.h2 = h2;
    compute_box_highpass(raw1, iw, ih, 7, out_f.f1);
    compute_box_highpass(raw2, w2, h2, 4, out_f.f2);
    return out_f;
}

bool measure_flat_grid_step_translation(const FlatGridHpFeature& prev_hp,
                                        const FlatGridHpFeature& cur_hp,
                                        int dr,
                                        int dc,
                                        double nom_step_x,
                                        double nom_step_y,
                                        double exp_dx,
                                        double exp_dy,
                                        bool allow_partial,
                                        std::optional<double> wall_target_dx,
                                        double& out_dx,
                                        double& out_dy,
                                        double& out_ncc) {
    out_dx = 0.0;
    out_dy = 0.0;
    out_ncc = 0.0;
    if (!prev_hp.valid() || !cur_hp.valid() || prev_hp.w != cur_hp.w || prev_hp.h != cur_hp.h) {
        return false;
    }
    auto zncc_search_f = [&](const std::vector<float>& ref_f,
                             const std::vector<float>& cur_f,
                             int rw,
                             int rh,
                             int tx,
                             int ty,
                             int tw_p,
                             int th_p,
                             int dx_lo,
                             int dx_hi,
                             int dy_lo,
                             int dy_hi,
                             int dx_step,
                             int dy_step,
                             int pix_step,
                             double prior_x,
                             double prior_y,
                             double prior_scale,
                             double prior_weight,
                             int& best_dx,
                             int& best_dy,
                             double& best_sc) -> bool {
        if (tw_p < 16 || th_p < 14) return false;
        double sum_t = 0.0, sum_t2 = 0.0;
        int cnt = 0;
        for (int y = 0; y < th_p; y += pix_step) {
            const float* cr = cur_f.data() + static_cast<std::size_t>((ty + y) * rw);
            for (int x = 0; x < tw_p; x += pix_step) {
                const double v = static_cast<double>(cr[tx + x]);
                sum_t += v;
                sum_t2 += v * v;
                ++cnt;
            }
        }
        if (cnt < 25) return false;
        const double inv_n = 1.0 / static_cast<double>(cnt);
        const double mean_t = sum_t * inv_n;
        const double var_t = sum_t2 - sum_t * mean_t;
        if (var_t <= 0.5 * static_cast<double>(cnt)) return false;
        const double std_t = std::sqrt(var_t);

        best_sc = -1.0;
        double best_rank = -1e9;
        bool found = false;
        for (int dy = dy_lo; dy <= dy_hi; dy += dy_step) {
            const int ry0 = ty + dy;
            if (ry0 < 0 || ry0 + th_p > rh) continue;
            for (int dx = dx_lo; dx <= dx_hi; dx += dx_step) {
                const int rx0 = tx + dx;
                if (rx0 < 0 || rx0 + tw_p > rw) continue;
                double sum_r = 0.0, sum_r2 = 0.0, sum_rt = 0.0;
                for (int y = 0; y < th_p; y += pix_step) {
                    const float* rr = ref_f.data() + static_cast<std::size_t>((ry0 + y) * rw);
                    const float* cr = cur_f.data() + static_cast<std::size_t>((ty + y) * rw);
                    for (int x = 0; x < tw_p; x += pix_step) {
                        const double rv = static_cast<double>(rr[rx0 + x]);
                        const double tv = static_cast<double>(cr[tx + x]);
                        sum_r += rv;
                        sum_r2 += rv * rv;
                        sum_rt += rv * tv;
                    }
                }
                const double var_r = sum_r2 - (sum_r * sum_r) * inv_n;
                if (var_r <= 0.5 * static_cast<double>(cnt)) continue;
                const double cov = sum_rt - (sum_r * sum_t) * inv_n;
                const double sc = cov / (std::sqrt(var_r) * std_t);
                double rank = sc;
                if (prior_weight > 0.0 && prior_scale > 1.0) {
                    const double dist = std::hypot(static_cast<double>(dx) - prior_x,
                                                   static_cast<double>(dy) - prior_y);
                    rank -= prior_weight * std::min(1.5, dist / prior_scale);
                }
                if (rank > best_rank) {
                    best_rank = rank;
                    best_sc = sc;
                    best_dx = dx;
                    best_dy = dy;
                    found = true;
                }
            }
        }
        return found;
    };

    const double max_x_d = std::max(nom_step_x, std::abs(exp_dx)) * 1.22 + 16.0;
    const double max_y_d = std::max(nom_step_y, std::abs(exp_dy)) * 1.25 + 16.0;
    const int max_x = std::min(prev_hp.w - 32, static_cast<int>(std::lround(max_x_d)));
    const int max_y = std::min(prev_hp.h - 24, static_cast<int>(std::lround(max_y_d)));
    const int min_x = allow_partial ? 10 : std::max(10, static_cast<int>(std::lround(std::abs(exp_dx) * 0.62)));
    const int min_y = allow_partial ? 10 : std::max(10, static_cast<int>(std::lround(std::abs(exp_dy) * 0.62)));

    int dx_lo1 = -20, dx_hi1 = 20, dy_lo1 = -20, dy_hi1 = 20;
    double prior_x1 = exp_dx;
    double prior_y1 = exp_dy;
    if (wall_target_dx.has_value() && dc != 0) {
        const int wt = static_cast<int>(std::lround(*wall_target_dx));
        if (dc > 0) {
            dx_lo1 = std::max(10, wt - 96);
            dx_hi1 = std::min(max_x, std::max(dx_lo1 + 24, wt + 96));
        } else {
            dx_hi1 = std::min(-10, wt + 96);
            dx_lo1 = std::max(-max_x, std::min(dx_hi1 - 24, wt - 96));
        }
        prior_x1 = *wall_target_dx;
        prior_y1 = 0.0;
    } else {
        if (dc > 0) {
            dx_lo1 = std::min(min_x, max_x - 16);
            dx_hi1 = max_x;
        } else if (dc < 0) {
            dx_lo1 = -max_x;
            dx_hi1 = -std::min(min_x, max_x - 16);
        }
        if (dr < 0) {
            dy_lo1 = -max_y;
            dy_hi1 = -std::min(min_y, max_y - 12);
        } else if (dr > 0) {
            dy_lo1 = std::min(min_y, max_y - 12);
            dy_hi1 = max_y;
        }
    }

    const int dx_lo2 = static_cast<int>(std::floor(dx_lo1 * 0.5));
    const int dx_hi2 = static_cast<int>(std::ceil(dx_hi1 * 0.5));
    const int dy_lo2 = static_cast<int>(std::floor(dy_lo1 * 0.5));
    const int dy_hi2 = static_cast<int>(std::ceil(dy_hi1 * 0.5));

    const int pad_l2 = std::max(0, -dx_lo2) + 2;
    const int pad_r2 = std::max(0, dx_hi2) + 2;
    const int pad_t2 = std::max(0, -dy_lo2) + 2;
    const int pad_b2 = std::max(0, dy_hi2) + 2;
    const int tx2 = std::clamp(pad_l2, 0, std::max(0, prev_hp.w2 - 20));
    const int ty2 = std::clamp(pad_t2, 0, std::max(0, prev_hp.h2 - 16));
    const int tw2 = std::max(18, prev_hp.w2 - tx2 - pad_r2);
    const int th2 = std::max(16, prev_hp.h2 - ty2 - pad_b2);
    if (tx2 + tw2 > prev_hp.w2 || ty2 + th2 > prev_hp.h2) return false;

    // 2x 高通主搜：沿主轴步进 1px（绝不跨过 1px 绿网细峰）、垂直副轴步进 2px、像素步进 2px，
    // 兼顾毫秒级耗时与完整保留高通绿网边缘，随后在 2x/1x 全像素精化到单像素。
    int bdx2 = 0, bdy2 = 0;
    double sc2_coarse = 0.0;
    const int main_dx_step = (dc != 0) ? 1 : 2;
    const int main_dy_step = (dr != 0) ? 1 : 2;
    const double pscale2 = std::max(16.0, (dc != 0 ? nom_step_x : nom_step_y) * 0.5);
    if (!zncc_search_f(prev_hp.f2, cur_hp.f2, prev_hp.w2, prev_hp.h2,
                       tx2, ty2, tw2, th2,
                       dx_lo2, dx_hi2, dy_lo2, dy_hi2,
                       main_dx_step, main_dy_step, /*pix_step=*/2,
                       prior_x1 * 0.5, prior_y1 * 0.5, pscale2, 0.05,
                       bdx2, bdy2, sc2_coarse) ||
        sc2_coarse < 0.22) {
        return false;
    }

    int rdx2 = bdx2;
    int rdy2 = bdy2;
    double sc2 = sc2_coarse;
    if (!zncc_search_f(prev_hp.f2, cur_hp.f2, prev_hp.w2, prev_hp.h2,
                       tx2, ty2, tw2, th2,
                       std::max(dx_lo2, bdx2 - 3), std::min(dx_hi2, bdx2 + 3),
                       std::max(dy_lo2, bdy2 - 3), std::min(dy_hi2, bdy2 + 3),
                       1, 1, /*pix_step=*/1,
                       0.0, 0.0, 1.0, 0.0, rdx2, rdy2, sc2) ||
        sc2 < 0.25) {
        return false;
    }

    const int tx1 = tx2 * 2;
    const int ty1 = ty2 * 2;
    const int tw1 = std::min(tw2 * 2, prev_hp.w - tx1);
    const int th1 = std::min(th2 * 2, prev_hp.h - ty1);
    int fdx1 = rdx2 * 2;
    int fdy1 = rdy2 * 2;
    double fsc1 = sc2;
    if (zncc_search_f(prev_hp.f1, cur_hp.f1, prev_hp.w, prev_hp.h,
                      tx1, ty1, tw1, th1,
                      std::max(dx_lo1, fdx1 - 3), std::min(dx_hi1, fdx1 + 3),
                      std::max(dy_lo1, fdy1 - 3), std::min(dy_hi1, fdy1 + 3),
                      1, 1, /*pix_step=*/1,
                      0.0, 0.0, 1.0, 0.0, fdx1, fdy1, fsc1) &&
        fsc1 >= 0.28) {
        out_dx = static_cast<double>(fdx1);
        out_dy = static_cast<double>(fdy1);
        out_ncc = fsc1;
        return true;
    }
    out_dx = static_cast<double>(rdx2 * 2);
    out_dy = static_cast<double>(rdy2 * 2);
    out_ncc = sc2;
    return sc2 >= 0.28;
}

// PR #54 / BPP Tier-A 最大放大 '+' 网格全边界无残缺逐格扫图：
// 严格对齐 BetterPetitPlanet MapScannerService::RunLiveScanAsync：
// 1) 严禁凭单帧海湾水占比提前停扫（否则遇海湾/半岛凹陷会漏扫整片外侧区块，导致上下左右残缺）；
// 2) 先向南持续拖动直至连续 2 次停滞确认触达 M 图南物理边界，再向西连续 2 次停滞确认西物理边界；
// 3) 从真实西南角 (SW) 起步按偶数行向东、奇数行向西逐格拖动至东/西物理边界（连续 2 次停滞确认），行尾向北推进一行直至北物理边界。
Result<SweepCaptureResult> capture_flat_grid_serpentine_tiles(TaskContext& ctx,
                                                              int max_cols,
                                                              int max_rows,
                                                              double foot_offset_px,
                                                              std::string& io_self_name) {
    max_cols = std::clamp(max_cols, 2, 26);
    max_rows = std::clamp(max_rows, 2, 24);

    auto first = ctx.frames->capture();
    if (!first.ok() || first.value.empty()) {
        return Result<SweepCaptureResult>::failure("抓拍大地图初始帧失败");
    }

    SweepCaptureResult out{};
    out.center_frame = first.value;
    out.south_stop_reason = "flat_grid_sw_full_boundary";

    const int fw = out.center_frame.width();
    const int fh = out.center_frame.height();
    const FlatGridCropSpec crop_spec{};
    const Rect safe_crop = crop_spec.resolve_crop(out.center_frame.view());
    const int band_px = adaptive_band_px_for_frame(fh);
    const auto name_cb = make_name_ocr_cb(ctx);
    const auto full_cb = make_full_ocr_cb(ctx);

    // 每次仅移动约 1 个区块（水平 ~1.0 区块 / 约 76% 高重叠、垂直 ~0.68 区块 / 约 70% 高重叠），
    // 确保即便跨越大片白雪中心广场每对相邻帧也共享 3+ 个区块的岸线/建筑特征，并逐帧实测记录每块精确画布坐标。
    const int cx = safe_crop.x + safe_crop.w / 2;
    const int cy = safe_crop.y + safe_crop.h / 2;
    const int half_h = std::max(24, static_cast<int>(std::lround(safe_crop.w * 0.135)));
    const int half_v = std::max(20, static_cast<int>(std::lround(safe_crop.h * 0.165)));
    out.nominal_step_x_px = static_cast<double>(2 * half_h);
    out.nominal_step_y_px = static_cast<double>(2 * half_v);
    out.serpentine_sweep = true;

    const Rect inner_roi = compute_flat_grid_inner_roi(fw, fh, safe_crop);

    // 对齐 BPP MapUiInspector::IsStalled：1/8 面积下采样压制海浪/雪花粒子，mean <= 3.0 且 P75 <= 2.0 判为相机触界停滞。
    auto is_flat_stalled = [&](const ImageView& a, const ImageView& b) -> bool {
        if (a.empty() || b.empty() || a.width() != b.width() || a.height() != b.height()) return false;
        const Rect rc = safe_crop.clamped(a.width(), a.height());
        if (rc.w < 16 || rc.h < 16) return is_strip_unchanged(a, b, rc);
        const Image sa = resize(a.subview(rc), std::max(4, rc.w / 8), std::max(4, rc.h / 8), InterpMode::Area);
        const Image sb = resize(b.subview(rc), sa.width(), sa.height(), InterpMode::Area);
        const int ch = std::min(sa.channels(), sb.channels());
        std::vector<int> diffs;
        diffs.reserve(static_cast<std::size_t>(sa.width() * sa.height() * ch));
        long long sum = 0;
        for (int y = 0; y < sa.height(); ++y) {
            const std::uint8_t* ra = sa.row(y);
            const std::uint8_t* rb = sb.row(y);
            for (int x = 0; x < sa.width() * ch; ++x) {
                const int d = std::abs(static_cast<int>(ra[x]) - static_cast<int>(rb[x]));
                diffs.push_back(d);
                sum += d;
            }
        }
        if (diffs.empty()) return false;
        const double mean_d = static_cast<double>(sum) / static_cast<double>(diffs.size());
        if (mean_d > 4.5) return false;
        const std::size_t p75_idx = (diffs.size() * 3u) / 4u;
        std::nth_element(diffs.begin(), diffs.begin() + static_cast<std::ptrdiff_t>(p75_idx), diffs.end());
        // 海浪闪光/落雪粒子可能把均差抬到 3.0~4.5，但触界时 >=75% 降采样像素仍保持 <=1 灰阶。
        return diffs[p75_idx] <= (mean_d <= 3.0 ? 2 : 1);
    };

    // 视角向 dr(+1=南/-1=北), dc(+1=东/-1=西) 移动一步：手指反向无惯性拖动（终点已含 80ms 驻留消惯性）。
    auto pan_cell = [&](int dr, int dc, double scale_mult = 1.0) {
        const int hh = std::max(20, static_cast<int>(std::lround(half_h * scale_mult)));
        const int hv = std::max(18, static_cast<int>(std::lround(half_v * scale_mult)));
        const int x0 = std::clamp(cx + dc * hh, safe_crop.x + 8, safe_crop.right() - 8);
        const int x1 = std::clamp(cx - dc * hh, safe_crop.x + 8, safe_crop.right() - 8);
        const int y0 = std::clamp(cy + dr * hv, safe_crop.y + 8, safe_crop.bottom() - 8);
        const int y1 = std::clamp(cy - dr * hv, safe_crop.y + 8, safe_crop.bottom() - 8);
        swipe_map_no_inertia(ctx, x0, y0, x1, y1, (scale_mult > 1.2) ? 210 : 170);
        sleep_interruptible(ctx, (scale_mult > 1.2) ? 0.14 : 0.11);
    };

    // 1. 归位西南角 (SW)：大步幅 (2.1x) 连续推至南物理边界与西物理边界（连续 2 次停滞确认触底，绝不半途停在海湾）。
    Image cur = out.center_frame;
    {
        int south_stalls = 0;
        for (int i = 0; i < std::max(14, max_rows) && !ctx.should_stop(); ++i) {
            const Image prev = cur;
            pan_cell(+1, 0, 2.1);
            auto cap = ctx.frames->capture();
            if (!cap.ok() || cap.value.empty()) break;
            cur = std::move(cap.value);
            if (is_flat_stalled(prev.view(), cur.view())) {
                if (++south_stalls >= 2) break;
            } else {
                south_stalls = 0;
            }
        }
        int west_stalls = 0;
        for (int i = 0; i < std::max(14, max_cols) && !ctx.should_stop(); ++i) {
            const Image prev = cur;
            pan_cell(0, -1, 2.1);
            auto cap = ctx.frames->capture();
            if (!cap.ok() || cap.value.empty()) break;
            cur = std::move(cap.value);
            if (is_flat_stalled(prev.view(), cur.view())) {
                if (++west_stalls >= 2) break;
            } else {
                west_stalls = 0;
            }
        }
    }

    // 2. 从真实西南角锚点起步蛇形逐行向北逐格拍摄，每步实测并记录精确画布像素坐标，直至北物理止点。
    int cur_c = 0;
    int min_c = 0, max_c = 0;
    int max_south_r = 0;
    double cur_x_px = 0.0;
    double cur_y_px = 0.0;
    std::vector<double> step_x_hist;
    std::vector<double> step_y_hist;
    auto median_step = [](std::vector<double> v, double fb) -> double {
        if (v.empty()) return fb;
        std::sort(v.begin(), v.end());
        return v[v.size() / 2u];
    };
    const FullOcrCallback empty_full_cb{};

    auto record_cell = [&](int r_from_south, int c, const Image& img) {
        // 逐瓦片扫图禁用全屏兜底 OCR（避免在 ~100 张纯海瓦片上各跑一次 1.5s 全屏 PP-OCR 导致扫图耗时 400s+）；
        // 仅在检出橙白箭头候选时局部跑名牌 name_cb，既精准抹除玩家图标又保持毫秒级帧率。
        const auto ahit = detect_player_for_mask(img.view(), name_cb, empty_full_cb, io_self_name, foot_offset_px);
        if (ahit.has_value() &&
            (!out.player_tile_hit.has_value() || ahit->confidence > out.player_tile_hit->confidence)) {
            out.player_tile_idx = out.tiles.size();
            out.player_tile_hit = ahit;
        }
        min_c = std::min(min_c, c);
        max_c = std::max(max_c, c);
        max_south_r = std::max(max_south_r, r_from_south);
        StitchTileInput tile{};
        tile.bgr = img;
        tile.grid_col = c;
        tile.grid_row = r_from_south;
        tile.player_mask_rect = player_mask_from_hit(ahit, fw, fh);
        tile.has_measured_pos = true;
        tile.measured_x_px = cur_x_px;
        tile.measured_y_px = cur_y_px;
        out.tiles.push_back(std::move(tile));
    };

    std::vector<double> west_walls = {0.0}; // SW 归位起点必位于西物理边界
    std::vector<double> east_walls;
    FlatGridHpFeature cur_hp = make_flat_grid_hp_feature(cur.view(), inner_roi);
    const int turn_tile_h = (inner_roi.h >= 48) ? inner_roi.h : safe_crop.h;
    double active_v_scale = 1.0;
    bool row0_reanchored = false;
    bool verify_first_turn = false;

    struct RowTurnTile {
        int tile_id = 0;
        double x_px = 0.0;
        FlatGridHpFeature hp{};
    };
    std::vector<RowTurnTile> prev_row_tiles;

    // PR #1896：基于上下两行独立瓦片对做换行重叠共识校验（_MIN_PEAK=0.31, _TOLERANCE=9.0px, dy > 0.57*h 越界早退）。
    auto evaluate_adjacent_row_turn =
        [&](const std::vector<RowTurnTile>& below_row,
            const std::vector<RowTurnTile>& above_row) -> RowTurnConsensusResult {
        std::vector<std::pair<std::size_t, std::size_t>> raw_pairs;
        if (below_row.empty() || above_row.empty()) {
            return evaluate_row_turn_consensus({}, turn_tile_h);
        }
        // 物理换向角点必检，同时按最近水平坐标配对独立列瓦片（每行至多采 9 对控制开销）。
        raw_pairs.emplace_back(below_row.size() - 1u, std::size_t{0});
        if (below_row.size() >= 2u && above_row.size() >= 2u) {
            raw_pairs.emplace_back(std::size_t{0}, above_row.size() - 1u);
        }
        for (std::size_t ai = 0; ai < above_row.size(); ++ai) {
            std::size_t best_bi = 0;
            double best_dx = std::abs(above_row[ai].x_px - below_row[0].x_px);
            for (std::size_t bi = 1; bi < below_row.size(); ++bi) {
                const double d = std::abs(above_row[ai].x_px - below_row[bi].x_px);
                if (d < best_dx) {
                    best_dx = d;
                    best_bi = bi;
                }
            }
            const bool dup = std::any_of(
                raw_pairs.begin(), raw_pairs.end(),
                [&](const auto& p) { return p.first == best_bi && p.second == ai; });
            if (!dup) {
                raw_pairs.emplace_back(best_bi, ai);
            }
        }
        std::vector<std::pair<std::size_t, std::size_t>> sampled;
        if (raw_pairs.size() <= 9u) {
            sampled = std::move(raw_pairs);
        } else {
            sampled.reserve(9u);
            for (std::size_t t = 0; t < 9u; ++t) {
                const std::size_t idx = (t * (raw_pairs.size() - 1u)) / 8u;
                sampled.push_back(raw_pairs[idx]);
            }
        }

        const double exp_turn_dy = -median_step(step_y_hist, out.nominal_step_y_px * 0.92);
        const double search_nom_y = std::max(out.nominal_step_y_px, static_cast<double>(turn_tile_h) * 0.52);
        std::vector<RowTurnOverlapSample> overlap_samples;
        overlap_samples.reserve(sampled.size());
        for (const auto& [bi, ai] : sampled) {
            double odx = 0.0, ody = 0.0, oncc = 0.0;
            if (measure_flat_grid_step_translation(below_row[bi].hp, above_row[ai].hp,
                                                   /*dr=*/-1, /*dc=*/0,
                                                   out.nominal_step_x_px, search_nom_y,
                                                   0.0, exp_turn_dy,
                                                   /*allow_partial=*/true, std::nullopt,
                                                   odx, ody, oncc)) {
                overlap_samples.push_back(RowTurnOverlapSample{
                    below_row[bi].tile_id, above_row[ai].tile_id, odx, ody, oncc});
            }
        }
        return evaluate_row_turn_consensus(
            overlap_samples, turn_tile_h,
            kRowTurnMinPeak, kRowTurnTolerancePx, kRowTurnMaxDyHeightRatio);
    };

    auto advance_checked = [&](int dr, int dc, Image& io_cur, FlatGridHpFeature& io_hp,
                               FlatGridHpFeature& out_prev_hp, double& out_pre_x, double& out_pre_y,
                               double& out_sdx, double& out_sdy, double& out_sncc, bool& out_measured_ok) -> bool {
        const Image ref = io_cur;
        out_prev_hp = io_hp;
        out_pre_x = cur_x_px;
        out_pre_y = cur_y_px;
        out_sdx = 0.0;
        out_sdy = 0.0;
        out_sncc = 0.0;
        out_measured_ok = false;
        const double pan_scale = (dr != 0 && dc == 0) ? active_v_scale : 1.0;
        for (int attempt = 0; attempt < 2 && !ctx.should_stop(); ++attempt) {
            pan_cell(dr, dc, pan_scale);
            auto cap = ctx.frames->capture();
            if (!cap.ok() || cap.value.empty()) return false;
            io_cur = std::move(cap.value);
            if (!is_flat_stalled(ref.view(), io_cur.view())) {
                io_hp = make_flat_grid_hp_feature(io_cur.view(), inner_roi);
                const double exp_dx = static_cast<double>(dc) * median_step(step_x_hist, out.nominal_step_x_px * 0.92);
                const double exp_dy = static_cast<double>(dr) * median_step(step_y_hist, out.nominal_step_y_px * 0.92);
                const double search_nom_y =
                    (dr != 0 && dc == 0)
                        ? std::max(out.nominal_step_y_px, static_cast<double>(turn_tile_h) * 0.52)
                        : out.nominal_step_y_px;
                // 先按内部满步（>=0.62*exp）测距杜绝纯海 1 区块周期混叠；若下一步撞墙停滞则自动回溯重测撞墙短步。
                if (measure_flat_grid_step_translation(out_prev_hp, io_hp, dr, dc,
                                                       out.nominal_step_x_px, search_nom_y,
                                                       exp_dx, exp_dy,
                                                       /*allow_partial=*/false, std::nullopt,
                                                       out_sdx, out_sdy, out_sncc)) {
                    out_measured_ok = true;
                } else {
                    out_sdx = exp_dx;
                    out_sdy = exp_dy;
                }
                cur_x_px += out_sdx;
                cur_y_px += out_sdy;
                return true;
            }
        }
        return false;
    };

    bool has_last_v = false;
    FlatGridHpFeature last_v_prev_hp{};
    FlatGridHpFeature last_v_cur_hp{};
    double last_v_dy_used = 0.0;
    double last_v_dx_used = 0.0;
    double last_v_ncc = 0.0;
    bool last_v_measured_ok = false;
    std::size_t row_start_tile_idx = 0;

    for (int r_s = 0; r_s < max_rows && !ctx.should_stop(); ++r_s) {
        const int dc = ((r_s % 2) == 0) ? +1 : -1;
        row_start_tile_idx = out.tiles.size();
        std::vector<RowTurnTile> cur_row_tiles;
        record_cell(r_s, cur_c, cur);
        cur_row_tiles.push_back(RowTurnTile{static_cast<int>(out.tiles.size() - 1u), cur_x_px, cur_hp});

        bool has_last_h = false;
        FlatGridHpFeature last_h_prev_hp{};
        double last_h_pre_x = cur_x_px;
        double last_h_pre_y = cur_y_px;
        double last_h_sdx = 0.0;
        double last_h_ncc = 0.0;
        bool last_h_measured_ok = false;
        std::size_t last_h_tile_idx = 0;

        for (int step = 1; step < max_cols && !ctx.should_stop(); ++step) {
            FlatGridHpFeature step_prev_hp{};
            double pre_x = 0.0, pre_y = 0.0, sdx = 0.0, sdy = 0.0, sncc = 0.0;
            bool m_ok = false;
            if (!advance_checked(0, dc, cur, cur_hp, step_prev_hp, pre_x, pre_y, sdx, sdy, sncc, m_ok)) {
                // 下一步撞墙停滞：回溯把刚刚最后一步按「允许撞墙半步 + 已知对侧物理墙坐标先验」精确重测！
                if (has_last_h) {
                    const double exp_dx = static_cast<double>(dc) * median_step(step_x_hist, out.nominal_step_x_px * 0.92);
                    std::optional<double> wall_dx;
                    const double max_w = std::max(out.nominal_step_x_px, std::abs(exp_dx)) * 1.25 + 16.0;
                    if (dc < 0 && !west_walls.empty()) {
                        const double cand = median_step(west_walls, 0.0) - last_h_pre_x;
                        if (cand >= -max_w && cand <= -8.0) wall_dx = cand;
                    } else if (dc > 0 && !east_walls.empty()) {
                        const double cand = median_step(east_walls, last_h_pre_x + exp_dx) - last_h_pre_x;
                        if (cand >= 8.0 && cand <= max_w) wall_dx = cand;
                    }
                    double w_sdx = 0.0, w_sdy = 0.0, w_ncc = 0.0;
                    if (measure_flat_grid_step_translation(last_h_prev_hp, cur_hp, 0, dc,
                                                           out.nominal_step_x_px, out.nominal_step_y_px,
                                                           exp_dx, 0.0,
                                                           /*allow_partial=*/true, wall_dx,
                                                           w_sdx, w_sdy, w_ncc)) {
                        const bool is_short = std::abs(w_sdx) < std::abs(exp_dx) * 0.62;
                        const bool accept = wall_dx.has_value() || !is_short || !last_h_measured_ok ||
                                            (w_ncc >= last_h_ncc + 0.06);
                        if (accept) {
                            cur_x_px = last_h_pre_x + w_sdx;
                            cur_y_px = last_h_pre_y + w_sdy;
                            if (last_h_tile_idx < out.tiles.size()) {
                                out.tiles[last_h_tile_idx].measured_x_px = cur_x_px;
                                out.tiles[last_h_tile_idx].measured_y_px = cur_y_px;
                            }
                            if (!cur_row_tiles.empty()) {
                                cur_row_tiles.back().x_px = cur_x_px;
                            }
                        }
                    } else if (wall_dx.has_value()) {
                        cur_x_px = last_h_pre_x + *wall_dx;
                        cur_y_px = last_h_pre_y;
                        if (last_h_tile_idx < out.tiles.size()) {
                            out.tiles[last_h_tile_idx].measured_x_px = cur_x_px;
                            out.tiles[last_h_tile_idx].measured_y_px = cur_y_px;
                        }
                        if (!cur_row_tiles.empty()) {
                            cur_row_tiles.back().x_px = cur_x_px;
                        }
                    }
                    if (dc > 0) east_walls.push_back(cur_x_px);
                    else west_walls.push_back(cur_x_px);
                }
                break; // 连续 2 次确认抵达东/西物理边界
            }
            // 前一步已被确认是未撞墙内部步，安全纳入中位步距样本。
            if (has_last_h && last_h_measured_ok) {
                step_x_hist.push_back(std::abs(last_h_sdx));
            }
            cur_c += dc;
            record_cell(r_s, cur_c, cur);
            cur_row_tiles.push_back(RowTurnTile{static_cast<int>(out.tiles.size() - 1u), cur_x_px, cur_hp});
            has_last_h = true;
            last_h_prev_hp = std::move(step_prev_hp);
            last_h_pre_x = pre_x;
            last_h_pre_y = pre_y;
            last_h_sdx = sdx;
            last_h_ncc = sncc;
            last_h_measured_ok = m_ok;
            last_h_tile_idx = out.tiles.size() - 1u;
        }

        if (r_s == 0 && cur_row_tiles.size() <= 1u) {
            return Result<SweepCaptureResult>::failure("平面扫描中止：首行未检测到横向位移");
        }
        if (r_s >= 1 && !prev_row_tiles.empty() && !cur_row_tiles.empty()) {
            const RowTurnConsensusResult turn_res = evaluate_adjacent_row_turn(prev_row_tiles, cur_row_tiles);
            if (turn_res.exceeded_max_dy) {
                return Result<SweepCaptureResult>::failure("平面扫描中止：换行实测纵向位移超出 0.57*h 重叠上限");
            }
            if (turn_res.status == RowTurnConsensusStatus::Conflict) {
                return Result<SweepCaptureResult>::failure("平面扫描中止：换行两端纵向重叠冲突");
            }
            if (verify_first_turn && r_s == 1 && !turn_res.ok) {
                return Result<SweepCaptureResult>::failure("平面扫描中止：首两行换行独立重叠预检未通过");
            }
        }

        if (r_s + 1 >= max_rows || ctx.should_stop()) break;
        const Image row_end_frame = cur;
        FlatGridHpFeature v_prev_hp{};
        double v_pre_x = 0.0, v_pre_y = 0.0, v_sdx = 0.0, v_sdy = 0.0, v_sncc = 0.0;
        bool v_ok = false;
        if (!advance_checked(-1, 0, cur, cur_hp, v_prev_hp, v_pre_x, v_pre_y, v_sdx, v_sdy, v_sncc, v_ok)) {
            if (r_s == 0) {
                return Result<SweepCaptureResult>::failure("平面扫描中止：首个换行未检测到纵向位移");
            }
            // 抵达北物理边界：仅当短步匹配显著高于原满步置信度（>= +0.08）时才采信北墙半步，
            // 杜绝最北纯海行把真实满步误缩为假短步压塌北岸！
            if (has_last_v) {
                const double exp_dy = -median_step(step_y_hist, out.nominal_step_y_px * 0.92);
                double w_dx = 0.0, w_dy = 0.0, w_ncc = 0.0;
                if (measure_flat_grid_step_translation(last_v_prev_hp, last_v_cur_hp, -1, 0,
                                                       out.nominal_step_x_px, out.nominal_step_y_px,
                                                       0.0, exp_dy,
                                                       /*allow_partial=*/true, std::nullopt,
                                                       w_dx, w_dy, w_ncc)) {
                    const bool is_short_v = std::abs(w_dy) < std::abs(exp_dy) * 0.62;
                    if (!is_short_v || !last_v_measured_ok || (w_ncc >= last_v_ncc + 0.08)) {
                        const double corr_x = w_dx - last_v_dx_used;
                        const double corr_y = w_dy - last_v_dy_used;
                        cur_x_px += corr_x;
                        cur_y_px += corr_y;
                        for (std::size_t ti = row_start_tile_idx; ti < out.tiles.size(); ++ti) {
                            out.tiles[ti].measured_x_px += corr_x;
                            out.tiles[ti].measured_y_px += corr_y;
                        }
                    }
                }
            }
            out.south_stop_reason = "north_physical_edge";
            break; // 连续 2 次确认抵达北物理边界，全岛 13x9 区块完整采集完毕
        }
        // PR #1896 首行南边界重锚守卫：仅第 0 行具备已知南物理止点，若首个换行 |dy| > 0.57*h
        // 则缩减纵向步幅、返回并核验南边界后重试一次，仍超限则立即早退。
        if (r_s == 0) {
            const double max_turn_dy = kRowTurnMaxDyHeightRatio * static_cast<double>(turn_tile_h);
            if (!v_ok) {
                verify_first_turn = true;
            } else if (std::abs(v_sdy) > max_turn_dy) {
                if (row0_reanchored) {
                    return Result<SweepCaptureResult>::failure("平面扫描中止：校准后首个换行纵向步长仍过大");
                }
                const double shorter_scale = std::clamp(
                    (0.45 * static_cast<double>(turn_tile_h) / std::abs(v_sdy)) * active_v_scale,
                    0.35, active_v_scale * 0.85);
                bool back_at_south = false;
                for (int s_try = 0; s_try < 4 && !ctx.should_stop(); ++s_try) {
                    const Image prev_s = cur;
                    pan_cell(+1, 0, active_v_scale);
                    auto cap_s = ctx.frames->capture();
                    if (!cap_s.ok() || cap_s.value.empty()) break;
                    cur = std::move(cap_s.value);
                    if (is_flat_stalled(row_end_frame.view(), cur.view())) {
                        back_at_south = true;
                        break;
                    }
                    if (is_flat_stalled(prev_s.view(), cur.view())) {
                        back_at_south = is_flat_stalled(row_end_frame.view(), cur.view());
                        break;
                    }
                }
                if (!back_at_south) {
                    return Result<SweepCaptureResult>::failure("平面扫描中止：纵向校准后无法重新确认南边界");
                }
                cur = row_end_frame;
                cur_hp = v_prev_hp;
                cur_x_px = v_pre_x;
                cur_y_px = v_pre_y;
                active_v_scale = shorter_scale;
                row0_reanchored = true;
                verify_first_turn = true;
                out.nominal_step_y_px = std::max(36.0, 2.0 * static_cast<double>(half_v) * active_v_scale);
                if (!advance_checked(-1, 0, cur, cur_hp, v_prev_hp, v_pre_x, v_pre_y, v_sdx, v_sdy, v_sncc, v_ok) ||
                    (v_ok && std::abs(v_sdy) > max_turn_dy)) {
                    return Result<SweepCaptureResult>::failure("平面扫描中止：校准后首个换行纵向位移仍不可靠");
                }
            }
        }
        prev_row_tiles = std::move(cur_row_tiles);
        if (has_last_v && last_v_measured_ok) {
            step_y_hist.push_back(std::abs(last_v_dy_used));
        }
        has_last_v = true;
        last_v_prev_hp = std::move(v_prev_hp);
        last_v_cur_hp = cur_hp;
        last_v_dx_used = v_sdx;
        last_v_dy_used = v_sdy;
        last_v_ncc = v_sncc;
        last_v_measured_ok = v_ok;
    }

    if (ctx.should_stop()) {
        return Result<SweepCaptureResult>::failure("任务已停止");
    }
    double min_mx = 0.0, min_my = 0.0;
    if (!out.tiles.empty()) {
        min_mx = out.tiles.front().measured_x_px;
        min_my = out.tiles.front().measured_y_px;
        for (const auto& t : out.tiles) {
            min_mx = std::min(min_mx, t.measured_x_px);
            min_my = std::min(min_my, t.measured_y_px);
        }
    }
    for (auto& t : out.tiles) {
        t.grid_row = max_south_r - t.grid_row; // 翻转为 0=最北行 .. R-1=最南行
        t.grid_col -= min_c;
        t.measured_x_px -= min_mx;
        t.measured_y_px -= min_my;
    }
    out.eff_rows = max_south_r + 1;
    out.eff_cols = max_c - min_c + 1;
    out.border_ratios = compute_outer_border_land_ratios(out.tiles, band_px, safe_crop);
    return Result<SweepCaptureResult>::success(std::move(out));
}

// 统一球面 / Huber SE(2) IRLS / Voronoi 拼接入口（带 1 次 is_collapsed_stitch 自动重试）。
Result<StitchResult> stitch_island_tiles_with_retry(const std::vector<StitchTileInput>& tiles,
                                                    double overlap_ratio,
                                                    double top_inset_ratio,
                                                    bool use_spherical_unwarp,
                                                    bool* out_used_spherical) {
    if (out_used_spherical != nullptr) *out_used_spherical = false;
    if (tiles.empty()) {
        return Result<StitchResult>::failure("输入瓦片为空");
    }
    const int raw_n = static_cast<int>(tiles.size());
    const bool want_advanced = use_spherical_unwarp && (top_inset_ratio <= 1e-6);
    const bool will_unwarp = want_advanced && (std::min(tiles[0].bgr.width(), tiles[0].bgr.height()) >= 256);

    if (want_advanced) {
        AdvancedStitchConfig acfg{};
        acfg.apply_spherical_unwarp = true;
        acfg.enable_huber_irls = true;
        acfg.enable_affine_6dof = true;
        acfg.enable_gain_comp = true;
        acfg.seam_px = 8.0;

        auto r1 = stitch_panorama_grid_advanced(tiles, acfg);
        if (r1.ok() && !is_collapsed_stitch(raw_n, r1.value.stitched_count)) {
            if (out_used_spherical != nullptr) *out_used_spherical = will_unwarp;
            return r1;
        }
        // 首次拼接折叠或丢块过多：自动放宽重叠阈值重试 1 次，仍失败时尝试经典蛇形回退。
        AdvancedStitchConfig acfg_retry = acfg;
        acfg_retry.min_overlap_ncc = 0.28;
        acfg_retry.enable_affine_6dof = false;
        auto r2 = stitch_panorama_grid_advanced(tiles, acfg_retry);
        if (r2.ok() && !is_collapsed_stitch(raw_n, r2.value.stitched_count)) {
            if (out_used_spherical != nullptr) *out_used_spherical = will_unwarp;
            return r2;
        }
    }

    StitchConfig scfg{};
    scfg.h_rect = default_mobile_map_homography(tiles[0].bgr.width(), tiles[0].bgr.height(), top_inset_ratio);
    scfg.apply_rectify = (top_inset_ratio > 1e-6);
    scfg.expected_overlap_ratio = overlap_ratio;
    scfg.min_pair_ncc = 0.25;
    auto fallback = stitch_panorama_serpentine(tiles, scfg);
    if (!fallback.ok()) return fallback;
    if (is_collapsed_stitch(raw_n, fallback.value.stitched_count)) {
        return Result<StitchResult>::failure("全景拼接发生折叠或严重丢块（已拒绝覆盖旧缓存）");
    }
    return fallback;
}

// 多速度平地走廊自动标定：选址 -> 可选纯平 A* 迁址 -> 正常走 / 冲刺 / 慢走 / 大角度转镜实测 + 标定清洗。
void run_multi_speed_flat_calibration(TaskContext& ctx,
                                      const WeightedTraversableGrid& grid,
                                      const IslandMeta& meta,
                                      const std::vector<MapObject>& obstacles,
                                      const PlayerArrowHit& before_arrow,
                                      CalibrationData& calib,
                                      bool assume_min_zoom,
                                      double grace_s,
                                      const ImageView& pano_bgr) {
    sanitize_calibration(calib);
    Vec2d cur_xy = meta.px_to_tile(before_arrow.foot_px.x, before_arrow.foot_px.y);
    double cur_yaw = before_arrow.yaw_deg;
    bool cur_yk = before_arrow.yaw_known;

    CalibrationCorridor corr = find_open_calibration_corridor(grid, cur_xy, obstacles, 2.0);
    VirtualJoystick joy(*ctx.touch, *ctx.mapper, *ctx.clock);

    if (!corr.valid && !ctx.should_stop()) {
        if (const auto spot = find_nearest_calibration_spot(grid, cur_xy, obstacles, 2.0, 24); spot.has_value()) {
            const Point start_pt{std::clamp(static_cast<int>(std::floor(cur_xy.x)), 0, std::max(0, grid.width() - 1)),
                                 std::clamp(static_cast<int>(std::floor(cur_xy.y)), 0, std::max(0, grid.height() - 1))};
            const Point goal_pt{std::clamp(static_cast<int>(std::floor(spot->x)), 0, std::max(0, grid.width() - 1)),
                                std::clamp(static_cast<int>(std::floor(spot->y)), 0, std::max(0, grid.height() - 1))};
            const auto path = plan_flat_calibration_path(grid, start_pt, goal_pt);
            if (path.found && !path.waypoints.empty()) {
                petit::detail::emit_info(ctx, "原地标定直道不足，沿纯平无跳跃 A* 迁址至开阔平地");
                bool moved_in_reloc = false;
                // 从 i=0 开始遍历：未吸附起点会被 seg_d<0.35 自动跳过，建筑边吸附起点则先踏上 waypoints[0] 脱困格。
                for (std::size_t i = 0; i < path.waypoints.size() && !ctx.should_stop(); ++i) {
                    const auto& wp = path.waypoints[i];
                    const double seg_d = std::hypot(wp.x - cur_xy.x, wp.y - cur_xy.y);
                    if (seg_d < 0.35) continue;
                    const double seg_yaw = normalize_angle_deg(std::atan2(wp.x - cur_xy.x, -(wp.y - cur_xy.y)) * kRadToDeg);
                    const CalibTurnResult tr =
                        turn_camera_for_calib(ctx, joy, angle_diff_deg(seg_yaw, cur_yaw), calib.deg_per_camera_px);
                    cur_yaw = normalize_angle_deg(cur_yaw + tr.applied_deg);
                    if (!tr.completed) break;
                    double el = 0.0;
                    const double walk_s = std::clamp(seg_d / std::max(0.8, calib.v_walk), 0.25, 2.8);
                    const bool stalled = walk_leg_guarded_calib(ctx, joy, walk_s, 1.0, false, el);
                    if (el > 0.05) moved_in_reloc = true;
                    if (stalled) break;
                    cur_xy = {wp.x, wp.y};
                }
                joy.release_all();
                if (moved_in_reloc) {
                    Pose2D pred{};
                    pred.x = spot->x;
                    pred.y = spot->y;
                    pred.yaw_deg = cur_yaw;
                    if (const auto rel = probe_calib_pose(ctx, meta, pred, calib, assume_min_zoom, grace_s, pano_bgr); rel.has_value()) {
                        cur_xy = meta.px_to_tile(rel->foot_px.x, rel->foot_px.y);
                        cur_yaw = rel->yaw_deg;
                        cur_yk = rel->yaw_known;
                    } else {
                        petit::detail::emit_warn(ctx, "平地标定迁址后定位失败，保留默认标定");
                        return;
                    }
                }
                corr = find_open_calibration_corridor(grid, cur_xy, obstacles, 1.8);
            }
        }
    }

    if (!corr.valid) {
        petit::detail::emit_info(ctx, "自动标定跳过：周边无开阔平地直道，沿用清洗后的默认标定");
        return;
    }

    // 初始航向未知时先短步前探 0.45s 反推真实朝向；若试步后定位失败则中止，绝不沿用旧起点测速。
    if (!cur_yk && !ctx.should_stop()) {
        double el_h = 0.0;
        const bool st_h = walk_leg_guarded_calib(ctx, joy, 0.45, 1.0, false, el_h);
        joy.release_all();
        if (el_h > 0.05 && !ctx.should_stop()) {
            Pose2D pred{};
            pred.x = cur_xy.x;
            pred.y = cur_xy.y;
            if (const auto ph = probe_calib_pose(ctx, meta, pred, calib, assume_min_zoom, grace_s, pano_bgr); ph.has_value()) {
                const Vec2d p1 = meta.px_to_tile(ph->foot_px.x, ph->foot_px.y);
                if (!st_h && el_h >= 0.20 && std::hypot(p1.x - cur_xy.x, p1.y - cur_xy.y) >= 0.40) {
                    cur_yaw = normalize_angle_deg(std::atan2(p1.x - cur_xy.x, -(p1.y - cur_xy.y)) * kRadToDeg);
                    cur_yk = true;
                }
                cur_xy = p1;
                if (const auto c2 = find_open_calibration_corridor(grid, cur_xy, obstacles, 1.6); c2.valid) corr = c2;
            } else {
                petit::detail::emit_warn(ctx, "平地标定初始朝向试步后定位失败，保留默认标定");
                return;
            }
        }
    }

    if (cur_yk && !ctx.should_stop()) {
        const CalibTurnResult tr =
            turn_camera_for_calib(ctx, joy, angle_diff_deg(corr.heading_deg, cur_yaw), calib.deg_per_camera_px);
        cur_yaw = normalize_angle_deg(cur_yaw + tr.applied_deg);
        if (!tr.completed) {
            joy.release_all();
            petit::detail::emit_warn(ctx, "平地标定对准直道转镜未完成，保留默认标定");
            return;
        }
    }
    joy.release_all();
    if (ctx.should_stop()) return;

    // (1) 正常走速 v_walk 实测（若首段因摇杆起步延迟导致位移过短，自动追加一次 2.0s 延步重试）。
    auto measure_walk_leg = [&](const Vec2d& origin_xy,
                                double origin_yaw,
                                double leg_dur_s,
                                Vec2d& out_xy1,
                                double& out_dist,
                                double& out_el,
                                bool& out_yaw_known,
                                double& out_yaw_deg,
                                bool& out_moved) -> bool {
        out_el = 0.0;
        out_moved = false;
        const bool st = walk_leg_guarded_calib(ctx, joy, leg_dur_s, 1.0, false, out_el);
        joy.release_all();
        out_moved = (out_el > 0.05);
        if (st || out_el < 0.35 || ctx.should_stop()) return false;
        Pose2D p_pred{};
        p_pred.x = origin_xy.x;
        p_pred.y = origin_xy.y;
        p_pred.yaw_deg = origin_yaw;
        const auto hit = probe_calib_pose(ctx, meta, p_pred, calib, assume_min_zoom, grace_s, pano_bgr);
        if (!hit.has_value()) return false;
        out_xy1 = meta.px_to_tile(hit->foot_px.x, hit->foot_px.y);
        out_dist = std::hypot(out_xy1.x - origin_xy.x, out_xy1.y - origin_xy.y);
        out_yaw_known = hit->yaw_known;
        out_yaw_deg = hit->yaw_deg;
        return true;
    };

    Vec2d walk_origin_xy = cur_xy;
    Vec2d xy_w1 = cur_xy;
    double dist_w = 0.0;
    double el_w = 0.0;
    bool w1_yk = false;
    double w1_yaw = cur_yaw;
    bool w1_moved = false;
    if (!measure_walk_leg(walk_origin_xy, cur_yaw, 1.4, xy_w1, dist_w, el_w, w1_yk, w1_yaw, w1_moved)) {
        petit::detail::emit_warn(ctx, "平地标定正常走阶段遇阻或定位失败，保留默认标定");
        return;
    }
    bool origin_valid = true;
    Vec2d latest_xy = xy_w1;
    bool latest_yk = w1_yk;
    double latest_yaw = w1_yaw;
    double latest_brg = normalize_angle_deg(
        std::atan2(xy_w1.x - walk_origin_xy.x, -(xy_w1.y - walk_origin_xy.y)) * kRadToDeg);
    double latest_dist = dist_w;

    if (dist_w < 0.80 && !ctx.should_stop()) {
        char buf[160];
        std::snprintf(buf, sizeof(buf),
                      "平地标定首段位移过短（dist=%.2f tiles, dt=%.2fs），自动延步至 2.0s 重试测速",
                      dist_w, el_w);
        petit::detail::emit_info(ctx, buf);
        const Vec2d retry_origin = xy_w1;
        const double retry_yaw = w1_yk ? w1_yaw : cur_yaw;
        Vec2d xy_w2 = retry_origin;
        double dist_w2 = 0.0;
        double el_w2 = 0.0;
        bool w2_yk = false;
        double w2_yaw = retry_yaw;
        bool w2_moved = false;
        if (measure_walk_leg(retry_origin, retry_yaw, 2.0, xy_w2, dist_w2, el_w2, w2_yk, w2_yaw, w2_moved)) {
            latest_xy = xy_w2;
            latest_yk = w2_yk;
            latest_yaw = w2_yaw;
            latest_dist = dist_w2;
            if (dist_w2 >= 0.35) {
                latest_brg = normalize_angle_deg(
                    std::atan2(xy_w2.x - retry_origin.x, -(xy_w2.y - retry_origin.y)) * kRadToDeg);
            }
            if (dist_w2 > dist_w) {
                walk_origin_xy = retry_origin;
                xy_w1 = xy_w2;
                dist_w = dist_w2;
                el_w = el_w2;
                w1_yk = w2_yk;
                w1_yaw = w2_yaw;
            }
        } else if (w2_moved) {
            origin_valid = false;
            latest_dist = 0.0;
        }
    }
    const double v_walk_meas = dist_w / std::max(0.35, el_w);
    if (dist_w < 0.35 || v_walk_meas < 0.5 || v_walk_meas > 8.0) {
        char buf[160];
        std::snprintf(buf, sizeof(buf),
                      "平地标定实测步行速度异常（dist=%.2f tiles, dt=%.2fs, v=%.2f），回退清洗后默认标定",
                      dist_w, el_w, v_walk_meas);
        petit::detail::emit_warn(ctx, buf);
        sanitize_calibration(calib);
        return;
    }
    double v_walk = v_walk_meas;
    double v_sprint = std::clamp(v_walk * 1.45, v_walk, 12.0);
    double v_slow = std::clamp(v_walk * 0.55, 0.25, v_walk);
    bool walk_measured = true;
    bool sprint_measured = false;
    bool slow_measured = false;
    double last_brg = latest_brg;
    double last_dist = latest_dist;
    cur_xy = latest_xy;
    cur_yaw = latest_yk ? latest_yaw : last_brg;
    bool cur_yaw_known = latest_yk || (last_dist >= 0.35);
    double active_dir = last_brg;
    Pose2D pred{};
    pred.x = cur_xy.x;
    pred.y = cur_xy.y;
    pred.yaw_deg = cur_yaw;

    // 任一段移动后若漏测或定位失败，下一段测速/转镜前必须重测新鲜起点，严禁沿用旧起点算错距离。
    auto ensure_fresh_origin = [&]() -> bool {
        if (origin_valid) return true;
        if (ctx.should_stop()) return false;
        pred.x = cur_xy.x;
        pred.y = cur_xy.y;
        pred.yaw_deg = cur_yaw;
        const auto re = probe_calib_pose(ctx, meta, pred, calib, assume_min_zoom, grace_s, pano_bgr);
        if (!re.has_value()) {
            return false;
        }
        cur_xy = meta.px_to_tile(re->foot_px.x, re->foot_px.y);
        if (re->yaw_known) {
            cur_yaw = re->yaw_deg;
            cur_yaw_known = true;
        }
        last_dist = 0.0;
        origin_valid = true;
        return true;
    };

    // (2) 冲刺 v_sprint 实测（折返 180° 复用洁净直道，起步已冲刺则自动互换）。
    if (!ctx.should_stop() && ensure_fresh_origin()) {
        const CalibTurnResult tr = turn_camera_for_calib(ctx, joy, 180.0, calib.deg_per_camera_px);
        cur_yaw = normalize_angle_deg(cur_yaw + tr.applied_deg);
        active_dir = normalize_angle_deg(active_dir + tr.applied_deg);
        last_dist = 0.0;
        if (tr.completed) {
            double el_s = 0.0;
            const bool st_s = walk_leg_guarded_calib(ctx, joy, 1.8, 1.0, true, el_s);
            joy.release_all();
            if (el_s > 0.05) {
                origin_valid = false;
            }
            if (!st_s && el_s >= 0.30 && !ctx.should_stop()) {
                pred.x = cur_xy.x;
                pred.y = cur_xy.y;
                pred.yaw_deg = cur_yaw;
                if (const auto p_s1 = probe_calib_pose(ctx, meta, pred, calib, assume_min_zoom, grace_s, pano_bgr); p_s1.has_value()) {
                    const Vec2d xy_s1 = meta.px_to_tile(p_s1->foot_px.x, p_s1->foot_px.y);
                    const double dist_s = std::hypot(xy_s1.x - cur_xy.x, xy_s1.y - cur_xy.y);
                    const double v_s_meas = dist_s / std::max(0.30, el_s);
                    if (dist_s >= 0.40 && v_s_meas >= 0.5 && v_s_meas <= 12.0) {
                        if (v_s_meas < v_walk * 0.90) {
                            v_sprint = v_walk;
                            v_walk = v_s_meas;
                        } else {
                            v_sprint = v_s_meas;
                        }
                        sprint_measured = true;
                        last_brg = normalize_angle_deg(std::atan2(xy_s1.x - cur_xy.x, -(xy_s1.y - cur_xy.y)) * kRadToDeg);
                        last_dist = dist_s;
                        active_dir = last_brg;
                        cur_yaw_known = true;
                    }
                    cur_xy = xy_s1;
                    cur_yaw = p_s1->yaw_known ? p_s1->yaw_deg : active_dir;
                    if (p_s1->yaw_known) cur_yaw_known = true;
                    origin_valid = true;
                }
            }
        }
    }

    // (3) 慢走 v_slow_walk 实测（移动端摇杆 0.45 半推幅度）。
    if (!ctx.should_stop() && ensure_fresh_origin()) {
        const CalibTurnResult tr = turn_camera_for_calib(ctx, joy, 180.0, calib.deg_per_camera_px);
        cur_yaw = normalize_angle_deg(cur_yaw + tr.applied_deg);
        active_dir = normalize_angle_deg(active_dir + tr.applied_deg);
        last_dist = 0.0;
        if (tr.completed) {
            double el_sl = 0.0;
            const bool st_sl = walk_leg_guarded_calib(ctx, joy, 1.8, 0.45, false, el_sl);
            joy.release_all();
            if (el_sl > 0.05) {
                origin_valid = false;
            }
            if (!st_sl && el_sl >= 0.30 && !ctx.should_stop()) {
                pred.x = cur_xy.x;
                pred.y = cur_xy.y;
                pred.yaw_deg = cur_yaw;
                if (const auto p_sl1 = probe_calib_pose(ctx, meta, pred, calib, assume_min_zoom, grace_s, pano_bgr); p_sl1.has_value()) {
                    const Vec2d xy_sl1 = meta.px_to_tile(p_sl1->foot_px.x, p_sl1->foot_px.y);
                    const double dist_sl = std::hypot(xy_sl1.x - cur_xy.x, xy_sl1.y - cur_xy.y);
                    const double v_sl_meas = dist_sl / std::max(0.30, el_sl);
                    if (dist_sl >= 0.25 && v_sl_meas >= 0.25 && v_sl_meas <= v_walk) {
                        v_slow = v_sl_meas;
                        slow_measured = true;
                    }
                    if (dist_sl >= 0.60) {
                        last_brg = normalize_angle_deg(std::atan2(xy_sl1.x - cur_xy.x, -(xy_sl1.y - cur_xy.y)) * kRadToDeg);
                        last_dist = dist_sl;
                        cur_yaw_known = true;
                    }
                    cur_xy = xy_sl1;
                    cur_yaw = p_sl1->yaw_known ? p_sl1->yaw_deg : last_brg;
                    if (p_sl1->yaw_known) cur_yaw_known = true;
                    origin_valid = true;
                }
            }
        }
    }

    // (4) 恒速对称往返转镜比例 deg_per_camera_px 实测（单段 <= 160px 零 Fling，+dx/-dx 对称抵消系统偏置）。
    double dpp_est = (calib.yaw_calibrated && calib.deg_per_camera_px >= 0.08 && calib.deg_per_camera_px <= 0.45)
                         ? calib.deg_per_camera_px
                         : ::petit::resolve_effective_deg_per_camera_px720(ctx.mapper ? ctx.mapper->frame_height() : 720);
    if (!ctx.should_stop()) {
        constexpr double kTurnDx720 = 140.0;
        SymmetricYawCalibrator yaw_cal;
        double ref_yaw = cur_yaw;
        bool ref_yaw_known = cur_yaw_known;
        double ref_brg = last_brg;
        double ref_dist = last_dist;
        Vec2d ref_xy = cur_xy;
        bool ref_origin_valid = origin_valid;

        auto run_calib_turn_leg = [&](double turn_dx) -> std::optional<double> {
            if (!ref_origin_valid) {
                if (ctx.should_stop()) return std::nullopt;
                pred.x = ref_xy.x;
                pred.y = ref_xy.y;
                pred.yaw_deg = ref_yaw;
                const auto re = probe_calib_pose(ctx, meta, pred, calib, assume_min_zoom, grace_s, pano_bgr);
                if (!re.has_value()) return std::nullopt;
                ref_xy = meta.px_to_tile(re->foot_px.x, re->foot_px.y);
                if (re->yaw_known) {
                    ref_yaw = re->yaw_deg;
                    ref_yaw_known = true;
                }
                ref_dist = 0.0;
                ref_origin_valid = true;
            }
            const double pre_turn_yaw = ref_yaw;
            const bool pre_turn_yaw_known = ref_yaw_known;
            const double pre_turn_brg = ref_brg;
            const double pre_turn_dist = ref_dist;
            if (!joy.drag_camera(turn_dx, 0.0, 8, 0.020, false)) {
                return std::nullopt;
            }
            // 相机已实际旋转：立即作废转镜前参考朝向与位移方位角，防止本腿早退或低位移无朝向时把叠加转角污染下一腿。
            ref_yaw_known = false;
            ref_dist = 0.0;
            sleep_interruptible(ctx, 0.12);
            double el_t = 0.0;
            const bool st_t = walk_leg_guarded_calib(ctx, joy, 0.80, 1.0, false, el_t);
            joy.release_all();
            if (st_t || el_t > 0.05) {
                ref_origin_valid = false;
            }
            if (st_t || el_t < 0.20 || ctx.should_stop()) {
                ref_origin_valid = false;
                return std::nullopt;
            }
            pred.x = ref_xy.x;
            pred.y = ref_xy.y;
            pred.yaw_deg = normalize_angle_deg(pre_turn_yaw + turn_dx * dpp_est);
            const auto p_t1 = probe_calib_pose(ctx, meta, pred, calib, assume_min_zoom, grace_s, pano_bgr);
            if (!p_t1.has_value()) {
                ref_origin_valid = false;
                return std::nullopt;
            }
            const Vec2d xy_t1 = meta.px_to_tile(p_t1->foot_px.x, p_t1->foot_px.y);
            const double dist_t = std::hypot(xy_t1.x - ref_xy.x, xy_t1.y - ref_xy.y);
            const double brg_t = normalize_angle_deg(std::atan2(xy_t1.x - ref_xy.x, -(xy_t1.y - ref_xy.y)) * kRadToDeg);
            std::optional<double> signed_dyaw;
            if (pre_turn_dist >= 0.60 && dist_t >= 0.60) {
                signed_dyaw = angle_diff_deg(brg_t, pre_turn_brg);
            } else if (p_t1->yaw_known && pre_turn_yaw_known) {
                signed_dyaw = angle_diff_deg(p_t1->yaw_deg, pre_turn_yaw);
            }
            ref_xy = xy_t1;
            ref_origin_valid = true;
            if (dist_t >= 0.60) {
                ref_brg = brg_t;
                ref_dist = dist_t;
            }
            if (p_t1->yaw_known) {
                ref_yaw = p_t1->yaw_deg;
                ref_yaw_known = true;
            } else if (dist_t >= 0.60) {
                ref_yaw = brg_t;
                ref_yaw_known = true;
            }
            return signed_dyaw;
        };

        const auto dyaw_pos = run_calib_turn_leg(+kTurnDx720);
        const auto dyaw_neg = (!ctx.should_stop()) ? run_calib_turn_leg(-kTurnDx720) : std::nullopt;
        if (dyaw_pos.has_value() && dyaw_neg.has_value()) {
            yaw_cal.add_roundtrip_pair(kTurnDx720, *dyaw_pos, *dyaw_neg);
        } else if (dyaw_pos.has_value()) {
            (void)yaw_cal.add_sample(+kTurnDx720, *dyaw_pos);
        } else if (dyaw_neg.has_value()) {
            (void)yaw_cal.add_sample(-kTurnDx720, *dyaw_neg);
        }
        const SymmetricYawCalibResult yres = yaw_cal.finalize();
        if (yres.accepted_samples >= 1 && yres.deg_per_camera_px >= 0.08 && yres.deg_per_camera_px <= 0.45) {
            dpp_est = yres.deg_per_camera_px;
            calib.yaw_calibrated = true;
            joy.set_calibrated_deg_per_camera_px720(dpp_est);
            ::petit::set_global_calibrated_deg_per_camera_px720(dpp_est);
        }
        cur_xy = ref_xy;
        cur_yaw = ref_yaw;
    }

    calib.v_walk = v_walk;
    calib.v_sprint = sprint_measured ? v_sprint : std::clamp(v_walk * 1.45, v_walk, 12.0);
    calib.v_slow_walk = slow_measured ? v_slow : std::clamp(v_walk * (0.80 / 2.895), 0.25, v_walk);
    calib.deg_per_camera_px = dpp_est;
    // 仅当步行/冲刺/慢走三段均取得真实有效实测且未中途停止时才置 speed_calibrated=true，绝不把合成倍率标成已标定。
    calib.speed_calibrated = (!ctx.should_stop() && walk_measured && sprint_measured && slow_measured);
    sanitize_calibration(calib);
    if (calib.yaw_calibrated) {
        ::petit::set_global_calibrated_deg_per_camera_px720(calib.deg_per_camera_px);
    }
    {
        char buf[200];
        std::snprintf(buf, sizeof(buf),
                      "平地多速度标定完成：v_walk=%.2f v_sprint=%.2f v_slow=%.2f deg_per_px=%.3f "
                      "(speed_cal=%s yaw_cal=%s)",
                      calib.v_walk, calib.v_sprint, calib.v_slow_walk, calib.deg_per_camera_px,
                      calib.speed_calibrated ? "true" : "false",
                      calib.yaw_calibrated ? "true" : "false");
        petit::detail::emit_ok(ctx, buf);
    }
}

// 将新拼接全景图按 (reg_dx, reg_dy) 重采样回 prev 画布坐标系，保证零坐标系撕裂。
Image align_panorama_to_prev_frame(const ImageView& prev_bgr,
                                   const ImageView& new_bgr,
                                   double reg_dx,
                                   double reg_dy) {
    if (prev_bgr.empty()) return Image::from_view(new_bgr);
    if (new_bgr.empty()) return Image::from_view(prev_bgr);
    Image prev_owned = (prev_bgr.channels() == 3) ? Image::from_view(prev_bgr) : to_bgr24(prev_bgr);
    Image new_owned = (new_bgr.channels() == 3) ? Image::from_view(new_bgr) : to_bgr24(new_bgr);

    const int pw = prev_owned.width();
    const int ph = prev_owned.height();
    const int nw = new_owned.width();
    const int nh = new_owned.height();
    if (pw == nw && ph == nh && std::abs(reg_dx) < 1e-3 && std::abs(reg_dy) < 1e-3) {
        return new_owned;
    }

    Image aligned = std::move(prev_owned);
    const float fdx = static_cast<float>(reg_dx);
    const float fdy = static_cast<float>(reg_dy);
    const float max_sx = static_cast<float>(nw - 1);
    const float max_sy = static_cast<float>(nh - 1);
    constexpr float kBlendEdgePx = 4.0f;

    auto clamp_u8 = [](float v) -> std::uint8_t {
        if (!std::isfinite(v) || v <= 0.0f) return 0;
        if (v >= 255.0f) return 255;
        return static_cast<std::uint8_t>(v + 0.5f);
    };

    for (int py = 0; py < ph; ++py) {
        const float sy = static_cast<float>(py) - fdy;
        if (sy < 0.0f || sy > max_sy) continue;
        const int y0 = static_cast<int>(sy);
        const int y1 = std::min(y0 + 1, nh - 1);
        const float wy = sy - static_cast<float>(y0);
        const float edge_y = std::min(sy, max_sy - sy);
        const std::uint8_t* nr0 = new_owned.row(y0);
        const std::uint8_t* nr1 = new_owned.row(y1);
        std::uint8_t* dr = aligned.row(py);

        for (int px = 0; px < pw; ++px) {
            const float sx = static_cast<float>(px) - fdx;
            if (sx < 0.0f || sx > max_sx) continue;
            const int x0 = static_cast<int>(sx);
            const int x1 = std::min(x0 + 1, nw - 1);
            const float wx = sx - static_cast<float>(x0);
            const float w00 = (1.0f - wx) * (1.0f - wy);
            const float w10 = wx * (1.0f - wy);
            const float w01 = (1.0f - wx) * wy;
            const float w11 = wx * wy;
            const std::uint8_t* p00 = nr0 + static_cast<std::size_t>(x0) * 3u;
            const std::uint8_t* p10 = nr0 + static_cast<std::size_t>(x1) * 3u;
            const std::uint8_t* p01 = nr1 + static_cast<std::size_t>(x0) * 3u;
            const std::uint8_t* p11 = nr1 + static_cast<std::size_t>(x1) * 3u;
            std::uint8_t* dp = dr + static_cast<std::size_t>(px) * 3u;

            const float edge_d = std::min(edge_y, std::min(sx, max_sx - sx));
            const float alpha = (edge_d < kBlendEdgePx) ? std::clamp((edge_d + 0.5f) / kBlendEdgePx, 0.2f, 1.0f) : 1.0f;
            for (int k = 0; k < 3; ++k) {
                const float nv = w00 * p00[k] + w10 * p10[k] + w01 * p01[k] + w11 * p11[k];
                const float out_v = (alpha >= 0.999f) ? nv : (alpha * nv + (1.0f - alpha) * static_cast<float>(dp[k]));
                dp[k] = clamp_u8(out_v);
            }
        }
    }
    return aligned;
}

} // namespace petit::nav::detail

namespace petit::nav {

void retrack_flat_grid_tiles_measured_pos(std::vector<StitchTileInput>& tiles,
                                          double nominal_step_x_px,
                                          double nominal_step_y_px) {
    if (tiles.size() < 2u || tiles.front().bgr.empty()) return;
    const int fw = tiles.front().bgr.width();
    const int fh = tiles.front().bgr.height();
    const FlatGridCropSpec crop_spec{};
    const Rect safe_crop = crop_spec.resolve_crop(tiles.front().bgr.view());
    const Rect inner_roi = detail::compute_flat_grid_inner_roi(fw, fh, safe_crop);
    const double nom_x = (nominal_step_x_px > 16.0)
                             ? nominal_step_x_px
                             : static_cast<double>(2 * std::max(24, static_cast<int>(std::lround(safe_crop.w * 0.135))));
    const double nom_y = (nominal_step_y_px > 16.0)
                             ? nominal_step_y_px
                             : static_cast<double>(2 * std::max(20, static_cast<int>(std::lround(safe_crop.h * 0.165))));

    auto median_d = [](std::vector<double> v, double fb) -> double {
        if (v.empty()) return fb;
        std::sort(v.begin(), v.end());
        return v[v.size() / 2u];
    };

    std::vector<detail::FlatGridHpFeature> hps;
    hps.reserve(tiles.size());
    for (const auto& t : tiles) {
        hps.push_back(detail::make_flat_grid_hp_feature(t.bgr.view(), inner_roi));
    }

    double cx = 0.0, cy = 0.0;
    std::vector<double> hx, hy;
    std::vector<double> west_walls = {0.0};
    std::vector<double> east_walls;
    tiles[0].has_measured_pos = true;
    tiles[0].measured_x_px = 0.0;
    tiles[0].measured_y_px = 0.0;

    for (std::size_t i = 1; i < tiles.size(); ++i) {
        const int dr = tiles[i].grid_row - tiles[i - 1].grid_row;
        const int dc = tiles[i].grid_col - tiles[i - 1].grid_col;
        bool is_wall = (i + 1u == tiles.size());
        if (!is_wall) {
            if (dc != 0 && tiles[i + 1].grid_row != tiles[i].grid_row) is_wall = true;
            if (dr != 0 && tiles[i].grid_row == 0) is_wall = true;
        }
        const double ex = static_cast<double>(dc) * median_d(hx, nom_x * 0.92);
        const double ey = static_cast<double>(dr) * median_d(hy, nom_y * 0.92);
        std::optional<double> wall_dx;
        if (is_wall && dc != 0) {
            const double max_w = std::max(nom_x, std::abs(ex)) * 1.25 + 16.0;
            if (dc < 0 && !west_walls.empty()) {
                const double cand = median_d(west_walls, 0.0) - cx;
                if (cand >= -max_w && cand <= -8.0) wall_dx = cand;
            } else if (dc > 0 && !east_walls.empty()) {
                const double cand = median_d(east_walls, cx + ex) - cx;
                if (cand >= 8.0 && cand <= max_w) wall_dx = cand;
            }
        }
        double sdx = ex, sdy = ey, sncc = 0.0;
        bool ok = detail::measure_flat_grid_step_translation(
            hps[i - 1], hps[i], dr, dc, nom_x, nom_y, ex, ey,
            /*allow_partial=*/false, std::nullopt, sdx, sdy, sncc);
        if (is_wall) {
            double w_dx = 0.0, w_dy = 0.0, w_ncc = 0.0;
            if (detail::measure_flat_grid_step_translation(
                    hps[i - 1], hps[i], dr, dc, nom_x, nom_y, ex, ey,
                    /*allow_partial=*/true, wall_dx, w_dx, w_dy, w_ncc)) {
                const bool is_short = (dc != 0) ? (std::abs(w_dx) < std::abs(ex) * 0.62)
                                                : (std::abs(w_dy) < std::abs(ey) * 0.62);
                const double gain_req = (dc != 0) ? 0.06 : 0.08;
                if (wall_dx.has_value() || !is_short || !ok || (w_ncc >= sncc + gain_req)) {
                    sdx = w_dx;
                    sdy = w_dy;
                    sncc = w_ncc;
                    ok = true;
                }
            } else if (wall_dx.has_value()) {
                sdx = *wall_dx;
                sdy = 0.0;
                ok = false;
            }
        }
        if (!ok) {
            sdx = wall_dx.value_or(ex);
            sdy = ey;
        }
        cx += sdx;
        cy += sdy;
        if (!is_wall && ok) {
            if (dc != 0) hx.push_back(std::abs(sdx));
            if (dr != 0) hy.push_back(std::abs(sdy));
        } else if (is_wall && dc != 0) {
            if (dc > 0) east_walls.push_back(cx);
            else west_walls.push_back(cx);
        }
        tiles[i].has_measured_pos = true;
        tiles[i].measured_x_px = cx;
        tiles[i].measured_y_px = cy;
    }

    double min_x = tiles[0].measured_x_px, min_y = tiles[0].measured_y_px;
    for (const auto& t : tiles) {
        min_x = std::min(min_x, t.measured_x_px);
        min_y = std::min(min_y, t.measured_y_px);
    }
    for (auto& t : tiles) {
        t.measured_x_px -= min_x;
        t.measured_y_px -= min_y;
    }
}

} // namespace petit::nav
