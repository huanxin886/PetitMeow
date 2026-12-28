#include "patrol_internal.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <vector>

#include "petit/cast_calibration.hpp"
#include "petit/fishing_tuning_profile.hpp"
#include "petit/route_metrics.hpp"

namespace petit::patrol_internal {

const FishShadow* find_nearest_fish_shadow(const std::vector<FishShadow>& fishes,
                                           double ref_x,
                                           double ref_y,
                                           double max_dist_px,
                                           std::optional<bool> require_gold) noexcept {
    const FishShadow* best = nullptr;
    double best_d = max_dist_px;
    for (const auto& f : fishes) {
        if (require_gold.has_value() && f.is_gold != *require_gold) continue;
        const double d = std::hypot(static_cast<double>(f.cx) - ref_x,
                                    static_cast<double>(f.cy) - ref_y);
        if (d <= best_d) {
            best_d = d;
            best = &f;
        }
    }
    return best;
}

void center_camera_on_fish(TaskContext& ctx,
                           VirtualJoystick& stick,
                           FishShadow& target,
                           const std::function<std::vector<FishShadow>(const ImageView&)>& detect_fn,
                           double& out_total_cam_dx,
                           double max_total_cam_dx,
                           int max_iters,
                           CastStrategy cast_strategy,
                           std::optional<double> calibrated_deg_per_px,
                           double* out_body_heading_screen_deg,
                           bool* out_reacquired_after_turn) {
    if (out_reacquired_after_turn != nullptr) {
        *out_reacquired_after_turn = true;
    }
    if (!ctx.mapper || !ctx.clock || ctx.should_stop()) return;
    // 防呆释放巡海常驻镜头手指，确保随后转屏或抛竿不与 contact 1 并发冲突。
    if (stick.is_camera_held()) {
        stick.release_camera(TouchReleaseReason::Interact);
    }
    auto turn_timing = RouteMetrics::measure_active(ctx, RoutePhase::CameraTurn);
    const CastStrategyProfile prof = resolve_effective_cast_strategy_profile(cast_strategy, ctx.resolver);
    const double s = std::max(0.25, ctx.mapper->scale());
    const Rect safe = ctx.mapper->safe_rect();
    const double center_x = static_cast<double>(safe.x) + static_cast<double>(safe.w) * 0.5;
    const double player_y = static_cast<double>(safe.y) + 420.0 * s;
    // 统一消费在线标定灵敏度（会话标定 > 实例/全域在线标定 > DPI 补偿默认斜率），消除策略表内硬编码漂移。
    const bool has_online = calibrated_deg_per_px.has_value() ||
                            stick.calibrated_deg_per_camera_px720().has_value() ||
                            global_calibrated_deg_per_camera_px720().has_value();
    const CastCameraSensitivity cam_sens =
        make_cast_camera_sensitivity(stick.effective_deg_per_camera_px720(calibrated_deg_per_px), has_online);
    const double kPxPerDeg = cam_sens.px_per_deg;
    const double kDegPerPx = cam_sens.deg_per_px;
    constexpr double kRadToDeg = 180.0 / VirtualJoystick::kPi;
    constexpr double kDegToRad = VirtualJoystick::kPi / 180.0;

    bool rotated_any = false;
    bool reacquired_after_turn = true;
    const double align_t0 = ctx.clock->now_s();
    [[maybe_unused]] int align_iters = 0;
    const double init_dx_720 = (static_cast<double>(target.cx) - center_x) / s;
    const double init_dy_up_720 = (player_y - static_cast<double>(target.cy)) / s;
    const double kCenterTolPx = prof.cam_center_tol_px;
    const double kMinDyUp = prof.cam_min_dy_up;
    const bool need_face_align = (std::abs(init_dx_720) > prof.cam_face_align_dx || init_dy_up_720 < kMinDyUp);

    const bool coastal_fast = (active_fishing_algo() == "coastal") && prof.fast_damped_first_jump;
    const double eff_cam_step_sleep_s = coastal_fast ? std::min(prof.cam_step_sleep_s, 0.05) : prof.cam_step_sleep_s;
    const double eff_face_step_dur_s = coastal_fast ? std::min(prof.face_step_dur_s, 0.09) : prof.face_step_dur_s;
    const double eff_face_big_turn_dur_s =
        coastal_fast ? std::min(prof.face_step_big_turn_dur_s, 0.11) : prof.face_step_big_turn_dur_s;
    const double eff_face_settle_s = coastal_fast ? std::min(prof.face_settle_s, 0.05) : prof.face_settle_s;

    for (int iter = 0; iter < max_iters && !ctx.should_stop(); ++iter) {
        const double dx_720 = (static_cast<double>(target.cx) - center_x) / s;
        const double dy_up_720 = (player_y - static_cast<double>(target.cy)) / s;
        if (std::abs(dx_720) <= kCenterTolPx && dy_up_720 >= kMinDyUp) {
            break;
        }
        ++align_iters;
        const double bearing_deg = std::atan2(dx_720, dy_up_720) * kRadToDeg;
        double step_dx = std::clamp(bearing_deg * kPxPerDeg, -prof.cam_max_step_dx, prof.cam_max_step_dx);
        const double remain_pos = max_total_cam_dx - out_total_cam_dx;
        const double remain_neg = -max_total_cam_dx - out_total_cam_dx;
        step_dx = std::clamp(step_dx, remain_neg, remain_pos);
        if (std::abs(step_dx) < prof.cam_min_step_dx) {
            break;
        }
        if (iter == 0) {
            detail::emit_info(ctx, "转屏对准鱼影中心（方位角 " +
                                       std::to_string(static_cast<int>(std::lround(bearing_deg))) +
                                       "°，drag_dx=" + std::to_string(static_cast<int>(std::lround(step_dx))) + "）");
        }
        const int drag_steps = coastal_fast ? 3 : (prof.fast_damped_first_jump ? 4 : 5);
        const double drag_step_s = coastal_fast ? 0.012 : (prof.fast_damped_first_jump ? 0.014 : 0.018);
        (void)stick.drag_camera(step_dx, 0.0, drag_steps, drag_step_s, /*resume_move=*/false);
        out_total_cam_dx += step_dx;
        rotated_any = true;
        reacquired_after_turn = false;
        ctx.clock->sleep_s(eff_cam_step_sleep_s);

        // P0 必保修复：按正号旋转角 +step_dx * kDegPerPx * kDegToRad 在抓帧前投影预期鱼位，避免大转角匹配错鱼影。
        const double rot_rad = step_dx * kDegPerPx * kDegToRad;
        const double cr = std::cos(rot_rad);
        const double sr = std::sin(rot_rad);
        const double pred_x = center_x + (dx_720 * cr - dy_up_720 * sr) * s;
        const double pred_y = player_y - (dx_720 * sr + dy_up_720 * cr) * s;
        target.cx = std::clamp(static_cast<int>(std::lround(pred_x)), safe.x + 8, safe.right() - 8);
        target.cy = std::clamp(static_cast<int>(std::lround(pred_y)), safe.y + 8, safe.bottom() - 8);

        if (!detect_fn || !ctx.frames || ctx.should_stop()) break;
        auto cap = ctx.frames->capture();
        if (!cap.ok() || cap.value.empty()) break;
        const auto fresh = detect_fn(cap.value.view());
        if (fresh.empty()) break;

        // 按旋转后的预测坐标优先匹配原鱼影，未命中则选最靠近屏幕正中前方的鱼影。
        const FishShadow* best_f = nullptr;
        double best_score = 1e18;
        for (const auto& f : fresh) {
            const double d_pred = std::hypot(static_cast<double>(f.cx) - pred_x, static_cast<double>(f.cy) - pred_y);
            const double d_mid = std::hypot(static_cast<double>(f.cx) - center_x,
                                            static_cast<double>(f.cy) - (safe.y + 260.0 * s));
            double sc = (d_pred <= 260.0 * s) ? d_pred : (300.0 * s + d_mid);
            if (f.is_gold != target.is_gold) sc += 200.0 * s;
            if (sc < best_score) {
                best_score = sc;
                best_f = &f;
            }
        }
        if (best_f == nullptr) break;
        reacquired_after_turn = true;
        const double new_dx_720 = (static_cast<double>(best_f->cx) - center_x) / s;
        const double new_dy_up_720 = (player_y - static_cast<double>(best_f->cy)) / s;
        const double prev_abs_bearing = std::abs(bearing_deg);
        const double new_abs_bearing = std::abs(std::atan2(new_dx_720, new_dy_up_720) * kRadToDeg);
        target = *best_f;
        // 画面未随转屏变化（例如静态合成帧或镜头受限）时立即退出，避免空转。
        if ((prev_abs_bearing - new_abs_bearing) < 6.0 && (std::abs(dx_720) - std::abs(new_dx_720)) < 15.0) {
            break;
        }
    }

    // 转屏居中后按策略推左摇杆让角色正面朝向鱼影（v034_classic 轻推防吓鱼，mobile_refined 钳制正前 ±38° 扇区）。
    if ((rotated_any || need_face_align) && !ctx.should_stop()) {
        double face_angle = 0.0;
        double step_dur = eff_face_step_dur_s;
        if (prof.clamp_face_sector) {
            const double raw_dx = static_cast<double>(target.cx) - center_x;
            const double raw_dy_up = std::max(32.0 * s, player_y - static_cast<double>(target.cy));
            const double clamped_off_rad = std::clamp(std::atan2(raw_dx, raw_dy_up), -0.66, 0.66);
            face_angle = -VirtualJoystick::kPi * 0.5 + clamped_off_rad;
            const double cur_dy_up_720 = (player_y - static_cast<double>(target.cy)) / s;
            const bool big_turn_safe = (std::abs(out_total_cam_dx) >= 85.0 && cur_dy_up_720 >= 75.0);
            step_dur = big_turn_safe ? eff_face_big_turn_dur_s : eff_face_step_dur_s;
        } else {
            face_angle = std::atan2(static_cast<double>(target.cy) - player_y,
                                    static_cast<double>(target.cx) - center_x);
        }
        (void)stick.step_move(face_angle, prof.face_step_mag, step_dur, /*release_after=*/true);
        if (out_body_heading_screen_deg != nullptr) {
            *out_body_heading_screen_deg =
                (face_angle + VirtualJoystick::kPi * 0.5) * kRadToDeg;
        }
        ctx.clock->sleep_s(eff_face_settle_s);
        // 0.3.7 极速精准原地微转向（75~95ms）位移极小且紧接着靠岸/瞄准首帧即会重新检测，
        // 无论是否转镜均跳过此处冗余全帧 ONNX 推理，直省 250~450ms [ALIGN] 定位延迟。
        const bool skip_post_face_detect = prof.fast_damped_first_jump;
        if (!skip_post_face_detect && detect_fn && ctx.frames && !ctx.should_stop()) {
            if (auto fc = ctx.frames->capture(); fc.ok() && !fc.value.empty()) {
                const auto fresh = detect_fn(fc.value.view());
                if (const FishShadow* best_f = find_nearest_fish_shadow(fresh, target.cx, target.cy, 220.0 * s)) {
                    target = *best_f;
                    reacquired_after_turn = true;
                }
            }
        }
    }
    if (out_reacquired_after_turn != nullptr) {
        *out_reacquired_after_turn = (!rotated_any || reacquired_after_turn);
    }
    const double align_s = std::max(0.0, ctx.clock->now_s() - align_t0);
    if (FishingFunnel* af = active_fishing_funnel()) {
        af->record_stage_s(FunnelStage::AlignApproach, align_s);
    }
    PETIT_DBG_LOG(ctx, "[TELEM][ALIGN] algo=" + std::string(active_fishing_algo()) +
                           " ms=" + std::to_string(static_cast<int>(std::lround(align_s * 1000.0))) +
                           " iters=" + std::to_string(align_iters) +
                           " init_dx=" + std::to_string(static_cast<int>(std::lround(init_dx_720))) +
                           " init_dy_up=" + std::to_string(static_cast<int>(std::lround(init_dy_up_720))) +
                           " cam_dx=" + std::to_string(static_cast<int>(std::lround(out_total_cam_dx))) +
                           " final=(" + std::to_string(target.cx) + "," + std::to_string(target.cy) + ")");
}

// 估算俯视角下角色站位 (center_x, safe.y + 420*s) 到鱼身中心的 720p 平面距离。
double estimate_topdown_fish_dist_720(const CoordMapper& mapper, Point fish_xy) {
    const double s = std::max(0.25, mapper.scale());
    const Rect safe = mapper.safe_rect();
    const double center_x = static_cast<double>(safe.x) + static_cast<double>(safe.w) * 0.5;
    const double player_y = static_cast<double>(safe.y) + 420.0 * s;
    const double dx_720 = (static_cast<double>(fish_xy.x) - center_x) / s;
    const double dy_720 = (static_cast<double>(fish_xy.y) - player_y) / s;
    return std::hypot(dx_720, dy_720);
}

ApproachFishResult approach_fish_in_topdown_view(
    TaskContext& ctx,
    VirtualJoystick& stick,
    FishShadow& target,
    const std::function<std::vector<FishShadow>(const ImageView&)>& detect_fn,
    const std::function<Image(const ImageView&)>& water_mask_fn,
    double trigger_dist_720,
    double ideal_dist_720,
    int max_steps,
    double* io_cam_dx,
    const ImageView* initial_frame) {
    ApproachFishResult out{};
    if (!ctx.mapper || !ctx.clock || !ctx.frames || !detect_fn || ctx.should_stop()) return out;
    auto nav_timing = RouteMetrics::measure_active(ctx, RoutePhase::Navigation);
    const double s = std::max(0.25, ctx.mapper->scale());
    const Rect safe = ctx.mapper->safe_rect();
    const double center_x = static_cast<double>(safe.x) + static_cast<double>(safe.w) * 0.5;
    const double player_y = static_cast<double>(safe.y) + 420.0 * s;
    out.final_dist_720 = estimate_topdown_fish_dist_720(*ctx.mapper, {target.cx, target.cy});

    auto erode_mask_3x3 = [](const ImageView& src) -> Image {
        if (src.empty() || src.width() < 3 || src.height() < 3) return Image::from_view(src);
        const int mw = src.width();
        const int mh = src.height();
        Image dst(mw, mh, 1, 0);
        int kept = 0;
        for (int y = 1; y < mh - 1; ++y) {
            const std::uint8_t* r0 = src.ptr(0, y - 1);
            const std::uint8_t* r1 = src.ptr(0, y);
            const std::uint8_t* r2 = src.ptr(0, y + 1);
            std::uint8_t* out_r = dst.ptr(0, y);
            for (int x = 1; x < mw - 1; ++x) {
                if (r0[x - 1] > 127 && r0[x] > 127 && r0[x + 1] > 127 &&
                    r1[x - 1] > 127 && r1[x] > 127 && r1[x + 1] > 127 &&
                    r2[x - 1] > 127 && r2[x] > 127 && r2[x + 1] > 127) {
                    out_r[x] = 255;
                    ++kept;
                }
            }
        }
        return (kept > 0) ? dst : Image::from_view(src);
    };

    auto sample_mask_ratio = [](const ImageView& mask, double x720, double y720, double half_720) -> double {
        if (mask.empty()) return 0.0;
        const int mw = mask.width();
        const int mh = mask.height();
        const int x0 = std::clamp(static_cast<int>(std::floor((x720 - half_720) * mw / 1280.0)), 0, mw - 1);
        const int x1 = std::clamp(static_cast<int>(std::ceil((x720 + half_720) * mw / 1280.0)), x0, mw - 1);
        const int y0 = std::clamp(static_cast<int>(std::floor((y720 - half_720) * mh / 720.0)), 0, mh - 1);
        const int y1 = std::clamp(static_cast<int>(std::ceil((y720 + half_720) * mh / 720.0)), y0, mh - 1);
        int hits = 0;
        int total = 0;
        for (int y = y0; y <= y1; ++y) {
            const std::uint8_t* row = mask.ptr(0, y);
            for (int x = x0; x <= x1; ++x) {
                ++total;
                if (row[x] > 127) ++hits;
            }
        }
        return (total > 0) ? (static_cast<double>(hits) / static_cast<double>(total)) : 0.0;
    };

    // 去水陆地抽样帧差（屏蔽水面波纹与顶部/底部 HUD）：准确识别顶空气墙/礁石时的微小或无效移动。
    auto quick_land_motion = [](const ImageView& a, const ImageView& b, const ImageView& water_mask) -> double {
        if (a.empty() || b.empty() || a.width() != b.width() || a.height() != b.height() ||
            a.channels() < 3 || b.channels() < 3) {
            return 10.0;
        }
        const int w = a.width();
        const int h = a.height();
        const int mw = water_mask.width();
        const int mh = water_mask.height();
        double land_sum = 0.0;
        int land_cnt = 0;
        double all_sum = 0.0;
        int all_cnt = 0;
        for (int gy = 0; gy < 10; ++gy) {
            const int y = (h * (18 + gy * 6)) / 100; // y ∈ [18%, 72%] 避开上下 UI
            const std::uint8_t* ra = a.ptr(0, y);
            const std::uint8_t* rb = b.ptr(0, y);
            const std::uint8_t* wm_row = (!water_mask.empty() && mh > 0)
                ? water_mask.ptr(0, std::clamp(y * mh / std::max(1, h), 0, mh - 1))
                : nullptr;
            for (int gx = 0; gx < 16; ++gx) {
                const int x = (w * (10 + gx * 5)) / 100; // x ∈ [10%, 85%] 避开两侧按钮
                const int idx = x * a.channels();
                const double d = (std::abs(static_cast<int>(ra[idx]) - static_cast<int>(rb[idx])) +
                                  std::abs(static_cast<int>(ra[idx + 1]) - static_cast<int>(rb[idx + 1])) +
                                  std::abs(static_cast<int>(ra[idx + 2]) - static_cast<int>(rb[idx + 2]))) / 3.0;
                all_sum += d;
                ++all_cnt;
                bool is_water = false;
                if (wm_row != nullptr && mw > 0) {
                    const int mx = std::clamp(x * mw / std::max(1, w), 0, mw - 1);
                    is_water = (wm_row[mx] > 127);
                }
                if (!is_water) {
                    land_sum += d;
                    ++land_cnt;
                }
            }
        }
        if (land_cnt >= 20) return land_sum / static_cast<double>(land_cnt);
        return (all_cnt > 0) ? (all_sum / static_cast<double>(all_cnt)) : 10.0;
    };

    auto match_fish_after_step = [&](const std::vector<FishShadow>& fresh,
                                     double pred_x, double pred_y,
                                     bool recovering_from_lost) -> const FishShadow* {
        const FishShadow* best_f = nullptr;
        double best_score = 1e18;
        const double max_r = (recovering_from_lost ? 460.0 : 340.0) * s;
        for (const auto& f : fresh) {
            const double d_pred = std::hypot(static_cast<double>(f.cx) - pred_x,
                                             static_cast<double>(f.cy) - pred_y);
            const double d_player = estimate_topdown_fish_dist_720(*ctx.mapper, {f.cx, f.cy});
            if (!recovering_from_lost && d_pred > max_r) continue;
            if (recovering_from_lost && d_pred > max_r && d_player > 320.0) continue;
            double sc = recovering_from_lost ? (d_player * s + 0.35 * d_pred) : d_pred;
            if (f.is_gold != target.is_gold) sc += 140.0 * s;
            if (sc < best_score) {
                best_score = sc;
                best_f = &f;
            }
        }
        return best_f;
    };

    constexpr int kMaxLostSteps = 2;
    const double approach_t0 = ctx.clock->now_s();
    [[maybe_unused]] const double approach_init_d = out.final_dist_720;
    double commit_ux = 0.0;
    double commit_uy = -1.0;
    double rem_dist_720 = out.final_dist_720;
    double best_seen_dist_720 = out.final_dist_720;
    bool fish_visible = true;
    bool logged_lost_pursuit = false;
    bool saw_real_motion = false;
    int lost_steps = 0;
    int no_progress_streak = 0;
    int tiny_move_streak = 0;

    Image last_frame = (initial_frame != nullptr && !initial_frame->empty())
                           ? Image::from_view(*initial_frame)
                           : Image{};
    Image last_raw_wmask;
    for (int step = 0; step < max_steps && !ctx.should_stop(); ++step) {
        if (fish_visible) {
            const double dx_720 = (static_cast<double>(target.cx) - center_x) / s;
            const double dy_720 = (static_cast<double>(target.cy) - player_y) / s;
            const double dist_720 = std::hypot(dx_720, dy_720);
            // 第 1 步后留 +28px 滞回舒适带（受 trigger_dist_720 上界钳制），避免仅差十余像素又拆第 2 步碎挪。
            const double stop_dist =
                (step == 0) ? trigger_dist_720 : std::min(trigger_dist_720, ideal_dist_720 + 28.0);
            out.final_dist_720 = dist_720;
            if (dist_720 <= stop_dist || dist_720 < 1.0) {
                break;
            }
            commit_ux = dx_720 / dist_720;
            commit_uy = dy_720 / dist_720;
            rem_dist_720 = dist_720;
        } else {
            if (lost_steps >= kMaxLostSteps) {
                break;
            }
        }

        const double cur_est_dist = std::max(rem_dist_720, 85.0);
        double safe_walk_px = fish_visible
            ? (cur_est_dist - ideal_dist_720)
            : std::max(85.0, cur_est_dist - ideal_dist_720);

        // 腐蚀 1px 剔除脚边薄浪泡沫，允许角色贴近真实水岸线（shore_dist<=24px 才停步），避免停在干沙滩。
        if (water_mask_fn) {
            if (last_frame.empty()) {
                if (auto cap = ctx.frames->capture(); cap.ok() && !cap.value.empty()) {
                    last_frame = std::move(cap.value);
                }
            }
            if (!last_frame.empty()) {
                last_raw_wmask = water_mask_fn(last_frame.view());
                if (!last_raw_wmask.empty()) {
                    const Image wmask = erode_mask_3x3(last_raw_wmask.view());
                    const double ahead_water = sample_mask_ratio(wmask.view(), 640.0 + commit_ux * 24.0, 420.0 + commit_uy * 24.0, 12.0);
                    double shore_dist_720 = cur_est_dist;
                    const double ray_max = std::min(cur_est_dist, 340.0);
                    for (double r = 16.0; r <= ray_max; r += 6.0) {
                        if (sample_mask_ratio(wmask.view(), 640.0 + commit_ux * r, 420.0 + commit_uy * r, 6.0) >= 0.50) {
                            shore_dist_720 = r;
                            break;
                        }
                    }
                    if (ahead_water >= 0.55 || shore_dist_720 <= 24.0) {
                        out.hit_waterline = true;
                        if (fish_visible) {
                            detail::emit_info(ctx, "俯视角估距 " + std::to_string(static_cast<int>(std::lround(cur_est_dist))) +
                                                       "px，前方已紧贴水岸线（岸距 " +
                                                       std::to_string(static_cast<int>(std::lround(shore_dist_720))) +
                                                       "px），停止继续靠前");
                        }
                        break;
                    }
                    const double shore_limit_px = std::max(0.0, shore_dist_720 - 18.0);
                    if (shore_limit_px < 32.0 || (shore_limit_px / 310.0) < 0.12) {
                        out.hit_waterline = true;
                        break;
                    }
                    safe_walk_px = std::min(safe_walk_px, shore_limit_px);
                }
            }
        }

        // 外圈满推（0.98 >= 0.90 跳过 VirtualJoystick::push 中点慢走）+ 放宽单步上限至 165/185px，
        // 在水岸射线 shore_limit_px 硬保护下实现贴岸一步到位，消除 2~3 步反复碎挪。
        const bool gentle_approach = (trigger_dist_720 >= 270.0) || (max_steps <= 2 && trigger_dist_720 >= 200.0);
        const double max_move_px = gentle_approach ? 165.0 : 185.0;
        const double max_step_dur = gentle_approach ? 0.48 : 0.54;
        const double move_px = std::clamp(safe_walk_px, 32.0, max_move_px);
        const double step_dur = std::clamp(move_px / 310.0, 0.12, max_step_dur);
        const double move_angle = std::atan2(commit_uy, commit_ux);
        if (step == 0) {
            detail::emit_info(ctx, "俯视角估算鱼影距离 " + std::to_string(static_cast<int>(std::lround(cur_est_dist))) +
                                       "px（超出移动端舒适抛竿范围 " +
                                       std::to_string(static_cast<int>(std::lround(trigger_dist_720))) +
                                       "px），沿鱼影方向靠岸走近 " +
                                       std::to_string(static_cast<int>(std::lround(step_dur * 1000.0))) + "ms");
        } else if (!fish_visible && !logged_lost_pursuit) {
            logged_lost_pursuit = true;
            detail::emit_info(ctx, "追近途中鱼影暂隐，继续沿鱼影方向跟进寻觅……");
        }

        Image prev_step_frame = last_frame;
        if (!stick.step_move(move_angle, 0.98, step_dur, /*release_after=*/true)) {
            out.stalled = true;
            break;
        }
        ++out.steps_taken;
        ctx.clock->sleep_s(gentle_approach ? 0.03 : 0.045);
        if (ctx.should_stop()) break;

        auto cap = ctx.frames->capture();
        if (!cap.ok() || cap.value.empty()) break;
        last_frame = std::move(cap.value);

        // 去水陆地帧差判定无效/微小移动：单步 <2.0 直接判硬顶空气墙/静止帧，连续 2 步 <3.5 判微小移动提前收手。
        if (!prev_step_frame.empty()) {
            const double land_motion = quick_land_motion(prev_step_frame.view(), last_frame.view(), last_raw_wmask.view());
            if (land_motion < 2.0) {
                out.stalled = true;
                break;
            }
            if (land_motion < 3.5) {
                if (++tiny_move_streak >= 2) {
                    out.stalled = true;
                    break;
                }
            } else {
                tiny_move_streak = 0;
                saw_real_motion = true;
            }
        }

        const auto fresh = detect_fn(last_frame.view());
        const double pred_x = static_cast<double>(target.cx) - commit_ux * move_px * 0.85 * s;
        const double pred_y = static_cast<double>(target.cy) - commit_uy * move_px * 0.85 * s;
        const FishShadow* best_f = fresh.empty()
            ? nullptr
            : match_fish_after_step(fresh, pred_x, pred_y, /*recovering_from_lost=*/!fish_visible);
        if (best_f != nullptr) {
            target = *best_f;
            const double new_dist_720 = estimate_topdown_fish_dist_720(*ctx.mapper, {target.cx, target.cy});
            if (!fish_visible) {
                detail::emit_info(ctx, "沿鱼影方向跟进后重新锁定鱼影（估距 " +
                                           std::to_string(static_cast<int>(std::lround(new_dist_720))) + "px）");
            }
            fish_visible = true;
            lost_steps = 0;
            logged_lost_pursuit = false;
            rem_dist_720 = new_dist_720;
            out.final_dist_720 = new_dist_720;
            // 与历史最近实测距离比较：净拉近不足 15px 记 1 次无效推进，连续 2 次立刻收手不再空走。
            if ((best_seen_dist_720 - new_dist_720) < 15.0) {
                if (++no_progress_streak >= 2) {
                    out.stalled = true;
                    {
                        // 净拉近不足 15px 连续 2 次：追近跟影推不动的真"卡住"，单独标记为 approach_no_progress
                        JsonValue shot_meta = JsonValue::object();
                        shot_meta.set("best_dist_720", best_seen_dist_720);
                        shot_meta.set("final_dist_720", new_dist_720);
                        shot_meta.set("streak", no_progress_streak);
                        detail::emit_shot(ctx, "stuck", "approach_no_progress", "approach_no_progress", &shot_meta);
                    }
                    break;
                }
            } else {
                best_seen_dist_720 = new_dist_720;
                no_progress_streak = 0;
            }
        } else {
            fish_visible = false;
            ++lost_steps;
            out.lost_steps = lost_steps;
            target.cx = std::clamp(static_cast<int>(std::lround(pred_x)), safe.x + 8, safe.right() - 8);
            target.cy = std::clamp(static_cast<int>(std::lround(pred_y)), safe.y + 8, safe.bottom() - 8);
            rem_dist_720 = std::max(0.0, rem_dist_720 - move_px * 0.85);
            out.final_dist_720 = rem_dist_720;
        }
    }

    // 若追近结束时鱼影仍隐匿，先原地静候一拍复检；若估算已进入 <=305px 舒适射程则直接交给抛竿瞄准镜复核，仅在仍偏远时微扫寻鱼。
    if (!fish_visible && !ctx.should_stop() && out.steps_taken > 0) {
        ctx.clock->sleep_s(0.04);
        auto try_pick = [&](const ImageView& view) -> bool {
            const auto fresh = detect_fn(view);
            if (fresh.empty()) return false;
            const FishShadow* best_f = match_fish_after_step(
                fresh, center_x, safe.y + 260.0 * s, /*recovering_from_lost=*/true);
            if (best_f == nullptr) return false;
            target = *best_f;
            out.final_dist_720 = estimate_topdown_fish_dist_720(*ctx.mapper, {target.cx, target.cy});
            fish_visible = true;
            return true;
        };
        if (auto c0 = ctx.frames->capture(); c0.ok() && !c0.value.empty() && try_pick(c0.value.view())) {
            detail::emit_info(ctx, "停步复检重新锁定鱼影（估距 " +
                                       std::to_string(static_cast<int>(std::lround(out.final_dist_720))) + "px）");
        } else if (saw_real_motion && out.final_dist_720 > 305.0 && !ctx.should_stop()) {
            double peek_net_dx = 0.0;
            const double peek_moves[2] = {205.0, -410.0};
            for (double pdx : peek_moves) {
                if (ctx.should_stop()) break;
                (void)stick.drag_camera(pdx, 0.0, 4, 0.015, /*resume_move=*/false);
                peek_net_dx += pdx;
                ctx.clock->sleep_s(0.09);
                if (auto cp = ctx.frames->capture(); cp.ok() && !cp.value.empty() && try_pick(cp.value.view())) {
                    detail::emit_info(ctx, "沿鱼影方向左右微扫找回鱼影（估距 " +
                                               std::to_string(static_cast<int>(std::lround(out.final_dist_720))) + "px）");
                    break;
                }
            }
            if (fish_visible) {
                if (io_cam_dx != nullptr) *io_cam_dx += peek_net_dx;
            } else if (!ctx.should_stop() && std::abs(peek_net_dx) >= 1.0) {
                (void)stick.drag_camera(-peek_net_dx, 0.0, 4, 0.015, /*resume_move=*/false);
            }
        }
        // 复检/微扫重新锁定且未抵岸未卡滞时，若仍偏远 (>max(245, trigger_dist_720)) 补 1 步快速跟进拉入抛竿舒适区；
        // 补步前同样执行水岸线安全预算校验，步后先清空旧可见态并仅在重新检出时恢复 fish_visible。
        const double extra_step_thresh = std::max(245.0, trigger_dist_720);
        if (fish_visible && !out.hit_waterline && !out.stalled && out.final_dist_720 > extra_step_thresh && !ctx.should_stop()) {
            const double dx_f = (static_cast<double>(target.cx) - center_x) / s;
            const double dy_f = (static_cast<double>(target.cy) - player_y) / s;
            const double df = std::hypot(dx_f, dy_f);
            if (df > 1.0) {
                const double ux_f = dx_f / df;
                const double uy_f = dy_f / df;
                double safe_extra_px = df - ideal_dist_720;
                if (water_mask_fn) {
                    if (auto wcap = ctx.frames->capture(); wcap.ok() && !wcap.value.empty()) {
                        last_frame = std::move(wcap.value);
                        last_raw_wmask = water_mask_fn(last_frame.view());
                        if (!last_raw_wmask.empty()) {
                            const Image wmask = erode_mask_3x3(last_raw_wmask.view());
                            const double ahead_water =
                                sample_mask_ratio(wmask.view(), 640.0 + ux_f * 24.0, 420.0 + uy_f * 24.0, 12.0);
                            double shore_dist_720 = df;
                            const double ray_max = std::min(df, 340.0);
                            for (double r = 16.0; r <= ray_max; r += 6.0) {
                                if (sample_mask_ratio(wmask.view(), 640.0 + ux_f * r, 420.0 + uy_f * r, 6.0) >= 0.50) {
                                    shore_dist_720 = r;
                                    break;
                                }
                            }
                            const double shore_limit_px = std::max(0.0, shore_dist_720 - 18.0);
                            if (ahead_water >= 0.55 || shore_dist_720 <= 24.0 ||
                                shore_limit_px < 32.0 || (shore_limit_px / 310.0) < 0.12) {
                                out.hit_waterline = true;
                            } else {
                                safe_extra_px = std::min(safe_extra_px, shore_limit_px);
                            }
                        }
                    }
                }
                if (!out.hit_waterline && safe_extra_px >= 32.0 && (safe_extra_px / 310.0) >= 0.12) {
                    const double dur_f = std::clamp(safe_extra_px / 310.0, 0.12, 0.42);
                    if (stick.step_move(std::atan2(uy_f, ux_f), 0.98, dur_f, /*release_after=*/true)) {
                        ++out.steps_taken;
                        fish_visible = false;
                        ctx.clock->sleep_s(0.04);
                        if (auto cf = ctx.frames->capture(); cf.ok() && !cf.value.empty()) {
                            (void)try_pick(cf.value.view());
                        }
                    } else {
                        out.stalled = true;
                    }
                }
            }
        }
    }

    out.reacquired = fish_visible;
    if (fish_visible) {
        out.final_dist_720 = estimate_topdown_fish_dist_720(*ctx.mapper, {target.cx, target.cy});
    }
    const double approach_s = std::max(0.0, ctx.clock->now_s() - approach_t0);
    if (FishingFunnel* af = active_fishing_funnel()) {
        af->record_stage_s(FunnelStage::AlignApproach, approach_s);
    }
    PETIT_DBG_LOG(ctx, "[TELEM][APPROACH] algo=" + std::string(active_fishing_algo()) +
                           " ms=" + std::to_string(static_cast<int>(std::lround(approach_s * 1000.0))) +
                           " steps=" + std::to_string(out.steps_taken) +
                           " lost=" + std::to_string(out.lost_steps) +
                           " water=" + std::to_string(out.hit_waterline ? 1 : 0) +
                           " stall=" + std::to_string(out.stalled ? 1 : 0) +
                           " reacq=" + std::to_string(out.reacquired ? 1 : 0) +
                           " dist=" + std::to_string(static_cast<int>(std::lround(approach_init_d))) +
                           "->" + std::to_string(static_cast<int>(std::lround(out.final_dist_720))) + "px");
    return out;
}

} // namespace petit::patrol_internal
