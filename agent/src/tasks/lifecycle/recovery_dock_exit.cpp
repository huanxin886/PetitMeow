#include "petit/task_recovery.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <optional>
#include <string>

#include "petit/coastal_ai.hpp"
#include "petit/coastal_contour.hpp"
#include "petit/common/vision/mask_ops.hpp"
#include "petit/image.hpp"
#include "petit/nav/camera_control.hpp"
#include "petit/pitch_control.hpp"
#include "petit/virtual_joystick.hpp"
#include "petit/water_vision.hpp"
#include "../task_internal.hpp"

namespace petit {
namespace {

double compute_dock_center_world_mad_gray(const ImageView& a, const ImageView& b) noexcept {
    if (a.empty() || b.empty() || a.width() != b.width() || a.height() != b.height() ||
        a.channels() < 3 || b.channels() < 3) {
        return -1.0;
    }
    const int w = a.width();
    const int h = a.height();
    const int x0 = w * 18 / 100;
    const int x1 = w * 82 / 100;
    const int y0 = h * 20 / 100;
    const int y1 = h * 80 / 100;
    const Rect roi{x0, y0, std::max(0, x1 - x0), std::max(0, y1 - y0)};
    return common::mean_absdiff_roi_gray(a, b, roi, std::max(2, h / 120), /*fallback=*/-1.0);
}

// 计算二值海面掩膜水平归一化质心 x ∈ [0, 1]（无足够海面像素时返回 std::nullopt）。
std::optional<double> compute_ocean_centroid_x_norm(const ImageView& mask_small) noexcept {
    const auto c = common::mask_centroid_norm(mask_small);
    if (!c.valid || c.count < 24) return std::nullopt;
    return c.cx_norm;
}

void turn_camera_horizontal_deg(TaskContext& ctx, VirtualJoystick& stick, double degrees) {
    if (ctx.should_stop() || std::abs(degrees) < 1.0) return;
    // R125：VirtualJoystick::drag_camera 带起步驻留，实测无 adb swipe 的 touchSlop 损耗，
    // 直接使用 effective_deg_per_camera_px720 (0.215 deg/px -> 837px=180°)，避免 0.78x 过转 50° 撞向码头右侧木箱堆。
    const double deg_per_px = std::max(0.08, stick.effective_deg_per_camera_px720());
    nav::SegmentedYawConfig cfg{};
    cfg.max_seg_px = 260.0;
    cfg.min_rem_px = 1.0;
    cfg.steps = 8;
    cfg.step_dt_s = 0.018;
    cfg.inter_seg_wait_s = 0.04;
    cfg.stop_on_drag_fail = false;
    (void)nav::drag_yaw_degrees(
        stick,
        degrees,
        deg_per_px,
        cfg,
        [&]() { return ctx.should_stop(); },
        [&](double s) {
            if (ctx.clock != nullptr) {
                ctx.clock->sleep_s(s);
            }
        });
}

struct DockCoastProbe {
    double ocean_ratio = 0.0;
    double raw_deep_ratio = 0.0;
    double ahead_water_ratio = 0.0;
    double feet_water_ratio = 0.0;
    double pier_ratio = 0.0;
    int pier_under_feet_px = 0;
    int pier_near_feet_px = 0;
    int pier_ahead_px = 0;
    double inland_grass_ratio = 0.0;
    double inland_snow_ratio = 0.0;
    double beach_sand_ratio = 0.0;
    bool pier_detected = false;
    OceanSide side = OceanSide::None;
    std::optional<double> centroid_x_norm;
};

DockCoastProbe probe_dock_coast_frame(const TaskContext& ctx, const ImageView& fv) {
    DockCoastProbe out{};
    if (fv.empty()) return out;
    const CoastalSegmenterAI* seg_ai =
        (ctx.coastal_ai != nullptr) ? ctx.coastal_ai->resolve_coastal_segmenter(ctx.resolver) : nullptr;
    CoastalSceneSegment sc = segment_coastal_scene(
        fv, seg_ai, ctx.mapper, /*allow_onnx=*/(seg_ai != nullptr), /*beach_seg=*/nullptr, /*force_beach_seg=*/false);
    if (ctx.coastal_ai != nullptr && sc.used_coastal_seg_onnx &&
        needs_beach_seg_synergy(fv, sc, /*force_beach_seg=*/false)) {
        if (const BeachSegmenterAI* beach_seg = ctx.coastal_ai->resolve_beach_segmenter(ctx.resolver);
            beach_seg != nullptr) {
            apply_beach_seg_synergy_if_needed(fv, sc, beach_seg, ctx.mapper, /*force_beach_seg=*/false);
        }
    }
    out.ocean_ratio = sc.ocean.ocean_ratio;
    out.raw_deep_ratio = sc.raw_deep_ocean_ratio;
    out.pier_ratio = sc.pier_ratio;
    out.inland_grass_ratio = sc.inland_grass_ratio;
    out.inland_snow_ratio = sc.inland_snow_ratio;
    out.beach_sand_ratio = sc.beach_sand_ratio;
    const PierObstacleState pst = analyze_pier_obstacle(sc.pier_mask_small.view());
    out.pier_under_feet_px = pst.under_feet_px;
    out.pier_near_feet_px = pst.near_feet_px;
    out.pier_ahead_px = pst.ahead_px;
    out.pier_detected = (sc.pier_ratio >= 0.03) || (pst.near_feet_px >= 2000) || (pst.under_feet_px >= 1200);
    const ImageView mask = sc.raw_deep_mask_small.empty() ? sc.ocean.mask_small.view() : sc.raw_deep_mask_small.view();
    out.side = detect_ocean_side(mask);
    if (out.side == OceanSide::None) {
        out.side = detect_ocean_side(sc.ocean.mask_small.view());
    }
    const OceanSide analysis_side = (out.side != OceanSide::None) ? out.side : OceanSide::Right;
    const CoastlineAnalysis ca = analyze_coastline(sc.ocean.mask_small.view(), analysis_side);
    out.ahead_water_ratio = ca.ahead_water_ratio;
    out.feet_water_ratio = ca.feet_water_ratio;
    out.centroid_x_norm = compute_ocean_centroid_x_norm(sc.ocean.mask_small.view());
    return out;
}

} // namespace

std::optional<Point> find_top_home_return_template(const ImageView& frame_bgr,
                                                   const CoordMapper& mapper,
                                                   const ImageView& template_bgra,
                                                   double template_scale_factor,
                                                   double* out_score) noexcept {
    if (out_score != nullptr) *out_score = 0.0;
    if (frame_bgr.empty() || frame_bgr.channels() < 3 || template_bgra.empty() ||
        template_bgra.channels() < 3 || template_scale_factor <= 0.05) {
        return std::nullopt;
    }

    // 覆盖移动端 (650..830, 0..115) 与上游右锚定顶栏 (710..930, 0..88) 并集 ROI
    const Rect roi = detail::map_720(mapper, 650.0, 0.0, 280.0, 115.0)
                         .clamped(frame_bgr.width(), frame_bgr.height());
    if (roi.empty()) return std::nullopt;

    const Image roi_gray = to_gray8(frame_bgr.subview(roi));
    const Image tpl_gray = to_gray8(template_bgra);
    Image tpl_mask;
    if (template_bgra.channels() >= 4) {
        tpl_mask = extract_alpha_channel(template_bgra);
        for (int y = 0; y < tpl_mask.height(); ++y) {
            std::uint8_t* row = tpl_mask.row(y);
            for (int x = 0; x < tpl_mask.width(); ++x) {
                row[x] = row[x] > 0 ? 255 : 0;
            }
        }
    } else {
        tpl_mask = Image(template_bgra.width(), template_bgra.height(), 1, 255);
    }

    const double base_sx = mapper.scale() * template_scale_factor;
    const std::array<double, 2> sy_factors = {1.0, 1.0 / 0.9};
    double best_score = 0.0;
    std::optional<Point> best_center;

    for (double sy_mul : sy_factors) {
        const int tw = std::max(4, static_cast<int>(std::lround(tpl_gray.width() * base_sx)));
        const int th = std::max(4, static_cast<int>(std::lround(tpl_gray.height() * base_sx * sy_mul)));
        if (tw > roi_gray.width() || th > roi_gray.height()) continue;

        const InterpMode interp = (tw < tpl_gray.width() || th < tpl_gray.height())
                                      ? InterpMode::Area
                                      : InterpMode::Bilinear;
        const Image scaled_tpl =
            (tw == tpl_gray.width() && th == tpl_gray.height())
                ? tpl_gray.clone()
                : resize(tpl_gray.view(), tw, th, interp);
        Image scaled_mask =
            (tw == tpl_mask.width() && th == tpl_mask.height())
                ? tpl_mask.clone()
                : resize(tpl_mask.view(), tw, th, InterpMode::Nearest);
        int mask_count = 0;
        for (int y = 0; y < scaled_mask.height(); ++y) {
            std::uint8_t* row = scaled_mask.row(y);
            for (int x = 0; x < scaled_mask.width(); ++x) {
                if (row[x] > 127) {
                    row[x] = 255;
                    ++mask_count;
                } else {
                    row[x] = 0;
                }
            }
        }
        if (mask_count == 0) continue;

        const MatchResult mr = match_template_best(
            roi_gray.view(), scaled_tpl.view(), MatchMethod::CCoeffNormed, scaled_mask.view());
        if (!mr.valid || !std::isfinite(mr.score) || mr.score > 1.001 || mr.score <= 0.82) {
            continue;
        }
        if (mr.location.x < 0 || mr.location.y < 0 ||
            mr.location.x + tw > roi_gray.width() || mr.location.y + th > roi_gray.height()) {
            continue;
        }

        // 弹窗压暗时顶栏图标仍会保留高相关性，用掩膜区均亮 >= 125 过滤压暗态
        double lum_sum = 0.0;
        for (int y = 0; y < th; ++y) {
            const std::uint8_t* mrow = scaled_mask.row(y);
            const std::uint8_t* grow = roi_gray.row(mr.location.y + y) + mr.location.x;
            for (int x = 0; x < tw; ++x) {
                if (mrow[x] != 0) lum_sum += static_cast<double>(grow[x]);
            }
        }
        const double mean_lum = lum_sum / static_cast<double>(mask_count);
        if (mean_lum < 125.0) continue;

        if (mr.score > best_score) {
            best_score = mr.score;
            best_center = Point{roi.x + mr.location.x + tw / 2, roi.y + mr.location.y + th / 2};
        }
    }

    if (out_score != nullptr) *out_score = best_score;
    return best_center;
}

DockExitToCoastResult navigate_out_of_dock_to_coast(TaskContext& ctx,
                                                    VirtualJoystick& stick,
                                                    const DockExitToCoastConfig& cfg) {
    DockExitToCoastResult res{};
    if (!ctx.frames || !ctx.clock || !ctx.mapper || ctx.should_stop()) {
        res.message = "缺少依赖或任务已停止";
        return res;
    }

    // 1. 标准大码头出生点视角对齐（平视态判定区分度最高）：
    //    刚返航/落地默认镜头面向角色正面与大海灯塔（码头桥在镜头背后），先水平转镜 180° 对准角色背后，
    //    让左前方的码头桥与岛上绿树进入视野，并用平视帧视觉闭环确认已彻底背对大海（oc<6%）。
    if (cfg.align_camera_behind_spawn && !ctx.should_stop()) {
        bool need_turn_180 = cfg.force_turn_180_to_bridge;
        if (auto pre_cap = ctx.frames->capture(); pre_cap.ok() && !pre_cap.value.empty()) {
            // 出港首帧先校准左摇杆圆心（零额外抓帧），防止刚返航落地摇杆中心漂移导致过桥推偏撞栏杆。
            (void)stick.calibrate_from_frame(pre_cap.value.view());
            const DockCoastProbe pre = probe_dock_coast_frame(ctx, pre_cap.value.view());
            const double pre_land = std::max(pre.inland_grass_ratio, pre.inland_snow_ratio);
            const bool facing_sea = (pre.ocean_ratio >= 0.06 || pre.raw_deep_ratio >= 0.05) && pre_land < 0.03;
            detail::emit_info(ctx, "标准大码头出港前探针: oc=" + std::to_string(static_cast<int>(pre.ocean_ratio * 100.0)) +
                                       "% deep=" + std::to_string(static_cast<int>(pre.raw_deep_ratio * 100.0)) +
                                       "% land=" + std::to_string(static_cast<int>(pre_land * 100.0)) +
                                       "% pier=" + std::to_string(static_cast<int>(pre.pier_ratio * 100.0)) +
                                       "% under=" + std::to_string(pre.pier_under_feet_px) +
                                       " near=" + std::to_string(pre.pier_near_feet_px));
            // 强制返航出生点模式（force_turn_180_to_bridge）下须见到清晰大片陆地 (>=8%) 且基本无海才跳过 180° 转镜，
            // 防止面向大海时远景露出的少量树梢误跳过转镜导致正面顶海侧栏杆。
            const double skip_turn_land_min = cfg.force_turn_180_to_bridge ? 0.08 : 0.05;
            const double skip_turn_ocean_max = cfg.force_turn_180_to_bridge ? 0.05 : 0.06;
            if (pre_land >= skip_turn_land_min && pre.ocean_ratio < skip_turn_ocean_max &&
                pre.raw_deep_ratio < 0.05) {
                need_turn_180 = false;
            } else if (facing_sea) {
                need_turn_180 = true;
            }
        }
        if (need_turn_180 && !ctx.should_stop()) {
            detail::emit_info(ctx, "标准大码头出生点面向大海，先分段转镜 180° 对准角色背后以锁定码头桥……");
            turn_camera_horizontal_deg(ctx, stick, 180.0);
            ctx.clock->sleep_s(0.22);
            // 平视闭环复核：在三面环海的大码头边缘，仅凭单阈值 oc<16% 连续盲转 3×45° 易过转 315° 撞向白伞/木箱。
            // 以最小海面占比为核心判据（不计 beach_sand_ratio，避免亮色木甲板被误计为沙滩压过最小海面方向），
            // 命中清晰陆桥即早停，未早停则按最短角回正到最小海面陆桥方向。
            auto score_bridge_facing = [](const DockCoastProbe& p) -> double {
                const double land = std::max(p.inland_grass_ratio, p.inland_snow_ratio);
                const double pier_ahead_norm = std::min(0.25, static_cast<double>(p.pier_ahead_px) / 40000.0);
                return (1.0 - p.ocean_ratio) * 2.0 + 1.0 * land + 0.25 * pier_ahead_norm;
            };
            auto is_clear_bridge_heading = [](const DockCoastProbe& p) -> bool {
                const double land = std::max(p.inland_grass_ratio, p.inland_snow_ratio);
                if (p.ocean_ratio < 0.16 && p.raw_deep_ratio < 0.12) {
                    return true;
                }
                return p.ocean_ratio < 0.24 && p.raw_deep_ratio < 0.20 &&
                       (land >= 0.06 || p.beach_sand_ratio >= 0.10 || p.pier_ahead_px >= 6000);
            };
            bool bridge_locked = false;
            int best_fix_idx = 0;
            double best_bridge_score = -1e9;
            int fix_turns_done = 0;
            constexpr int kMaxBridgeFixTurns = 5;
            for (int fix = 0; fix <= kMaxBridgeFixTurns && !ctx.should_stop(); ++fix) {
                auto post_cap = ctx.frames->capture();
                if (!post_cap.ok() || post_cap.value.empty()) break;
                const DockCoastProbe post = probe_dock_coast_frame(ctx, post_cap.value.view());
                const double sc_bridge = score_bridge_facing(post);
                if (sc_bridge > best_bridge_score) {
                    best_bridge_score = sc_bridge;
                    best_fix_idx = fix;
                }
                if (is_clear_bridge_heading(post)) {
                    bridge_locked = true;
                    break;
                }
                if (fix >= kMaxBridgeFixTurns) {
                    break;
                }
                detail::emit_info(ctx, "转镜 180° 后仍见大片海面(oc=" +
                                           std::to_string(static_cast<int>(post.ocean_ratio * 100.0)) +
                                           "%)，补转 +45° 对准角色背后码头桥……");
                turn_camera_horizontal_deg(ctx, stick, 45.0);
                ++fix_turns_done;
                ctx.clock->sleep_s(0.20);
            }
            if (!bridge_locked && fix_turns_done > 0 && best_fix_idx != fix_turns_done && !ctx.should_stop()) {
                double rewind_deg = static_cast<double>(best_fix_idx - fix_turns_done) * 45.0;
                while (rewind_deg <= -180.0) rewind_deg += 360.0;
                while (rewind_deg > 180.0) rewind_deg -= 360.0;
                if (std::abs(rewind_deg) >= 10.0) {
                    detail::emit_info(ctx, "三面环海环扫回正至最优陆桥方向（Δ=" +
                                               std::to_string(static_cast<int>(std::lround(rewind_deg))) + "°）……");
                    turn_camera_horizontal_deg(ctx, stick, rewind_deg);
                    ctx.clock->sleep_s(0.18);
                }
            }
        } else {
            detail::emit_info(ctx, "视角已对准角色背后与码头桥，直接执行标准大码头固定出港动作……");
        }
    }
    if (ctx.should_stop()) return res;

    // 2. 标准大码头实机标定固定出港动作（保持平视直接过桥，避免过早压俯视干扰）：
    //    (a) 微左前(-PI/2 - 10° ≈ -0.175 rad) 连续按住 1.20s，正中切入码头桥入口；
    //    (b) 正前(-PI/2) 连续按住 2.80s，笔直走完码头桥踏上开阔沙滩；
    //    (c) 随后压至全俯视角做视觉闭环复核（若仍在木桥上则续走直至彻底离桥）。
    const double align_s = std::clamp(cfg.align_bridge_step_s, 0.0, 2.0);
    if (align_s >= 0.10 && !ctx.should_stop()) {
        (void)stick.step_move(-VirtualJoystick::kPi * 0.5 - 0.175, 1.0, align_s, /*release_after=*/false);
    }
    if (ctx.should_stop()) return res;

    const double fwd_total = std::clamp(cfg.exit_dock_forward_s, 0.3, 4.0);
    (void)stick.step_move(-VirtualJoystick::kPi * 0.5, 1.0, fwd_total, /*release_after=*/true);
    if (ctx.should_stop()) return res;

    // 3. 压至全俯视角，稳定后续离桥复核、横向缓冲与海岸视觉判定。
    (void)lock_top_down_pitch(ctx, stick, std::clamp(cfg.pitch_passes, 1, 8));
    if (ctx.should_stop()) return res;

    int extra_dock_steps = 0;
    {
        auto is_still_on_dock = [](const DockCoastProbe& p) -> bool {
            return p.pier_detected || p.pier_near_feet_px >= 1800 || p.pier_under_feet_px >= 1000 ||
                   p.pier_ahead_px >= 5000;
        };
        Image prev_dock_f;
        int dock_fwd_stalls = 0;
        constexpr int kMaxExtraDockSteps = 12;
        for (int ext = 0; ext < kMaxExtraDockSteps && !ctx.should_stop(); ++ext) {
            auto dc = ctx.frames->capture();
            if (!dc.ok() || dc.value.empty()) break;
            const DockCoastProbe dp = probe_dock_coast_frame(ctx, dc.value.view());
            const double dp_inland_land = std::max(dp.inland_grass_ratio, dp.inland_snow_ratio);
            const bool still_on_heavy_deck =
                dp.pier_ratio >= 0.16 || dp.pier_near_feet_px >= 12000 || dp.pier_under_feet_px >= 6000;
            if ((!is_still_on_dock(dp) || dp_inland_land >= 0.22) && !still_on_heavy_deck) {
                if (extra_dock_steps > 0 && dp_inland_land < 0.20 && !ctx.should_stop()) {
                    (void)stick.step_move(-VirtualJoystick::kPi * 0.5, 1.0, 0.60, /*release_after=*/true);
                }
                break;
            }
            if (!prev_dock_f.empty()) {
                const double mad = compute_dock_center_world_mad_gray(prev_dock_f.view(), dc.value.view());
                if (mad >= 0.0 && mad < 2.5) {
                    if (++dock_fwd_stalls >= 2) {
                        if (still_on_heavy_deck && !ctx.should_stop()) {
                            // 仍在重度木甲板顶栏杆/木箱时先轻斜退摆脱夹角，再交由横向缓冲绕离，避免卡死在桥口护栏处。
                            detail::emit_info(ctx, "出码头桥直行顶到护栏/木箱，斜退摆脱夹角后切入横向缓冲……");
                            (void)stick.step_move(VirtualJoystick::kPi * 0.75, 1.0, 0.35, /*release_after=*/true);
                        } else {
                            detail::emit_info(ctx, "出码头桥直行遇前方阻挡，提前转入横向缓冲绕离……");
                        }
                        break;
                    }
                } else {
                    dock_fwd_stalls = 0;
                }
            }
            prev_dock_f = std::move(dc.value);
            if (extra_dock_steps == 0) {
                detail::emit_info(ctx, "仍在码头桥延伸段，视觉闭环继续直行直至彻底下桥进入沙滩……");
            }
            (void)stick.step_move(-VirtualJoystick::kPi * 0.5, 1.0, 0.50, /*release_after=*/true);
            ++extra_dock_steps;
        }
    }
    if (ctx.should_stop()) return res;

    // 4. 下桥后沿开阔沙滩留足横向安全缓冲（默认优先西侧/左移避开东侧咖啡厅与拱门，遇阻自适应切换东侧）。
    const double buf_total = std::clamp(cfg.lateral_buffer_s, 0.4, 6.0);
    constexpr int kBufferSegs = 4;
    const double buf_seg = buf_total / static_cast<double>(kBufferSegs);
    int buffer_dir = -1; // -1=西侧(angle=PI，左侧开阔沙滩), +1=东侧(angle=0)
    int primary_stalls = 0;
    int primary_pier_hits = 0;
    auto is_on_wooden_deck = [](const DockCoastProbe& p) -> bool {
        // 收紧木甲板/木坡道守卫门限（覆盖 12%~19% 坡道接缝段），防止脚尚在木坡即误判离港引发回踩。
        return p.pier_ratio >= 0.12 || p.pier_near_feet_px >= 6000 || p.pier_under_feet_px >= 2500;
    };
    Image prev_buf_frame;
    if (auto c0 = ctx.frames->capture(); c0.ok() && !c0.value.empty()) {
        prev_buf_frame = std::move(c0.value);
    }
    for (int i = 0; i < kBufferSegs && !ctx.should_stop(); ++i) {
        const double ang = (buffer_dir > 0) ? 0.0 : VirtualJoystick::kPi;
        (void)stick.step_move(ang, 1.0, buf_seg, /*release_after=*/true);
        if (ctx.should_stop()) return res;
        if (buffer_dir < 0 && cfg.lateral_stall_mad > 0.0) {
            if (auto ci = ctx.frames->capture(); ci.ok() && !ci.value.empty()) {
                if (!prev_buf_frame.empty()) {
                    const double mad = compute_dock_center_world_mad_gray(prev_buf_frame.view(), ci.value.view());
                    if (mad >= 0.0 && mad < cfg.lateral_stall_mad) {
                        ++primary_stalls;
                    } else {
                        primary_stalls = 0;
                    }
                }
                const DockCoastProbe bp = probe_dock_coast_frame(ctx, ci.value.view());
                if (is_on_wooden_deck(bp)) {
                    ++primary_pier_hits;
                } else {
                    primary_pier_hits = 0;
                }
                prev_buf_frame = std::move(ci.value);
                if (primary_stalls >= 2 || primary_pier_hits >= 2) {
                    buffer_dir = 1;
                    detail::emit_info(ctx, "码头西侧缓冲遇阻，自动切换东侧留足开阔沙滩缓冲……");
                    bool stepped_off_ramp_east = false;
                    for (int e = 0; e < kBufferSegs + 1 && !ctx.should_stop(); ++e) {
                        (void)stick.step_move(0.0, 1.0, buf_seg, /*release_after=*/true);
                        // 走出西侧阻挡区后复核脚下，避免盲走 5 段东移直接踩回码头木坡道。
                        if (e >= 2 && !stepped_off_ramp_east && !ctx.should_stop()) {
                            if (auto ce = ctx.frames->capture(); ce.ok() && !ce.value.empty()) {
                                const DockCoastProbe ep = probe_dock_coast_frame(ctx, ce.value.view());
                                if (is_on_wooden_deck(ep)) {
                                    stepped_off_ramp_east = true;
                                    detail::emit_info(ctx, "东侧缓冲检测到踏回木码头坡道，先直行步离木坡再续走沙滩缓冲……");
                                    (void)stick.step_move(-VirtualJoystick::kPi * 0.5, 1.0, 0.85,
                                                          /*release_after=*/true);
                                }
                            }
                        }
                    }
                    break;
                }
            }
        }
    }
    res.buffer_direction = buffer_dir;
    if (ctx.should_stop()) return res;

    // 5. 水平分段转镜 180° 对准海边（对称探测 ±45° 兼容轻微欠/过转；
    //    若宽沙滩全俯视暂未见海，必须归位正 180° 向海航向，严禁单向连转 +135° 转回内陆）。
    detail::emit_info(ctx, "已走出码头桥并留足沙滩缓冲，分段转镜 180° 对准海边……");
    turn_camera_horizontal_deg(ctx, stick, 180.0);
    ctx.clock->sleep_s(0.22);
    if (!ctx.should_stop()) {
        auto sea_visible = [&](const DockCoastProbe& sp) noexcept {
            return sp.ocean_ratio >= 0.06 || sp.raw_deep_ratio >= 0.05;
        };
        bool sea_locked = false;
        if (auto sea_cap = ctx.frames->capture(); sea_cap.ok() && !sea_cap.value.empty()) {
            sea_locked = sea_visible(probe_dock_coast_frame(ctx, sea_cap.value.view()));
        }
        if (!sea_locked && !ctx.should_stop()) {
            detail::emit_info(ctx, "转海 180° 后海面仍偏少，对称探测 ±45° 锁海（未见海则保正 180° 航向直行）……");
            turn_camera_horizontal_deg(ctx, stick, 45.0);
            ctx.clock->sleep_s(0.20);
            if (auto c_pos = ctx.frames->capture(); c_pos.ok() && !c_pos.value.empty()) {
                sea_locked = sea_visible(probe_dock_coast_frame(ctx, c_pos.value.view()));
            }
            if (!sea_locked && !ctx.should_stop()) {
                turn_camera_horizontal_deg(ctx, stick, -90.0);
                ctx.clock->sleep_s(0.20);
                if (auto c_neg = ctx.frames->capture(); c_neg.ok() && !c_neg.value.empty()) {
                    sea_locked = sea_visible(probe_dock_coast_frame(ctx, c_neg.value.view()));
                }
            }
            if (!sea_locked && !ctx.should_stop()) {
                // ±45° 均未见海（典型为宽沙滩俯视距水线尚远），归位正 180° 向海航向交由 Step 6 直抵水线。
                turn_camera_horizontal_deg(ctx, stick, 45.0);
                ctx.clock->sleep_s(0.18);
            }
        }
    }
    if (ctx.should_stop()) return res;

    // 6. 视觉闭环自动朝海走到黄金海岸线（未见海时 360° 环扫自动锁海，见海后按质心微调对准海面）。
    auto check_reached = [&](const DockCoastProbe& p) -> bool {
        if (is_on_wooden_deck(p)) {
            return false;
        }
        return p.ocean_ratio >= cfg.target_ocean_ratio ||
               p.raw_deep_ratio >= std::max(0.18, cfg.target_ocean_ratio - 0.02) ||
               p.ahead_water_ratio >= cfg.target_ahead_water ||
               p.feet_water_ratio >= cfg.target_feet_water;
    };

    DockCoastProbe last_probe{};
    if (auto init_sea = ctx.frames->capture(); init_sea.ok() && !init_sea.value.empty()) {
        last_probe = probe_dock_coast_frame(ctx, init_sea.value.view());
        if (check_reached(last_probe)) {
            res.reached_coast = true;
        }
    }
    int blind_steps = 0;
    const int max_steps = std::clamp(cfg.max_sea_walk_steps + (extra_dock_steps > 0 ? 3 : 0), 1, 12);
    for (int step = 0; step < max_steps && !res.reached_coast && !ctx.should_stop(); ++step) {
        // 若朝海步进中踩回木码头/坡道，严禁继续直走冲回甲板深处，改沿缓冲方向继续远离码头后再朝海。
        // 注意：Step 5 已水平转镜 180° 面向大海，此时屏幕左右与 Step 4 背海态相反：
        // 东侧缓冲(+1) 继续远离码头须向左(PI)，西侧缓冲(-1) 继续远离码头须向右(0.0)！
        if (is_on_wooden_deck(last_probe) || last_probe.pier_ahead_px >= 14000) {
            detail::emit_info(ctx, "朝海步进检测到前方/脚下仍近木码头，先沿缓冲方向横移避开码头……");
            const double avoid_ang = (buffer_dir > 0) ? VirtualJoystick::kPi : 0.0;
            (void)stick.step_move(avoid_ang, 1.0, 0.80, /*release_after=*/true);
            ++res.sea_walk_steps;
            if (ctx.should_stop()) return res;
            ctx.clock->sleep_s(0.15);
            if (auto fc_av = ctx.frames->capture(); fc_av.ok() && !fc_av.value.empty()) {
                last_probe = probe_dock_coast_frame(ctx, fc_av.value.view());
                if (check_reached(last_probe)) {
                    res.reached_coast = true;
                    break;
                }
            }
            continue;
        }
        double move_ang = -VirtualJoystick::kPi * 0.5;
        if (last_probe.centroid_x_norm.has_value() && last_probe.ocean_ratio >= 0.05) {
            const double err = std::clamp((*last_probe.centroid_x_norm - 0.5) * 2.0, -1.0, 1.0);
            move_ang += err * (18.0 * VirtualJoystick::kPi / 180.0);
        }
        const double step_s = (last_probe.ocean_ratio >= 0.22)
                                  ? std::clamp(cfg.sea_walk_fine_step_s, 0.15, 1.2)
                                  : std::clamp(cfg.sea_walk_step_s, 0.20, 1.5);
        (void)stick.step_move(move_ang, 1.0, step_s, /*release_after=*/true);
        ++res.sea_walk_steps;
        if (ctx.should_stop()) return res;
        ctx.clock->sleep_s(0.15);

        auto fc = ctx.frames->capture();
        if (!fc.ok() || fc.value.empty()) continue;
        last_probe = probe_dock_coast_frame(ctx, fc.value.view());
        if (check_reached(last_probe)) {
            res.reached_coast = true;
            break;
        }
        if (last_probe.ocean_ratio < 0.04 && last_probe.raw_deep_ratio < 0.03) {
            ++blind_steps;
            if (blind_steps >= 2 && cfg.enable_visual_sea_scan && !res.used_visual_scan) {
                res.used_visual_scan = true;
                double best_ratio = last_probe.ocean_ratio;
                int best_idx = 0;
                for (int k = 1; k <= 5 && !ctx.should_stop(); ++k) {
                    turn_camera_horizontal_deg(ctx, stick, 60.0);
                    ctx.clock->sleep_s(0.15);
                    if (auto sc = ctx.frames->capture(); sc.ok() && !sc.value.empty()) {
                        const auto sp = probe_dock_coast_frame(ctx, sc.value.view());
                        if (sp.ocean_ratio > best_ratio) {
                            best_ratio = sp.ocean_ratio;
                            best_idx = k;
                            last_probe = sp;
                        }
                    }
                }
                if (!ctx.should_stop()) {
                    const int back_steps = (best_idx == 0) ? 1 : (best_idx - 5);
                    if (back_steps != 0) {
                        turn_camera_horizontal_deg(ctx, stick, static_cast<double>(back_steps) * 60.0);
                        ctx.clock->sleep_s(0.15);
                    }
                    if (check_reached(last_probe)) {
                        res.reached_coast = true;
                        break;
                    }
                }
                blind_steps = 0;
            }
        } else {
            blind_steps = 0;
        }
    }
    if (ctx.should_stop()) return res;

    // 7. 背离木码头侧转 90° 进入平行海岸线巡海交棒姿态：
    //    东侧缓冲(+1) 左转 -90° -> 海在右、码头在后；西侧缓冲(-1) 右转 +90° -> 海在左、码头在后。
    turn_camera_horizontal_deg(ctx, stick, (buffer_dir > 0) ? -90.0 : 90.0);
    ctx.clock->sleep_s(0.20);
    if (ctx.should_stop()) return res;

    if (auto final_cap = ctx.frames->capture(); final_cap.ok() && !final_cap.value.empty()) {
        auto fp = probe_dock_coast_frame(ctx, final_cap.value.view());
        // 交棒前硬性木坡净空校验：若脚下仍踩在木码头坡道/甲板上，先背海（或向空旷前方）迈离木坡再交棒，
        // 杜绝在木坡上假完成导致刚起巡海便回踩甲板触发 30s 大码头脱困。
        for (int ramp_try = 0; ramp_try < 2 && is_on_wooden_deck(fp) && !ctx.should_stop(); ++ramp_try) {
            const double off_ramp_ang = (fp.side == OceanSide::Right)
                                            ? VirtualJoystick::kPi
                                            : ((fp.side == OceanSide::Left) ? 0.0 : -VirtualJoystick::kPi * 0.5);
            detail::emit_info(ctx, "出港交棒前检测到脚下仍在木坡道(pier=" +
                                       std::to_string(static_cast<int>(fp.pier_ratio * 100.0)) +
                                       "% under=" + std::to_string(fp.pier_under_feet_px) +
                                       ")，先迈离木坡至干沙滩……");
            (void)stick.step_move(off_ramp_ang, 1.0, 0.75, /*release_after=*/true);
            ctx.clock->sleep_s(0.15);
            if (auto fc_ramp = ctx.frames->capture(); fc_ramp.ok() && !fc_ramp.value.empty()) {
                fp = probe_dock_coast_frame(ctx, fc_ramp.value.view());
            } else {
                break;
            }
        }
        if (fp.ahead_water_ratio >= 0.45 && !ctx.should_stop()) {
            // 岸线呈弧湾时转满 90° 后前方仍正对大片海面（aw>=45%），向背海侧固定微调 18° 对齐切线且不丢海侧。
            turn_camera_horizontal_deg(ctx, stick, (buffer_dir > 0) ? -18.0 : 18.0);
            ctx.clock->sleep_s(0.15);
            if (auto fc_trim = ctx.frames->capture(); fc_trim.ok() && !fc_trim.value.empty()) {
                fp = probe_dock_coast_frame(ctx, fc_trim.value.view());
            }
        }
        if (fp.ocean_ratio < cfg.coast_ready_min_ratio && fp.side != OceanSide::None &&
            fp.feet_water_ratio < cfg.target_feet_water && !is_on_wooden_deck(fp) && !ctx.should_stop()) {
            const double sea_ang = (fp.side == OceanSide::Right) ? 0.0 : VirtualJoystick::kPi;
            (void)stick.step_move(sea_ang, 1.0, 0.30, /*release_after=*/true);
            ctx.clock->sleep_s(0.15);
            if (auto fc2 = ctx.frames->capture(); fc2.ok() && !fc2.value.empty()) {
                fp = probe_dock_coast_frame(ctx, fc2.value.view());
            }
        }
        res.final_ocean_ratio = fp.ocean_ratio;
        res.final_side = fp.side;
        res.final_pier_detected = fp.pier_detected;
        detail::emit_info(ctx, "出港交棒末检: oc=" + std::to_string(static_cast<int>(fp.ocean_ratio * 100.0)) +
                                   "% pier=" + std::to_string(static_cast<int>(fp.pier_ratio * 100.0)) +
                                   "% under=" + std::to_string(fp.pier_under_feet_px) +
                                   " near=" + std::to_string(fp.pier_near_feet_px) +
                                   " side=" + std::to_string(static_cast<int>(fp.side)));
        if (is_on_wooden_deck(fp)) {
            res.reached_coast = false;
        } else if (fp.ocean_ratio >= 0.08 && fp.side != OceanSide::None) {
            res.reached_coast = true;
        }
    }

    res.completed = !ctx.should_stop();
    res.message = res.reached_coast
                      ? "已走出码头留足缓冲并视觉朝海抵达海岸线"
                      : "已完成出码头与横向缓冲移动（未完全锁定海面，交由巡海状态机兜底扫描）";
    detail::emit_info(ctx, res.message);
    return res;
}

} // namespace petit
