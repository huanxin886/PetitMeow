#include "patrol_internal.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace petit {

namespace detail {

bool is_oblique_foot_travel_progress(bool boulder_blocking_front,
                                     int inliers,
                                     double dx_1280,
                                     double dy_1280,
                                     double eff_dt) {
    if (boulder_blocking_front || inliers < 12 || dy_1280 < 20.0 || eff_dt <= 1e-6) {
        return false;
    }
    const double foot_travel = std::hypot(dx_1280, dy_1280);
    const double foot_speed = foot_travel / eff_dt;
    return foot_travel >= 90.0 && foot_speed >= 30.0;
}

// R20-B：低纹理平滑浅滩在误重按后可能 4.0s 内无 ORB 匹配；
// 仅在开阔浅滩 (tidal_ratio >= 0.35)、无巨石/无地标告警/无摇杆空圈/非陆地静止，
// 且重按后实测累计 >= 2 拍确认前向光流推进时才清除 post_reseat 熔断计时，其余场景 4.0s 底线零放松。
bool should_clear_post_reseat_on_tidal_flow(bool on_tidal_flat,
                                            double tidal_ratio,
                                            bool boulder_blocking_front,
                                            bool place_warned,
                                            bool joy_vis_idle,
                                            bool land_stationary,
                                            int post_reseat_fwd_count,
                                            double last_confirmed_fwd_progress_t,
                                            double place_reseat_wall_t) {
    return on_tidal_flat &&
           (tidal_ratio >= 0.35) &&
           !boulder_blocking_front &&
           !place_warned &&
           !joy_vis_idle &&
           !land_stationary &&
           (post_reseat_fwd_count >= 2) &&
           (place_reseat_wall_t > 0.0) &&
           (last_confirmed_fwd_progress_t > place_reseat_wall_t);
}

// R20-C：非码头浅滩凹湾轻绕的前走腿遇水安全停步 (GuardWalkStatus::Ocean) 时，
// 仅当 !avoid_pier、处于浅滩、海面占比 >= 0.10 且前方无巨石死角（L/R 对称）才视作成功绕弯；
// avoid_pier == true 的木码头绕桥路径 100% 保持原严审契约。
bool should_accept_tidal_bypass_ocean_turn(bool avoid_pier,
                                           const CoastalSceneSegment& sc,
                                           const Close3DBoulderHit& b3d,
                                           OceanSide side) {
    if (avoid_pier || !sc.on_tidal_flat || sc.ocean.ocean_ratio < 0.10) {
        return false;
    }
    const double inland_lane_walkable =
        (side == OceanSide::Left) ? b3d.right_walkable : b3d.left_walkable;
    const bool boulder_deadend =
        b3d.detected ||
        (b3d.area_px_720 >= 22000 && b3d.center_rock >= 0.20 && inland_lane_walkable < 0.18) ||
        (b3d.area_px_720 >= 28000 && b3d.left_walkable < 0.18 && b3d.right_walkable < 0.18 &&
         b3d.v_span >= 36.0);
    return !boulder_deadend;
}

PatrolGroundMotionEval evaluate_patrol_ground_motion(bool commanded_walk,
                                                     bool land_ok,
                                                     double land_mad,
                                                     double land_shift,
                                                     double mot,
                                                     double sdx,
                                                     double sdy,
                                                     double window_yaw_dx,
                                                     double deg_per_px,
                                                     bool land_observable) noexcept {
    PatrolGroundMotionEval ev{};
    ev.had_cam_yaw = (std::abs(window_yaw_dx) >= 10.0);
    if (mot >= 0.5 && std::abs(window_yaw_dx) >= 12.0) {
        ev.curved_prog_px = curved_forward_progress_px(sdx, sdy, window_yaw_dx * std::max(0.05, deg_per_px));
    }
    // 02-01: 必须使用有符号 sdy >= 8.0（前进时地面向下滚动为正），杜绝倒退/晃动负 sdy 冒充前向推进。
    ev.genuine_fwd_scroll = (sdy >= 8.0) && (!ev.had_cam_yaw || (sdy >= 0.25 * std::abs(sdx)));
    ev.curved_moving = (mot >= 0.5 && ev.genuine_fwd_scroll && ev.curved_prog_px >= 8.0);
    ev.confirmed_fwd_this_step =
        commanded_walk && (ev.curved_moving || (land_ok && land_mad >= 2.2 && ev.genuine_fwd_scroll));
    ev.land_stationary =
        commanded_walk && !ev.curved_moving && land_ok && land_observable &&
        (land_mad < 1.85 || (land_shift < 4.0 && land_mad < 2.5));
    // 纯水平摆镜停滞：横向平移显著且纵向零滚动 (|sdy| < 8.0)，避免高速滚动周期混叠产生负 sdy 时被误判为水平摆镜停滞。
    ev.pure_horiz_yaw_stall = (std::abs(sdx) >= 8.0 && std::abs(sdy) < 8.0);
    return ev;
}

// 09-L：无裸指针依赖的单帧像素内容摘要（FNV-1a 64-bit 网格采样），彻底杜绝堆地址复用引发的旧帧缓存误命中。
std::uint64_t compute_frame_scene_cache_hash(const ImageView& rf) noexcept {
    if (rf.empty() || rf.width() <= 0 || rf.height() <= 0 || rf.channels() <= 0) {
        return 0u;
    }
    std::uint64_t h = 14695981039346656037ULL;
    auto mix = [&](std::uint64_t v) noexcept {
        h ^= v;
        h *= 1099511628211ULL;
    };
    const int w = rf.width();
    const int h_px = rf.height();
    const int ch = rf.channels();
    mix(static_cast<std::uint64_t>(w));
    mix(static_cast<std::uint64_t>(h_px));
    mix(static_cast<std::uint64_t>(ch));
    const int grid_x = 16;
    const int grid_y = 9;
    for (int gy = 0; gy < grid_y; ++gy) {
        const int y = std::clamp((gy * (h_px - 1)) / std::max(1, grid_y - 1), 0, h_px - 1);
        const std::uint8_t* row = rf.row(y);
        for (int gx = 0; gx < grid_x; ++gx) {
            const int x = std::clamp((gx * (w - 1)) / std::max(1, grid_x - 1), 0, w - 1);
            const std::uint8_t* p = row + static_cast<std::size_t>(x) * static_cast<std::size_t>(ch);
            std::uint64_t px = static_cast<std::uint64_t>(p[0]);
            if (ch >= 2) px |= (static_cast<std::uint64_t>(p[1]) << 8);
            if (ch >= 3) px |= (static_cast<std::uint64_t>(p[2]) << 16);
            mix(px);
        }
    }
    return h;
}

// 02-31：河钓两帧确认同鱼邻域距离配对（与海钓 160px@720p 口径一致），严防不同位置噪点累加误确认。
std::optional<FishShadow> update_river_fish_confirm_streak(int& streak,
                                                           std::optional<Point>& last_pt,
                                                           const std::vector<FishShadow>& fishes,
                                                           double scale,
                                                           double max_dist_720) {
    if (fishes.empty()) {
        streak = 0;
        last_pt.reset();
        return std::nullopt;
    }
    const double s = std::max(0.25, scale);
    const double max_dist = std::max(16.0, max_dist_720) * s;
    if (last_pt.has_value()) {
        const FishShadow* best = nullptr;
        double best_d = max_dist + 1.0;
        for (const auto& f : fishes) {
            const double d = std::hypot(static_cast<double>(f.cx - last_pt->x),
                                        static_cast<double>(f.cy - last_pt->y));
            if (d <= max_dist && d < best_d) {
                best_d = d;
                best = &f;
            }
        }
        if (best != nullptr) {
            ++streak;
            last_pt = Point{best->cx, best->cy};
            if (streak >= 2) {
                return *best;
            }
            return std::nullopt;
        }
    }
    streak = 1;
    last_pt = Point{fishes.front().cx, fishes.front().cy};
    return std::nullopt;
}

std::pair<double, double> estimate_inland_shift_720_for_test(const ImageView& prev_bgr,
                                                             const ImageView& cur_bgr,
                                                             OceanSide side) {
    return patrol_internal::estimate_inland_shift_720(prev_bgr, cur_bgr, side);
}

} // namespace detail

namespace patrol_internal {

void NavMotionTracker::init(nav::NavSession& session, double start_t) {
    nav = &session;
    last_t = start_t;
    override_rev = session.active() ? session.overrides().revision : 0;
}

void NavMotionTracker::flush_yaw() {
    if (nav && nav->active() && pending_cam_dx != 0.0) {
        nav::record_cam_drag_yaw(*nav, pending_cam_dx);
        pending_cam_dx = 0.0;
    }
}

void NavMotionTracker::reset(double now_s) {
    flush_yaw();
    prev_frame = {};
    was_moving = false;
    was_pulse = false;
    last_t = now_s;
}

void NavMotionTracker::begin_tick(const Image& cur_frame, double now_s, bool passive) {
    if (!nav || !nav->active()) return;
    if (was_moving) {
        if (passive && !prev_frame.empty() &&
            prev_frame.width() == cur_frame.width() && prev_frame.height() == cur_frame.height() &&
            prev_frame.channels() == cur_frame.channels() &&
            std::equal(prev_frame.data(), prev_frame.data() + prev_frame.byte_size(), cur_frame.data())) {
            pending_cam_dx = 0;
            reset(now_s);
            return;
        }
        const double dt_s = was_pulse ? kAccessibilityPushDtS : std::clamp(now_s - last_t, 0.0, 2.0);
        if (dt_s > 0.0) {
            nav::MotionCommand cmd{};
            cmd.dt_s = dt_s;
            cmd.moving = true;
            cmd.sprinting = was_sprinting;
            cmd.move_rel_deg = nav::stick_angle_to_rel_deg(move_angle);
            cmd.move_magnitude = move_mag;
            cmd.camera_dx_px = pending_cam_dx;
            pending_cam_dx = 0.0;
            (void)nav->record_motion(prev_frame, cur_frame, cmd);
        } else {
            flush_yaw();
            nav->poll_overrides();
        }
        was_moving = false;
        was_pulse = false;
    } else {
        flush_yaw();
        nav->poll_overrides();
    }
    prev_frame = {};
    if (nav->overrides().revision != override_rev) {
        override_rev = nav->overrides().revision;
        recovery_cooldown_until = -1e9;
        recovery_stalls = 0;
    }
    last_t = now_s;
}

void NavMotionTracker::end_tick(const VirtualJoystick& stick,
                                bool discrete_step,
                                bool commanded_walk,
                                double walk_angle,
                                double walk_mag,
                                Image&& cur_frame,
                                double now_s,
                                bool sprinting) {
    if (!nav || !nav->active()) return;
    const bool moving_now = stick.is_multitouch() ? stick.is_moving() : commanded_walk;
    if (discrete_step || !moving_now) {
        reset(now_s);
        return;
    }
    was_moving = true;
    was_sprinting = sprinting;
    was_pulse = !stick.is_multitouch();
    move_angle = stick.is_multitouch() ? stick.current_angle_rad() : walk_angle;
    move_mag = stick.is_multitouch() ? stick.current_magnitude() : walk_mag;
    prev_frame = std::move(cur_frame);
    last_t = now_s;
}

void NavMotionTracker::flush_final(double now_s) {
    if (!nav || !nav->active()) return;
    if (was_moving) {
        const double dt_s = was_pulse ? kAccessibilityPushDtS : std::clamp(now_s - last_t, 0.0, 2.0);
        if (dt_s > 0.0) {
            const Image empty;
            nav::MotionCommand cmd{};
            cmd.dt_s = dt_s;
            cmd.moving = true;
            cmd.sprinting = was_sprinting;
            cmd.move_rel_deg = nav::stick_angle_to_rel_deg(move_angle);
            cmd.move_magnitude = move_mag;
            cmd.camera_dx_px = pending_cam_dx;
            pending_cam_dx = 0.0;
            (void)nav->record_motion(empty, empty, cmd);
        }
        was_moving = false;
        was_pulse = false;
    }
    flush_yaw();
    prev_frame = {};
}

std::pair<double, double> estimate_inland_shift_720(const ImageView& prev_bgr,
                                                    const ImageView& cur_bgr,
                                                    OceanSide side) {
    if (prev_bgr.empty() || cur_bgr.empty() || prev_bgr.width() != cur_bgr.width() ||
        prev_bgr.height() != cur_bgr.height() || prev_bgr.channels() < 3 || cur_bgr.channels() < 3) {
        return {0.0, 0.0};
    }
    constexpr int kW = 160;
    constexpr int kH = 360; // 纵向 2px@720p 精修分辨率，避免 8px 粗网格在周期波纹半周期处向上/负向混叠
    const int src_w = prev_bgr.width();
    const int src_h = prev_bgr.height();
    auto sample_gray = [&](const ImageView& src, std::vector<std::uint8_t>& dst) {
        dst.resize(static_cast<std::size_t>(kW * kH));
        for (int y = 0; y < kH; ++y) {
            const int sy = std::clamp((y * src_h) / kH, 0, src_h - 1);
            const std::uint8_t* row = src.row(sy);
            for (int x = 0; x < kW; ++x) {
                const int sx = std::clamp((x * src_w) / kW, 0, src_w - 1);
                const std::uint8_t* p = row + sx * src.channels();
                dst[static_cast<std::size_t>(y * kW + x)] =
                    static_cast<std::uint8_t>((p[0] * 29 + p[1] * 150 + p[2] * 77) >> 8);
            }
        }
    };
    std::vector<std::uint8_t> gp, gc;
    sample_gray(prev_bgr, gp);
    sample_gray(cur_bgr, gc);

    const int x0 = (side == OceanSide::Left) ? 88 : 16;
    const int x1 = (side == OceanSide::Left) ? 144 : 72;
    const int y0 = 20 * 4;
    const int y1 = 70 * 4;
    constexpr int kR = 6;        // 横向 ±48px (1/8 尺度)
    constexpr int kMinDy = -24;  // 向上/后退 -48px (2px 尺度，y0+kMinDy=56>=0)
    // 02-01: 疾跑状态 0.4~1.1s 窗口真实向下前滚可达 +50~+128px，扩至 +64 (+128px@720p，y_max+64=336<360)，保持 L/R 严格对称。
    constexpr int kMaxDy = 64;

    // 固定无 HUD 采样域（向内收缩 kR=6 保护边距，且 L/R 严格按 x'=158-x 镜像对称），
    // 1) 防止静态左下摇杆/右下动作键的高对比度边缘在光滑低纹理沙滩上把块匹配死锁在 (0,0)；
    // 2) 保证所有 (dx, dy) 在完全相同的静态像素集合上求 SAD，杜绝采样域随偏移变化在纯竖条纹理上引入虚假纵向位移。
    auto is_hud_or_avatar_margin = [](int x, int y90) noexcept -> bool {
        if ((x <= 54 || x >= 104) && y90 >= 33) return true;
        if ((x <= 40 || x >= 118) && y90 <= 37) return true;
        if (x >= 68 && x <= 90 && y90 >= 30 && y90 <= 66) return true;
        return false;
    };
    std::vector<std::pair<int, int>> sample_pts;
    sample_pts.reserve(256);
    for (int y = y0; y < y1; y += 8) {
        const int y90 = y / 4;
        for (int x = x0; x < x1; x += 2) {
            if (!is_hud_or_avatar_margin(x, y90)) {
                sample_pts.emplace_back(x, y);
            }
        }
    }
    if (sample_pts.size() < 32u) {
        return {0.0, 0.0};
    }

    auto compute_sad = [&](int dx, int dy) -> double {
        double sad = 0.0;
        for (const auto& [x, y] : sample_pts) {
            sad += std::abs(static_cast<int>(gc[static_cast<std::size_t>((y + dy) * kW + (x + dx))]) -
                            static_cast<int>(gp[static_cast<std::size_t>(y * kW + x)]));
        }
        return sad;
    };
    auto dist2_720 = [](int dx, int dy) noexcept -> int {
        const int px = dx * 8;
        const int py = dy * 2;
        return px * px + py * py;
    };
    auto is_better = [&](double sad, int dx, int dy, double cur_sad, int cur_dx, int cur_dy) noexcept -> bool {
        if (sad < cur_sad) return true;
        if (sad > cur_sad) return false;
        const int d2 = dist2_720(dx, dy);
        const int cd2 = dist2_720(cur_dx, cur_dy);
        if (d2 != cd2) return d2 < cd2;
        return dy > cur_dy;
    };

    const double zero_sad = compute_sad(0, 0);
    double best_sad = zero_sad;
    int best_dx = 0;
    int best_dy = 0;

    // 阶段 1：横向 8px / 纵向 4px 网格分别记录正向 (dy>0) 与负向 (dy<0) 最优候选，再做 ±2px 精修。
    double coarse_pos_sad = 1e30;
    int coarse_pos_dx = 0;
    int coarse_pos_dy = 2;
    double coarse_neg_sad = 1e30;
    int coarse_neg_dx = 0;
    int coarse_neg_dy = -2;
    for (int dy = kMinDy; dy <= kMaxDy; dy += 2) {
        for (int dx = -kR; dx <= kR; ++dx) {
            if (dx == 0 && dy == 0) continue;
            const double sad = compute_sad(dx, dy);
            if (is_better(sad, dx, dy, best_sad, best_dx, best_dy)) {
                best_sad = sad;
                best_dx = dx;
                best_dy = dy;
            }
            if (dy > 0) {
                if (is_better(sad, dx, dy, coarse_pos_sad, coarse_pos_dx, coarse_pos_dy)) {
                    coarse_pos_sad = sad;
                    coarse_pos_dx = dx;
                    coarse_pos_dy = dy;
                }
            } else if (dy < 0) {
                if (is_better(sad, dx, dy, coarse_neg_sad, coarse_neg_dx, coarse_neg_dy)) {
                    coarse_neg_sad = sad;
                    coarse_neg_dx = dx;
                    coarse_neg_dy = dy;
                }
            }
        }
    }
    auto refine_vertical = [&](int cx, int cy) {
        const int lo = std::max(kMinDy, cy - 1);
        const int hi = std::min(kMaxDy, cy + 1);
        for (int dy = lo; dy <= hi; ++dy) {
            if (cx == 0 && dy == 0) continue;
            const double sad = compute_sad(cx, dy);
            if (is_better(sad, cx, dy, best_sad, best_dx, best_dy)) {
                best_sad = sad;
                best_dx = cx;
                best_dy = dy;
            }
        }
    };
    if (coarse_pos_sad < 1e29) {
        refine_vertical(coarse_pos_dx, coarse_pos_dy);
    }
    if (coarse_neg_sad < 1e29) {
        refine_vertical(coarse_neg_dx, coarse_neg_dy);
    }
    // 周期纹理（如浅滩波纹）跨越半波长时，正前向与负向别名的 SAD 等价且幅度接近，仅因最小距离偏置误选负向；
    // 仅在负向镜像半周期窗口 [|neg|-8px, |neg|+16px] 内存在与 best_sad 落差 <= zero_sad*2% 的等价正向解时择优前向，
    // 免疫 2 倍谐波干扰，且真实非周期后退与小步后退绝不翻转。
    if (best_dy < 0) {
        const int nyq_lo = std::max(1, -best_dy - 4);
        const int nyq_hi = std::min(kMaxDy, -best_dy + 8);
        double nyq_pos_sad = 1e30;
        int nyq_pos_dy = 0;
        for (int dy = nyq_lo; dy <= nyq_hi; ++dy) {
            const double sad = compute_sad(best_dx, dy);
            if (is_better(sad, best_dx, dy, nyq_pos_sad, best_dx, nyq_pos_dy)) {
                nyq_pos_sad = sad;
                nyq_pos_dy = dy;
            }
        }
        if (nyq_pos_dy > 0 && nyq_pos_sad <= best_sad + zero_sad * 0.02) {
            best_sad = nyq_pos_sad;
            best_dy = nyq_pos_dy;
        }
    }
    // 平坦/无纹理或纯整体亮暗闪动时，各偏移 SAD 基本一致，必须返回 (0,0) 而非首个角点 (-kR,-kR) 伪位移。
    if ((best_dx != 0 || best_dy != 0) && best_sad >= zero_sad * 0.94) {
        return {0.0, 0.0};
    }
    // 160x360 -> 1280x720 缩放倍率 (8.0, 2.0)。
    return {static_cast<double>(best_dx) * 8.0, static_cast<double>(best_dy) * 2.0};
}

double inland_ground_motion_mad(const ImageView& prev_bgr,
                                const ImageView& cur_bgr,
                                const ImageView& water_mask_small,
                                bool* out_valid,
                                bool trim_top_quarter) {
    if (out_valid != nullptr) {
        *out_valid = false;
    }
    if (prev_bgr.empty() || cur_bgr.empty() || prev_bgr.width() != cur_bgr.width() ||
        prev_bgr.height() != cur_bgr.height() || prev_bgr.channels() < 3 || cur_bgr.channels() < 3) {
        return 10.0;
    }
    const int w = prev_bgr.width();
    const int h = prev_bgr.height();
    const int ch = prev_bgr.channels();
    const int mw = water_mask_small.width();
    const int mh = water_mask_small.height();
    std::vector<double> samples;
    samples.reserve(216);
    for (int gy = 0; gy < 12; ++gy) {
        const int pct_y = 20 + gy * 4; // y ∈ [20%, 64%] 避开顶栏与底部按钮
        const int y = std::clamp((h * pct_y) / 100, 0, h - 1);
        const std::uint8_t* ra = prev_bgr.row(y);
        const std::uint8_t* rb = cur_bgr.row(y);
        const int my = (mh > 0) ? std::clamp((y * mh) / std::max(1, h), 0, mh - 1) : -1;
        for (int gx = 0; gx < 18; ++gx) {
            const int pct_x = 16 + gx * 4; // x ∈ [16%, 84%] 严格左右对称采样
            // 左右镜像屏蔽四角 HUD 区（下角 x<=33% 或 x>=67% 且 y>=48%，上角 x<=27% 或 x>=73% 且 y<=34%）与角色躯干区
            if ((pct_x <= 33 || pct_x >= 67) && pct_y >= 48) continue;
            if ((pct_x <= 27 || pct_x >= 73) && pct_y <= 34) continue;
            if (pct_x >= 42 && pct_x <= 58 && pct_y >= 40 && pct_y <= 76) continue;

            const int x = std::clamp((w * pct_x) / 100, 0, w - 1);
            if (!water_mask_small.empty() && mw > 0 && my >= 0) {
                const int mx = std::clamp((x * mw) / std::max(1, w), 0, mw - 1);
                bool near_water = false;
                // 扩宽至 ±3px (320w ≈ ±12px@720p) 剔除拍岸浪花翻涌边缘，防止原地静止被浪花拉高陆地 MAD。
                for (int dy = -3; dy <= 3 && !near_water; ++dy) {
                    const std::uint8_t* wrow = water_mask_small.row(std::clamp(my + dy, 0, mh - 1));
                    for (int dx = -3; dx <= 3; ++dx) {
                        if (wrow[std::clamp(mx + dx, 0, mw - 1)] != 0) {
                            near_water = true;
                            break;
                        }
                    }
                }
                if (near_water) continue;
            }
            const std::size_t off = static_cast<std::size_t>(x) * static_cast<std::size_t>(ch);
            const double d = (std::abs(static_cast<int>(ra[off + 0]) - static_cast<int>(rb[off + 0])) +
                              std::abs(static_cast<int>(ra[off + 1]) - static_cast<int>(rb[off + 1])) +
                              std::abs(static_cast<int>(ra[off + 2]) - static_cast<int>(rb[off + 2]))) /
                             3.0;
            samples.push_back(d);
        }
    }
    if (samples.size() >= 12u) {
        if (out_valid != nullptr) {
            *out_valid = true;
        }
        // 绕桥强浪场景启用 75% 截尾均值剔除最高 25% 浪花/飞鸟离群尖峰；主巡航默认保留全样本均值以保持低纹理沙滩移动灵敏度。
        std::size_t keep = samples.size();
        if (trim_top_quarter) {
            std::sort(samples.begin(), samples.end());
            keep = std::max<std::size_t>(1u, (samples.size() * 3u) / 4u);
        }
        double sum_d = 0.0;
        for (std::size_t i = 0; i < keep; ++i) {
            sum_d += samples[i];
        }
        return sum_d / static_cast<double>(keep);
    }
    return 10.0;
}

// 绕障与归岸对称运动估计：当有效纯陆地采样点充足 (>=12) 时直接使用抗浪花截尾纯陆地 MAD，
// 严禁被未遮水面的 coastal_scene_motion 经 std::max 反向拉高导致原地站桩漏检；仅纯水面无陆地时回退 base_mot。
double symmetric_bypass_scene_motion(const ImageView& prev_bgr,
                                     const ImageView& cur_bgr,
                                     OceanSide side,
                                     const ImageView& water_mask_small) {
    bool land_ok = false;
    const double land_mot =
        inland_ground_motion_mad(prev_bgr, cur_bgr, water_mask_small, &land_ok, /*trim_top_quarter=*/true);
    if (land_ok) {
        return land_mot;
    }
    return coastal_scene_motion(prev_bgr, cur_bgr, side);
}

} // namespace patrol_internal

} // namespace petit
