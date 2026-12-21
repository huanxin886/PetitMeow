#include "petit/tasks_v2.hpp"
#include "task_internal.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <deque>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <tuple>

#include "petit/cast_adaptive_v2.hpp"
#include "petit/cast_calibration.hpp"
#include "petit/fish_tracker.hpp"
#include "petit/fishing_funnel.hpp"
#include "petit/json_lite.hpp"
#include "petit/virtual_joystick.hpp"
#include "petit/water_vision.hpp"

namespace petit {

namespace {

// 必须跨抛竿/跨任务调用保留：内部严格隔离单竿临时倍率与 5-sample 滚动中位数稳定倍率，
// 并按 (strategy, width, height) 持久化至可写 overrides 缓存目录。
CastAdaptiveCalibrator g_reticle_aim_calib;

// Round 21: v037 纯内存会话级各向异性增益先验（不落盘、按分辨率与物理规格隔离、仅由干净 HitCast 轴观测喂入）。
// 解决实机 720P 虚拟屏真实 kx≈1.1~1.5、ky≈1.0~1.25 低于标称 1.72 导致每竿首跳固定欠冲 35~50% 的问题。
class V037SessionGainPrior {
public:
    struct Seed {
        double kx = 1.72;
        double ky = 1.72;
        bool has_x = false;
        bool has_y = false;
    };

    void reset() {
        key_w_ = key_h_ = key_short_ = key_dpi_ = 0;
        win_x_.clear();
        win_y_.clear();
    }

    Seed seed_for_cast(int w, int h, int short_side, int dpi, double default_gain) {
        ensure_key(w, h, short_side, dpi);
        // 实机物理对称性：仅纵轴受 3D 俯仰透视压缩 (ky≈0.60~0.95*default)，横轴 kx 正常落在 [1.05, 1.05*default]；
        // 同时收紧上限 (hi_x=1.05*default, hi_y=0.95*default) 防止小摇杆噪点将先验推高到 216% 导致下竿欠冲 50%。
        const double lo_x = std::max(1.05, default_gain * 0.62);
        const double lo_y = std::min(0.45, default_gain * 0.30);
        const double hi_x = default_gain * 1.05;
        const double hi_y = default_gain * 0.95;
        Seed out{default_gain, default_gain, false, false};
        if (!win_x_.empty()) {
            out.kx = std::clamp(median_of(win_x_), lo_x, hi_x);
            out.has_x = true;
        }
        if (!win_y_.empty()) {
            out.ky = std::clamp(median_of(win_y_), lo_y, hi_y);
            out.has_y = true;
        }
        return out;
    }

    void commit_hit(int w, int h, int short_side, int dpi, double default_gain,
                    double kx, bool obs_x, double ky, bool obs_y) {
        ensure_key(w, h, short_side, dpi);
        const double lo_x = std::max(1.05, default_gain * 0.62);
        const double lo_y = std::min(0.45, default_gain * 0.30);
        const double max_accept_x = default_gain * 1.15;
        const double max_accept_y = default_gain * 1.05;
        const double hi_x = default_gain * 1.05;
        const double hi_y = default_gain * 0.95;
        // 异常高增益毛刺（通常来自小摇杆分母或起手浮标抖动）直接拒收，避免钳位后灌入中位数窗口毒化后续首跳。
        if (obs_x && std::isfinite(kx) && kx >= lo_x && kx <= max_accept_x) {
            push_sample(win_x_, std::clamp(kx, lo_x, hi_x));
        }
        if (obs_y && std::isfinite(ky) && ky >= lo_y && ky <= max_accept_y) {
            push_sample(win_y_, std::clamp(ky, lo_y, hi_y));
        }
    }

private:
    static constexpr std::size_t kWindow = 5;
    int key_w_ = 0;
    int key_h_ = 0;
    int key_short_ = 0;
    int key_dpi_ = 0;
    std::deque<double> win_x_;
    std::deque<double> win_y_;

    void ensure_key(int w, int h, int short_side, int dpi) {
        if (w != key_w_ || h != key_h_ || short_side != key_short_ || dpi != key_dpi_) {
            key_w_ = w;
            key_h_ = h;
            key_short_ = short_side;
            key_dpi_ = dpi;
            win_x_.clear();
            win_y_.clear();
        }
    }

    static void push_sample(std::deque<double>& dq, double v) {
        if (dq.size() >= kWindow) dq.pop_front();
        dq.push_back(v);
    }

    static double median_of(const std::deque<double>& dq) {
        std::array<double, kWindow> tmp{};
        const std::size_t n = std::min(dq.size(), kWindow);
        for (std::size_t i = 0; i < n; ++i) tmp[i] = dq[i];
        std::sort(tmp.begin(), tmp.begin() + static_cast<std::ptrdiff_t>(n));
        if (n % 2 == 1) return tmp[n / 2];
        return 0.5 * (tmp[n / 2 - 1] + tmp[n / 2]);
    }
};

V037SessionGainPrior g_v037_session_gain;

using BobberDetectHookFn =
    std::function<BobberHit(const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*)>;
BobberDetectHookFn g_bobber_detect_test_hook;

// #712 Anti-Windup 安全工作半径：0.95 * R_max (120px@720) = 114px@720，严禁超拉撞墙触发零点回拉漂移。
constexpr double kReticleMaxStickRadius720 = kCastStickAntiWindupRadius720;

} // namespace

namespace detail {

void set_bobber_detect_test_hook(BobberDetectHookFn hook) {
    g_bobber_detect_test_hook = std::move(hook);
}

void reset_reticle_aim_calib_for_test(double kx, double ky, int n) {
    g_reticle_aim_calib.reset_for_test(kx, ky, n);
    g_v037_session_gain.reset();
}

std::tuple<double, double, int> get_reticle_aim_calib_for_test() {
    return {g_reticle_aim_calib.stable_kx(),
            g_reticle_aim_calib.stable_ky(),
            g_reticle_aim_calib.total_samples()};
}

int get_flick_overshoots_for_test() {
    return g_reticle_aim_calib.flick_overshoots();
}

// 宿主机单测直接验证控制律，不依赖触控后端或真实帧。
// 单步必须随距离连续变小：err/gain 在标定偏差时会算出一大歩，直接把已经亮起的圈
// 拖离鱼口；鱼还在游（v 常 60px/s），大跳之后必然后悔。越近越慢，给分类器复检时机。
double reticle_deadbeat_axis(double stick_720, double err_720, double gain) {
    const double safe_gain = (std::isfinite(gain) && gain >= 1.0) ? std::min(gain, 8.0) : 2.5;
    const double dist = std::abs(err_720);
    const double cap = dist <= 10.0 ? 2.0
                     : dist <= 22.0 ? 4.0
                     : dist <= 40.0 ? 7.0
                     : dist <= 70.0 ? 12.0
                     : dist <= 120.0 ? 18.0
                     : 24.0;
    const double step = std::clamp(err_720 / safe_gain, -cap, cap);
    return stick_720 + step;
}

// v037 专用 2D 欧氏矢量步长规划：按总向量模长等比例限幅，保持斜向轨迹绝对笔直；
// 已获得本竿真实增益后启用高速远段追击曲线（近距平滑制动、远距极速直达）。
std::pair<double, double> reticle_deadbeat_vector_v037(
    double stick_x, double stick_y, double ex_720, double ey_720, double kx, double ky,
    bool gain_calibrated) {
    const double safe_kx = (std::isfinite(kx) && kx >= 0.6) ? std::min(kx, 8.0) : 2.5;
    const double safe_ky = (std::isfinite(ky) && ky >= 0.6) ? std::min(ky, 8.0) : 2.5;
    const double dist = std::hypot(ex_720, ey_720);
    if (dist < 1e-6) {
        return {stick_x, stick_y};
    }
    double dsx = ex_720 / safe_kx;
    double dsy = ey_720 / safe_ky;
    const double step_len = std::hypot(dsx, dsy);
    double cap = 0.0;
    if (gain_calibrated) {
        const double base_cap = dist <= 10.0 ? 3.5
            : dist <= 22.0 ? 7.0
            : dist <= 45.0 ? 13.0
            : dist <= 85.0 ? 22.0
            : dist <= 140.0 ? 30.0
            : 38.0;
        const double screen_cap = dist <= 10.0 ? 7.0
            : dist <= 22.0 ? 14.0
            : dist <= 45.0 ? 28.0
            : dist <= 85.0 ? 48.0
            : dist <= 140.0 ? 68.0
            : 84.0;
        const double eff_k = (step_len > 1e-6) ? (dist / step_len) : 2.0;
        cap = std::clamp(std::max(base_cap, screen_cap / std::max(0.65, eff_k)), base_cap, 44.0);
    } else {
        cap = dist <= 10.0 ? 2.5
            : dist <= 22.0 ? 5.0
            : dist <= 45.0 ? 10.0
            : dist <= 85.0 ? 16.0
            : 24.0;
    }
    if (step_len > cap && step_len > 1e-9) {
        const double scale = cap / step_len;
        dsx *= scale;
        dsy *= scale;
    }
    return {stick_x + dsx, stick_y + dsy};
}

// 4.0 专用临界阻尼 2D 矢量控制器（杜绝纯 1.0 deadbeat 过冲与 2D 极限环画圈）：
// - <=4.5px 死区抗 YOLO 框微抖；
// - 分段阻尼（远段 0.85 快速直追 / 中段 0.76 平稳减速 / 近段 0.62 零过冲落心）；
// - 若检测到误差反向或大角度拐弯（extra_damp < 1.0），叠加额外收敛阻尼彻底掐死绕鱼画圈。
std::pair<double, double> reticle_damped_vector_v040(
    double stick_x, double stick_y, double ex_720, double ey_720, double kx, double ky,
    bool gain_calibrated, double extra_damp = 1.0) {
    const double safe_kx = (std::isfinite(kx) && kx >= 0.65) ? std::min(kx, 8.0) : 2.5;
    const double safe_ky = (std::isfinite(ky) && ky >= 0.65) ? std::min(ky, 8.0) : 2.5;
    const double dist = std::hypot(ex_720, ey_720);
    if (dist <= 4.5) {
        return {stick_x, stick_y};
    }
    const double base_damp = (dist > 90.0) ? 0.85 : (dist > 35.0 ? 0.76 : 0.62);
    const double damp = std::clamp(base_damp * std::clamp(extra_damp, 0.35, 1.0), 0.25, 0.90);
    double dsx = (ex_720 * damp) / safe_kx;
    double dsy = (ey_720 * damp) / safe_ky;
    const double step_len = std::hypot(dsx, dsy);
    const double cap = gain_calibrated
        ? (dist <= 12.0 ? 3.0
           : dist <= 26.0 ? 6.5
           : dist <= 50.0 ? 12.5
           : dist <= 95.0 ? 21.0
           : dist <= 150.0 ? 29.0
           : 36.0)
        : (dist <= 12.0 ? 2.5
           : dist <= 26.0 ? 5.0
           : dist <= 50.0 ? 9.5
           : dist <= 95.0 ? 15.0
           : 22.0);
    if (step_len > cap && step_len > 1e-9) {
        const double scale = cap / step_len;
        dsx *= scale;
        dsy *= scale;
    }
    return {stick_x + dsx, stick_y + dsy};
}

// 近距先稳杆让分类器复检；只有连续 miss 后才用 <=6px 小步，避免把 2px 的圈推回 10px 的极限环。
std::pair<double, double> reticle_near_miss_offset(double dist_720, int miss_streak, int micro_idx) {
    if (dist_720 <= 12.0 || dist_720 > 32.0 || miss_streak < 3) {
        return {0.0, 0.0};
    }
    constexpr std::array<std::pair<double, double>, 8> kNearMissSearch = {{
        {5.0, 0.0}, {-5.0, 0.0}, {0.0, 5.0}, {0.0, -5.0},
        {4.0, 4.0}, {4.0, -4.0}, {-4.0, 4.0}, {-4.0, -4.0},
    }};
    return kNearMissSearch[static_cast<std::size_t>(micro_idx) % kNearMissSearch.size()];
}

} // namespace detail

void FishTrajectoryTracker::reset(double now_s, double x, double y, double /*scale*/) {
    history_.clear();
    history_.push_back({now_s, x, y});
    has_obs_ = true;
    obs_count_ = 1;
    miss_streak_ = 0;
    last_t_ = now_s;
    last_x_ = x;
    last_y_ = y;
    vx_ = 0.0;
    vy_ = 0.0;
    ax_ = 0.0;
    ay_ = 0.0;
}

void FishTrajectoryTracker::seed_velocity(double vx, double vy, double scale) {
    if (!has_obs_ || !std::isfinite(vx) || !std::isfinite(vy)) {
        return;
    }
    const double s = std::max(0.25, scale);
    const double sp = std::hypot(vx, vy);
    if (sp < 4.0 * s) {
        return;
    }
    const double max_speed = 180.0 * s;
    if (sp > max_speed) {
        vx *= (max_speed / sp);
        vy *= (max_speed / sp);
    }
    vx_ = vx;
    vy_ = vy;
    obs_count_ = std::max(obs_count_, 2);
}

void FishTrajectoryTracker::blend_velocity(double vx, double vy, double alpha, double scale) {
    if (!has_obs_ || obs_count_ < 2 || !std::isfinite(vx) || !std::isfinite(vy)) {
        return;
    }
    const double a = std::clamp(alpha, 0.0, 1.0);
    if (a <= 1e-6) {
        return;
    }
    // 仅在卡尔曼游速与当前局部回归速度同向时融合，避免在鱼影刚刚折返的瞬态拉扯旧动量。
    if ((vx_ * vx + vy_ * vy) < 0.0) {
        return;
    }
    const double s = std::max(0.25, scale);
    double nvx = (1.0 - a) * vx_ + a * vx;
    double nvy = (1.0 - a) * vy_ + a * vy;
    const double max_speed = 180.0 * s;
    const double sp = std::hypot(nvx, nvy);
    if (sp > max_speed) {
        nvx *= (max_speed / sp);
        nvy *= (max_speed / sp);
    }
    vx_ = nvx;
    vy_ = nvy;
}

void FishTrajectoryTracker::note_miss() {
    ++miss_streak_;
    // 仅衰减加速度，不原地缩减 vx_/vy_，避免 last_x_ + vx_*dt 在白圈遮挡鱼影时把预测鱼位倒拉回旧坐标。
    ax_ *= 0.5;
    ay_ *= 0.5;
}

void FishTrajectoryTracker::observe(double now_s, double x, double y, double scale) {
    const double s = std::max(0.25, scale);
    if (!has_obs_ || (now_s - last_t_) > 1.25 || now_s < last_t_) {
        reset(now_s, x, y, s);
        return;
    }
    const double dt = now_s - last_t_;
    if (dt <= 1e-4) {
        last_x_ = x;
        last_y_ = y;
        if (!history_.empty()) {
            history_.back().x = x;
            history_.back().y = y;
        }
        return;
    }
    if (dt < 0.025) {
        // 极短帧间隔不覆写 last_x_/last_y_，避免下一帧 (x - last_x_) / dt 因起点前移而被截半低估。
        return;
    }

    const double inst_vx = (x - last_x_) / dt;
    const double inst_vy = (y - last_y_) / dt;
    const double prev_speed = std::hypot(vx_, vy_);
    const double inst_speed = std::hypot(inst_vx, inst_vy);
    const double max_speed = 180.0 * s;
    const double max_accel = 220.0 * s;

    // 检测到明显折返（速度夹角 > 90°）：立即清空陈旧轨迹动量，防止沿旧方向继续过冲。
    const bool reversed =
        (prev_speed >= 20.0 * s) && (inst_speed >= 20.0 * s) && ((vx_ * inst_vx + vy_ * inst_vy) < 0.0);
    if (reversed) {
        history_.clear();
        history_.push_back({last_t_, last_x_, last_y_});
        history_.push_back({now_s, x, y});
        double nvx = inst_vx;
        double nvy = inst_vy;
        const double sp = std::hypot(nvx, nvy);
        if (sp > max_speed) {
            nvx *= (max_speed / sp);
            nvy *= (max_speed / sp);
        }
        vx_ = nvx;
        vy_ = nvy;
        ax_ = 0.0;
        ay_ = 0.0;
        last_t_ = now_s;
        last_x_ = x;
        last_y_ = y;
        obs_count_ = 2;
        miss_streak_ = 0;
        return;
    }

    history_.push_back({now_s, x, y});
    // 0.75s 窗口覆盖约 5 帧 150ms 采样；1.4s 的旧窗口会把掉头前的速度带进当前截击点。
    while (history_.size() > 6 || (!history_.empty() && (now_s - history_.front().t_s) > 0.75)) {
        history_.erase(history_.begin());
    }

    // 时间指数加权最小二乘速度估计（tau=0.20s），缩短滞后以跟上鱼影变速/转弯。
    double reg_vx = inst_vx;
    double reg_vy = inst_vy;
    if (history_.size() >= 2) {
        double sw = 0.0, st = 0.0, sx = 0.0, sy = 0.0;
        for (const auto& pt : history_) {
            const double age = std::max(0.0, now_s - pt.t_s);
            const double w = std::exp(-age / 0.20);
            sw += w;
            st += w * pt.t_s;
            sx += w * pt.x;
            sy += w * pt.y;
        }
        if (sw > 1e-6) {
            const double mt = st / sw;
            const double mx = sx / sw;
            const double my = sy / sw;
            double denom = 0.0, num_x = 0.0, num_y = 0.0;
            for (const auto& pt : history_) {
                const double age = std::max(0.0, now_s - pt.t_s);
                const double w = std::exp(-age / 0.20);
                const double dt_m = pt.t_s - mt;
                denom += w * dt_m * dt_m;
                num_x += w * dt_m * (pt.x - mx);
                num_y += w * dt_m * (pt.y - my);
            }
            if (denom > 1e-5) {
                reg_vx = num_x / denom;
                reg_vy = num_y / denom;
            }
        }
    }

    double new_vx = (obs_count_ >= 2) ? (0.65 * reg_vx + 0.35 * inst_vx) : inst_vx;
    double new_vy = (obs_count_ >= 2) ? (0.65 * reg_vy + 0.35 * inst_vy) : inst_vy;
    const double new_sp = std::hypot(new_vx, new_vy);
    if (new_sp > max_speed) {
        new_vx *= (max_speed / new_sp);
        new_vy *= (max_speed / new_sp);
    }

    if (obs_count_ >= 2) {
        const double raw_ax = (new_vx - vx_) / dt;
        const double raw_ay = (new_vy - vy_) / dt;
        ax_ = 0.65 * ax_ + 0.35 * raw_ax;
        ay_ = 0.65 * ay_ + 0.35 * raw_ay;
        if (new_sp < 12.0 * s) {
            ax_ *= 0.35;
            ay_ *= 0.35;
        }
        const double amag = std::hypot(ax_, ay_);
        if (amag > max_accel) {
            ax_ *= (max_accel / amag);
            ay_ *= (max_accel / amag);
        }
    } else {
        ax_ = 0.0;
        ay_ = 0.0;
    }

    vx_ = new_vx;
    vy_ = new_vy;
    last_t_ = now_s;
    last_x_ = x;
    last_y_ = y;
    ++obs_count_;
    miss_streak_ = 0;
}

std::pair<double, double> FishTrajectoryTracker::predict_position(double now_s, double scale) const {
    if (!has_obs_) {
        return {last_x_, last_y_};
    }
    const double s = std::max(0.25, scale);
    const double dt = std::clamp(now_s - last_t_, 0.0, 0.65);
    if (dt <= 1e-4) {
        return {last_x_, last_y_};
    }
    // 单调非减等效外推时长：0.22s 内线性外推，超过后平滑渐近饱和，绝不因指数衰减令预测位置倒退回旧点。
    const double eff_dt = (dt <= 0.22) ? dt : (0.22 + (1.0 - std::exp(-(dt - 0.22) * 3.0)) / 3.0);
    // 以鱼身中心为基准做纯线性外推，取消二次加速度项避免弧线游动或噪声导致落点冲过鱼头。
    double dx = vx_ * eff_dt;
    double dy = vy_ * eff_dt;
    const double lim = 65.0 * s;
    const double dmag = std::hypot(dx, dy);
    if (dmag > lim) {
        dx *= (lim / dmag);
        dy *= (lim / dmag);
    }
    return {last_x_ + dx, last_y_ + dy};
}

std::pair<double, double> FishTrajectoryTracker::predict_intercept(double now_s,
                                                                   Point bobber_xy,
                                                                   double scale,
                                                                   double reticle_speed_720) const {
    const double s = std::max(0.25, scale);
    const auto [fx, fy] = predict_position(now_s, s);
    if (!has_obs_ || obs_count_ < 2) {
        return {fx, fy};
    }
    const double d0_720 = std::hypot(fx - static_cast<double>(bobber_xy.x),
                                     fy - static_cast<double>(bobber_xy.y)) / s;
    // 近距前视会直接变成过冲：圈已在鱼身内时落点就是当前鱼心。
    if (d0_720 <= 24.0) {
        return {fx, fy};
    }

    const double v_ret = std::max(120.0, reticle_speed_720);
    // 严格以鱼身中心为锚点：仅做短时延迟补偿（0.06..0.22s，上限 28px 留在鱼身包络内），不再按鱼头大幅超前预判。
    const double max_lead = 28.0 * s;

    const double miss_lead_scale =
        (miss_streak_ >= 3) ? std::pow(0.75, static_cast<double>(std::min(miss_streak_ - 2, 8))) : 1.0;

    auto eval_lead = [&](double t_lead) -> std::pair<double, double> {
        double lx = vx_ * t_lead * miss_lead_scale;
        double ly = vy_ * t_lead * miss_lead_scale;
        const double lm = std::hypot(lx, ly);
        if (lm > max_lead) {
            lx *= (max_lead / lm);
            ly *= (max_lead / lm);
        }
        return {fx + lx, fy + ly};
    };

    const double t0 = std::clamp(0.06 + 0.35 * (d0_720 / v_ret), 0.06, 0.22);
    const auto [px1, py1] = eval_lead(t0);
    const double d1_720 = std::hypot(px1 - static_cast<double>(bobber_xy.x),
                                     py1 - static_cast<double>(bobber_xy.y)) / s;
    const double t1 = std::clamp(0.06 + 0.35 * (d1_720 / v_ret), 0.06, 0.22);
    return eval_lead(t1);
}

LocalFishDetectFn make_coastal_local_fish_detect_fn(const CoordMapper& mapper,
                                                    const OceanSegmentResult& cached_ocean,
                                                    const FishDetectorOnnx* fish_onnx,
                                                    std::string_view target_quality,
                                                    const ImageView& pier_mask_small,
                                                    double water_tol_px_720,
                                                    const ImageView& exclusion_mask_small) {
    if (fish_onnx == nullptr || !fish_onnx->ready() || cached_ocean.mask_small.empty()) {
        return {};
    }
    const CoordMapper mapper_copy = mapper;
    const OceanSegmentResult ocean_copy = cached_ocean;
    const Image pier_copy = pier_mask_small.empty() ? Image{} : Image::from_view(pier_mask_small);
    const Image excl_copy = exclusion_mask_small.empty() ? Image{} : Image::from_view(exclusion_mask_small);
    const std::string quality_copy(target_quality);
    return [mapper_copy, ocean_copy, fish_onnx, quality_copy, pier_copy, excl_copy, water_tol_px_720](
               const ImageView& rf, const Rect& crop_roi) -> std::vector<FishShadow> {
        LocalFishCropFilterOptions fopts{};
        if (!excl_copy.empty()) {
            fopts.non_fish_exclusion_mask = excl_copy.view();
        }
        return detect_fish_shadows_in_local_crop(
            rf, mapper_copy, crop_roi, ocean_copy, *fish_onnx,
            pier_copy.empty() ? ImageView{} : pier_copy.view(),
            std::nullopt, quality_copy, water_tol_px_720, &fopts);
    };
}

LocalFishDetectFn make_water_mask_local_fish_detect_fn(const CoordMapper& mapper,
                                                       const ImageView& water_mask_small,
                                                       const FishDetectorOnnx* fish_onnx,
                                                       std::string_view target_quality,
                                                       const ImageView& pier_mask_small,
                                                       double water_tol_px_720,
                                                       const LocalFishCropFilterOptions& filter_opts) {
    if (fish_onnx == nullptr || !fish_onnx->ready() || water_mask_small.empty()) {
        return {};
    }
    const CoordMapper mapper_copy = mapper;
    OceanSegmentResult wrapped{};
    wrapped.mask_small = Image::from_view(water_mask_small);
    Image pier_copy = pier_mask_small.empty() ? Image{} : Image::from_view(pier_mask_small);
    Image route_excl_copy =
        filter_opts.route_exclusion_mask.empty() ? Image{} : Image::from_view(filter_opts.route_exclusion_mask);
    LocalFishCropFilterOptions opts_copy = filter_opts;
    opts_copy.bypass_ocean_cyan_fallback = true;
    opts_copy.route_exclusion_mask = {};
    std::string quality_copy(target_quality);
    return [mapper_copy, wrapped = std::move(wrapped), fish_onnx, quality_copy = std::move(quality_copy),
            pier_copy = std::move(pier_copy), route_excl_copy = std::move(route_excl_copy),
            opts_copy, water_tol_px_720](const ImageView& rf, const Rect& crop_roi) -> std::vector<FishShadow> {
        LocalFishCropFilterOptions call_opts = opts_copy;
        if (!route_excl_copy.empty()) {
            call_opts.route_exclusion_mask = route_excl_copy.view();
        }
        return detect_fish_shadows_in_local_crop(
            rf, mapper_copy, crop_roi, wrapped, *fish_onnx,
            pier_copy.empty() ? ImageView{} : pier_copy.view(),
            std::nullopt, quality_copy, water_tol_px_720, &call_opts);
    };
}

bool has_effective_bobber_detector(const TaskContext& ctx) noexcept {
    if (static_cast<bool>(g_bobber_detect_test_hook)) {
        return true;
    }
    return ctx.vision != nullptr && ctx.vision->bobber.has_templates();
}

AimLocalCropMatchResult detect_aim_fish_coarse_to_fine(
    const ImageView& frame_bgr,
    Point pred_xy,
    Point bobber_xy,
    BobberState bobber_state,
    double frame_s,
    double match_radius_px,
    bool allow_local_crop,
    const LocalFishDetectFn& local_detect_fn,
    const std::function<std::vector<FishShadow>(const ImageView&)>& full_detect_fn,
    double window_px_720,
    double edge_margin_px_720) {
    AimLocalCropMatchResult res{};
    const double s = std::max(0.25, frame_s);

    auto pick_nearest = [&](const std::vector<FishShadow>& list) -> std::optional<FishShadow> {
        const FishShadow* best_f = nullptr;
        double best_d = match_radius_px + 1.0;
        for (const auto& f : list) {
            const double d_pred = std::hypot(static_cast<double>(f.cx - pred_xy.x),
                                             static_cast<double>(f.cy - pred_xy.y));
            const double d_bob = std::hypot(static_cast<double>(f.cx - bobber_xy.x),
                                            static_cast<double>(f.cy - bobber_xy.y));
            // 仅当候选明显偏离轨迹且紧贴未命中浮标自身时才剔除，防止在刚追上鱼头时把真鱼误滤掉。
            if (d_bob <= 18.0 * s && d_pred > 35.0 * s && bobber_state == BobberState::Miss) {
                continue;
            }
            if (d_pred <= match_radius_px && d_pred < best_d) {
                best_d = d_pred;
                best_f = &f;
            }
        }
        if (best_f != nullptr) {
            return *best_f;
        }
        return std::nullopt;
    };

    if (allow_local_crop && local_detect_fn && !frame_bgr.empty()) {
        const Rect crop = compute_aim_local_crop_rect(
            pred_xy, frame_bgr.width(), frame_bgr.height(), s, window_px_720);
        if (!crop.empty()) {
            res.crop_roi = crop;
            res.used_local_crop = true;
            const auto local_fishes = local_detect_fn(frame_bgr, crop);
            const auto local_hit = pick_nearest(local_fishes);
            if (local_hit.has_value()) {
                const bool near_edge = is_point_near_local_crop_edge(
                    Point{local_hit->cx, local_hit->cy}, crop,
                    frame_bgr.width(), frame_bgr.height(), s, edge_margin_px_720);
                if (!near_edge) {
                    res.matched = local_hit;
                    return res;
                }
                // 鱼影逼近局部裁窗内缘（触边）：无感回退全海面 ROI 复检防止游出窗外丢锁。
                res.fallback_due_to_edge = true;
                if (full_detect_fn) {
                    res.fell_back_to_full = true;
                    const auto full_hit = pick_nearest(full_detect_fn(frame_bgr));
                    res.matched = full_hit.has_value() ? full_hit : local_hit;
                    return res;
                }
                res.matched = local_hit;
                return res;
            }
            // 局部裁窗失锁：即刻无感回退全海面 ROI 复检。
            if (full_detect_fn) {
                res.fell_back_to_full = true;
                res.matched = pick_nearest(full_detect_fn(frame_bgr));
            }
            return res;
        }
    }

    if (full_detect_fn) {
        res.matched = pick_nearest(full_detect_fn(frame_bgr));
    }
    return res;
}

CastBodyPreAlignOutcome ensure_body_facing_fish_before_cast(
    TaskContext& ctx,
    VirtualJoystick& stick,
    Point fish_xy,
    double body_heading_screen_deg,
    bool mid_oblique_pitch,
    bool adjust_too_close_sector,
    bool force_align) {
    CastBodyPreAlignOutcome out{};
    out.new_body_heading_screen_deg = body_heading_screen_deg;
    if (!ctx.mapper || !ctx.clock || ctx.should_stop()) {
        return out;
    }
    const double s = std::max(0.25, ctx.mapper->scale());
    const Rect safe = ctx.mapper->safe_rect();
    const double player_x = static_cast<double>(safe.x) + static_cast<double>(safe.w) * 0.5;
    const double player_y = static_cast<double>(safe.y) + 420.0 * s;
    const double dx_720 = (static_cast<double>(fish_xy.x) - player_x) / s;
    const double dy_720 = (static_cast<double>(fish_xy.y) - player_y) / s;

    const ReticleSectorAssessment assess =
        assess_cast_sector_and_facing(dx_720, dy_720, body_heading_screen_deg, mid_oblique_pitch);
    out.fish_screen_deg = assess.fish_screen_deg;
    out.heading_diff_deg = assess.heading_diff_deg;
    const bool need_step_back =
        adjust_too_close_sector && (assess.dist_720 > 12.0) && (assess.dist_720 < (kReticleMinDist720 - 28.0));
    if (!assess.needs_body_pre_align && !need_step_back && !force_align) {
        return out;
    }

    if (stick.is_camera_held()) {
        stick.release_camera(TouchReleaseReason::Interact);
    }
    if (need_step_back) {
        const double back_angle = assess.pre_align_stick_angle_rad + VirtualJoystick::kPi;
        if (stick.step_move(back_angle, 0.85, 0.11, /*release_after=*/true)) {
            out.stepped_back_from_near_deadzone = true;
            if (!ctx.should_stop()) {
                // 后退步松手后预留短暂止步缓冲，避免 180° 反向回推与后退惯性粘连导致转不过身。
                ctx.clock->sleep_s(0.06);
            }
        }
    }
    if (ctx.should_stop()) {
        return out;
    }
    // 180° 后退回身需要更长的回推时长 (0.18s) 与转身稳定等待 (0.18s)，避免角色未转正就按下抛竿扔向岸边；
    // 红球早停触发 force_align 或常规大偏角预对准同样预留 0.16s 消化角色物理转身延迟。
    const double push_s = need_step_back
                              ? 0.18
                              : (force_align && !assess.needs_body_pre_align)
                                    ? kCastPreAlignMaxPushS
                                    : std::clamp(assess.pre_align_push_s, kCastPreAlignMinPushS, kCastPreAlignMaxPushS);
    const double settle_s = need_step_back ? 0.18 : 0.16;
    if (stick.step_move(assess.pre_align_stick_angle_rad, 0.85, push_s, /*release_after=*/true)) {
        out.aligned_pushed = true;
        out.push_duration_s = push_s;
        out.new_body_heading_screen_deg = assess.fish_screen_deg;
        if (!ctx.should_stop()) {
            ctx.clock->sleep_s(settle_s);
        }
        if (need_step_back) {
            detail::emit_info(ctx, "鱼影落入近距盲区（d=" +
                                       std::to_string(static_cast<int>(std::lround(assess.dist_720))) +
                                       "px < 145px），略退一步并回身面向鱼影");
        } else if (force_align && !assess.needs_body_pre_align) {
            detail::emit_info(ctx, "红球早停触发强制身体重对准，短推左摇杆 " +
                                       std::to_string(static_cast<int>(std::lround(push_s * 1000.0))) +
                                       "ms 转向面对鱼影");
        } else {
            detail::emit_info(ctx, "按下抛竿前身体偏角 " +
                                       std::to_string(static_cast<int>(std::lround(assess.heading_diff_deg))) +
                                       "° 超出 ±45° 门禁，短推左摇杆 " +
                                       std::to_string(static_cast<int>(std::lround(push_s * 1000.0))) +
                                       "ms 转向面对鱼影");
        }
    }
    return out;
}

AimCastOutcome aim_and_cast_reticle_guarded(
    TaskContext& ctx,
    Point target_xy,
    double fallback_hold_s,
    double timeout_s,
    bool strict_hit,
    bool cancel_down,
    OceanSide coast_side,
    bool guard_competitor,
    const ImageView& canal_mask_small,
    const std::function<std::vector<FishShadow>(const ImageView&)>& live_fish_detect_fn,
    std::optional<std::pair<double, double>> initial_fish_velocity,
    CastStrategy cast_strategy,
    const LocalFishDetectFn& local_fish_detect_fn,
    const std::function<bool(const ImageView&, Point)>& authorize_release,
    bool use_onnx) {
    AimCastOutcome res{};
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper) return res;

    (void)cancel_down;
    (void)coast_side;

    const CastStrategyProfile prof = resolve_cast_strategy_profile(cast_strategy);
    const bool use_pier_aim_tuning =
        prof.fast_damped_first_jump && (cast_strategy != CastStrategy::V040Adaptive);
    const PierBypassTuningConfig aim_tuning =
        use_pier_aim_tuning ? resolve_effective_pier_tuning(PierBypassTuningConfig{}) : PierBypassTuningConfig{};
    const double eff_v037_first_jump_frac = use_pier_aim_tuning
        ? std::clamp(aim_tuning.v037_first_jump_frac, 0.50, 0.96)
        : prof.fast_first_jump_frac;
    const double eff_v037_min_solid_conf = use_pier_aim_tuning
        ? std::clamp(aim_tuning.v037_min_solid_conf, 0.40, 0.85)
        : prof.min_solid_conf;
    const double eff_v037_occluded_max_dist_720 = use_pier_aim_tuning
        ? std::clamp(aim_tuning.v037_occluded_max_dist_720, 18.0, 140.0)
        : prof.occluded_max_dist_720;
    const bool eff_v037_require_real_fish = use_pier_aim_tuning
        ? aim_tuning.v037_require_real_fish_obs
        : prof.require_real_fish_obs_for_occluded;
    const double eff_v037_release_max_drift_720 = use_pier_aim_tuning
        ? std::clamp(aim_tuning.v037_release_max_drift_720, 4.0, 36.0)
        : prof.release_max_drift_720;
    const double eff_v037_nudge_settle_s = use_pier_aim_tuning
        ? std::clamp(aim_tuning.v037_nudge_settle_s, 0.04, 0.30)
        : prof.nudge_settle_s;
    const double eff_v037_release_max_dist_720 = use_pier_aim_tuning
        ? std::clamp(aim_tuning.v037_release_max_dist_720, 12.0, 60.0)
        : prof.release_max_dist_720;
    const double eff_v037_micro_sweep_step_720 = use_pier_aim_tuning
        ? std::clamp(aim_tuning.v037_micro_sweep_step_720, 6.0, 30.0)
        : prof.micro_sweep_step_720;
    const double eff_loop_sleep_s = prof.loop_sleep_s;
    const Point cast_pt = ctx.mapper->cast_stick_center();
    const double s = std::max(0.25, ctx.mapper->scale());
    const int frame_w = std::max(1, ctx.mapper->frame_width());
    const int frame_h = std::max(1, ctx.mapper->frame_height());
    const int phys_short_side = resolve_display_short_side(frame_h);
    const int eff_dpi = resolve_display_dpi(phys_short_side);
    const double default_gain = reticle_radial_gain_720(phys_short_side, eff_dpi);
    const CastCalibrationKey calib_key =
        CastCalibrationKey::make(cast_strategy, frame_w, frame_h, phys_short_side, eff_dpi);
    const CastCalibrationStore calib_store(CastCalibrationStore::resolve_cache_path(ctx));
    const CastCalibrationStore* calib_store_ptr = calib_store.has_path() ? &calib_store : nullptr;
    const bool use_online_calib = !prof.use_fixed_nominal_gain;
    if (use_online_calib) {
        g_reticle_aim_calib.begin_cast(calib_key, default_gain, default_gain, calib_store_ptr);
    }
    // v037 单竿局部有效增益 + 会话级滚动中位数先验（纯内存不落盘）：首竿用标称增益，后续竿直接继承本机实测各向异性增益。
    const V037SessionGainPrior::Seed v037_seed =
        (!use_online_calib && prof.fast_damped_first_jump)
            ? g_v037_session_gain.seed_for_cast(frame_w, frame_h, phys_short_side, eff_dpi, default_gain)
            : V037SessionGainPrior::Seed{default_gain, default_gain, false, false};
    double cast_kx = v037_seed.kx;
    double cast_ky = v037_seed.ky;
    const bool v037_has_session_prior = v037_seed.has_x || v037_seed.has_y;
    std::optional<Point> v037_origin_bobber;
    bool v037_ever_clipped = false;
    bool cast_gain_calibrated = false;
    bool cast_kx_axis_obs = false;
    bool cast_ky_axis_obs = false;
    auto active_kx = [&]() noexcept -> double {
        return use_online_calib ? g_reticle_aim_calib.live_kx() : cast_kx;
    };
    auto active_ky = [&]() noexcept -> double {
        return use_online_calib ? g_reticle_aim_calib.live_ky() : cast_ky;
    };
    bool trial_finalized = false;
    auto finalize_trial = [&](bool hit_cast_success, std::string_view reason) {
        if (trial_finalized) return;
        trial_finalized = true;
        if (use_online_calib) {
            (void)g_reticle_aim_calib.commit_cast(hit_cast_success, ctx.should_stop(), reason, calib_store_ptr);
        }
    };
    struct AimPhaseTelemetry {
        double aim_started_s = 0.0;
        double cap_ms = 0.0;
        int cap_calls = 0;
        double bobber_ms = 0.0;
        int bobber_calls = 0;
        double fish_ms = 0.0;
        int fish_calls = 0;
        double first_hit_ms = -1.0;
        double verify2_ms = 0.0;
        int verify2_passes = 0;
        int verify2_nudges = 0;
        int verify2_relocates = 0;
        double cancel_ms = 0.0;
        int loop_frames = 0;
    } telem{};
    telem.aim_started_s = ctx.clock->now_s();
    [[maybe_unused]] auto aim_status_str = [](AimCastStatus st) noexcept -> const char* {
        switch (st) {
        case AimCastStatus::HitCast: return "hit_cast";
        case AimCastStatus::Released: return "released";
        case AimCastStatus::Cancelled: return "cancelled";
        case AimCastStatus::Clamped: return "clamped";
        case AimCastStatus::CastRejected: return "rejected";
        case AimCastStatus::CompetitorAborted: return "competitor";
        case AimCastStatus::StaminaExhausted: return "stamina";
        case AimCastStatus::CaptureFailed: return "capture_failed";
        case AimCastStatus::Stopped: return "stopped";
        }
        return "unknown";
    };
    struct TrialRollbackGuard {
        std::function<void()> on_exit;
        ~TrialRollbackGuard() noexcept {
            if (on_exit) {
                try { on_exit(); } catch (...) {}
            }
        }
    } trial_guard{[&]() {
        finalize_trial(false, "uncommitted");
        const double total_ms = std::max(0.0, (ctx.clock->now_s() - telem.aim_started_s) * 1000.0);
        if (auto* f = active_fishing_funnel()) {
            f->record_stage_ms(FunnelStage::Aim, total_ms);
            if (telem.first_hit_ms >= 0.0) {
                f->record_stage_ms(FunnelStage::AimFirstLocate, telem.first_hit_ms);
            }
            if (telem.verify2_passes > 0) {
                f->record_stage_ms(FunnelStage::AimSecondVerify, telem.verify2_ms);
            }
        }
        PETIT_DBG_LOG(
            ctx,
            "[TELEM][AIM] algo=" + std::string(active_fishing_algo()) +
                " strat=" + std::string(cast_strategy_to_string(cast_strategy)) +
                " status=" + std::string(aim_status_str(res.status)) +
                " total_ms=" + std::to_string(static_cast<int>(std::lround(total_ms))) +
                " locate1_ms=" + std::to_string(telem.first_hit_ms >= 0.0 ? static_cast<int>(std::lround(telem.first_hit_ms)) : -1) +
                " verify2_ms=" + std::to_string(static_cast<int>(std::lround(telem.verify2_ms))) +
                " cap_ms=" + std::to_string(static_cast<int>(std::lround(telem.cap_ms))) +
                " cap_n=" + std::to_string(telem.cap_calls) +
                " model_ms=" + std::to_string(static_cast<int>(std::lround(telem.bobber_ms + telem.fish_ms))) +
                " bobber_ms=" + std::to_string(static_cast<int>(std::lround(telem.bobber_ms))) +
                " bobber_n=" + std::to_string(telem.bobber_calls) +
                " fish_ms=" + std::to_string(static_cast<int>(std::lround(telem.fish_ms))) +
                " fish_n=" + std::to_string(telem.fish_calls) +
                " v_pass=" + std::to_string(telem.verify2_passes) +
                " v_nudge=" + std::to_string(telem.verify2_nudges) +
                " v_reloc=" + std::to_string(telem.verify2_relocates) +
                " cancel_ms=" + std::to_string(static_cast<int>(std::lround(telem.cancel_ms))) +
                " frames=" + std::to_string(telem.loop_frames) +
                " kx=" + std::to_string(static_cast<int>(std::lround(active_kx() * 100.0))) +
                "% ky=" + std::to_string(static_cast<int>(std::lround(active_ky() * 100.0))) + "%");
    }};
    const Rect safe = ctx.mapper->safe_rect();
    const int safe_x0 = std::clamp(safe.x, 0, frame_w - 1);
    const int safe_y0 = std::clamp(safe.y, 0, frame_h - 1);
    const int safe_x1 = std::clamp(safe.right() - 1, safe_x0, frame_w - 1);
    const int safe_y1 = std::clamp(safe.bottom() - 1, safe_y0, frame_h - 1);
    const ReticleClassifierAI* reticle_ai =
        (use_onnx && ctx.coastal_ai != nullptr && ctx.coastal_ai->reticle.ready())
            ? &ctx.coastal_ai->reticle
            : nullptr;
    auto detect_bobber_now = [&](const ImageView& fv, std::optional<Point> pred) -> BobberHit {
        const double t0 = ctx.clock->now_s();
        BobberHit out = g_bobber_detect_test_hook
                            ? g_bobber_detect_test_hook(fv, *ctx.mapper, pred, reticle_ai)
                            : ctx.vision->bobber.detect(fv, *ctx.mapper, pred, reticle_ai, use_onnx);
        const double dt_ms = std::max(0.0, (ctx.clock->now_s() - t0) * 1000.0);
        telem.bobber_ms += dt_ms;
        ++telem.bobber_calls;
        if (auto* f = active_fishing_funnel(); f && dt_ms > 0.0) {
            f->record_stage_ms(FunnelStage::Recognition, dt_ms);
        }
        return out;
    };

    auto check_aim_toasts = [&](const ImageView& fv, bool allow_ocr, bool* out_cast_rejected) -> bool {
        if (out_cast_rejected) *out_cast_rejected = false;
        if (ctx.food != nullptr) {
            const FoodStatus fst = ctx.food->inspect(fv, *ctx.mapper);
            if (fst.hunger_zero || fst.low_stamina_toast) {
                return true;
            }
        }
        if (allow_ocr && ctx.ocr != nullptr) {
            std::vector<std::string> texts;
            for (const auto& h : detail::ocr_roi(ctx, fv, ctx.mapper->roi("center_toast"))) {
                texts.push_back(h.text);
            }
            if (is_no_stamina_texts(texts)) {
                return true;
            }
            if (is_reject_cast_texts(texts)) {
                if (out_cast_rejected) *out_cast_rejected = true;
                // 体力不足/禁止抛竿提示：抛竿失败的典型负样本
                detail::emit_shot(ctx, "cast", "rejected", "cast_rejected");
            }
        }
        return false;
    };

    // 无浮标检测器时：strict_hit 严格拒绝空抛，非严格模式退回稳定蓄力直抛并严格校验 down/up 回执。
    if (!has_effective_bobber_detector(ctx)) {
        if (authorize_release || strict_hit) {
            res.cancelled = true;
            res.cast_released = false;
            res.status = AimCastStatus::Cancelled;
            return res;
        }
        if (ctx.should_stop()) {
            res.cancelled = true;
            res.cast_released = false;
            res.status = AimCastStatus::Stopped;
            return res;
        }
        if (!ctx.touch->down(0, cast_pt.x, cast_pt.y)) {
            res.cancelled = true;
            res.cast_released = false;
            res.status = ctx.should_stop() ? AimCastStatus::Stopped : AimCastStatus::Cancelled;
            return res;
        }
        ctx.clock->sleep_s(std::clamp(fallback_hold_s, 0.12, 1.2));
        if (!ctx.touch->up(0)) {
            ctx.touch->release_all();
            res.cancelled = true;
            res.cast_released = false;
            res.status = ctx.should_stop() ? AimCastStatus::Stopped : AimCastStatus::Cancelled;
            return res;
        }
        res.cast_released = true;
        res.status = AimCastStatus::Released;
        return res;
    }

    // #712 手机端长按抛竿单指摇杆真实中心 (1132,526)@720P（用户校准优先），静止等待 >=260ms 越过 Unity 250ms 长按门槛；
    // 在 Anti-Windup 安全半径 <= 0.95*R_max (114*s) 内 move(0, ax, ay) 增量闭环微调，绝不超拉撞墙；
    // 取消抛竿改由 cancel_cast() 沿干岸反方向两段加深拉回，避免垂直转向水面空抛。
    constexpr double kMaxStickRadius720 = kReticleMaxStickRadius720;

    if (authorize_release && ctx.should_stop()) {
        res.cancelled = true;
        res.cast_released = false;
        res.status = AimCastStatus::Stopped;
        return res;
    }
    const double down_ts = ctx.clock->now_s();
    if (!ctx.touch->down(0, cast_pt.x, cast_pt.y)) {
        res.cancelled = true;
        res.cast_released = false;
        res.status = ctx.should_stop() ? AimCastStatus::Stopped : AimCastStatus::Cancelled;
        return res;
    }
    const double hold_before_drag_s =
        std::max(kCastHoldBeforeDragS, std::clamp(fallback_hold_s, kCastHoldBeforeDragS, 0.35));
    ctx.clock->sleep_s(hold_before_drag_s);

    const double started = ctx.clock->now_s();
    double last_stamina_ocr_t = started - 1.0;
    bool reticle_ever_seen = false;
    int recheck_center_nudge_count = 0;
    double stick_x = 0.0; // 相对 cast_pt 的 720p 归一化偏移
    double stick_y = 0.0;
    int cur_ax = std::clamp(cast_pt.x, safe_x0, safe_x1);
    int cur_ay = std::clamp(cast_pt.y, safe_y0, safe_y1);
    std::optional<Point> prev_bobber;
    double prev_bobber_scale = 1.0;
    double last_sent_dx = 0.0;
    double last_sent_dy = 0.0;
    struct InFlightStickMove {
        double dx = 0.0;
        double dy = 0.0;
        double ts = 0.0;
    };
    constexpr double kInFlightMoveExpireS = 0.35;
    constexpr std::size_t kMaxInFlightMoves = 4;
    std::deque<InFlightStickMove> in_flight_moves;
    auto push_in_flight = [&](double dx, double dy, double ts) {
        if (std::hypot(dx, dy) < 1.0) return;
        if (in_flight_moves.size() >= kMaxInFlightMoves) {
            in_flight_moves.pop_front();
        }
        in_flight_moves.push_back(InFlightStickMove{dx, dy, ts});
    };
    auto clear_in_flight = [&]() {
        in_flight_moves.clear();
    };
    int motion_clamp_streak = 0;
    int edge_clamp_streak = 0;
    int reachability_clamp_streak = 0;
    double persistent_clamp_since_s = -1.0;
    double persistent_clamp_best_dist_720 = 1e9;
    int aim_loop_frames = 0;
    double last_bobber_step_720 = 0.0;
    int dist_stall_streak = 0;
    double best_stall_dist_720 = 1e9;
    // 按策略控制实线偏心收心次数与上游复核/甩枪状态（PR #229/#246/#429/#536/#603）。
    const bool has_live_fish_fn = static_cast<bool>(live_fish_detect_fn) || static_cast<bool>(local_fish_detect_fn);
    int solid_center_nudges = 0;
    bool direct_pending = prof.direct_first_move && has_live_fish_fn;
    if (direct_pending && !g_reticle_aim_calib.consume_allow_flick()) {
        direct_pending = false;
        detail::emit_info(ctx, "连续两次首段过冲，本次降级改用分段瞄准");
    }
    bool v034_first_miss_jump_done = false;
    bool fast_jump_done = false;
    int v037_jump_resets = 0;
    int v037_verify_cooldown_frames = 0;
    int v037_occluded_reject_streak = 0;
    int v037_far_release_rejects = 0;
    bool direct_settling = false;
    bool last_step_was_direct = false;
    bool last_step_boundary_clipped = false;
    int direct_settle_samples = 0;
    std::optional<Point> direct_settle_prev_pt;
    std::optional<double> direct_settle_prev_gap_720;
    std::optional<Point> direct_start_bobber;
    std::optional<Point> direct_target_pt;
    int hit_confirm_streak = 0;
    int miss_center_streak = 0;
    int static_rock_miss_streak = 0;
    int ai_dashed_center_streak = 0;
    int v040_dashed_target_streak = 0;
    int v040_dashed_near_total = 0;
    bool v040_has_prev_angle = false;
    double v040_prev_angle_rad = 0.0;
    double v040_orbit_angle_rad = 0.0;
    int v040_dir_flips = 0;
    bool v040_orbit_hold_used = false;
    bool dashed_cancel_abort = false;
    bool has_prev_aim_err = false;
    double prev_aim_ex = 0.0;
    double prev_aim_ey = 0.0;
    int near_miss_streak = 0;
    int v037_occluded_sweep_steps = 0;
    [[maybe_unused]] double last_d_body_720 = 1e9;
    double hit_refine_started_s = -1.0;
    int hit_refine_ticks = 0;
    double best_hit_sx = 0.0;
    double best_hit_sy = 0.0;
    double best_hit_d = 1e9;
    double best_hit_t = -1.0;
    int lost_hit_recover_tries = 0;
    int none_streak = 0;
    [[maybe_unused]] int dbg_none_frames = 0;
    bool zero_detect_nudged = false;
    bool zero_detect_repressed = false;
    int red_streak = 0;
    double red_started_s = -1.0;
    BobberState last_seen_state = BobberState::None;
    int fish_miss_ticks = 0;
    bool last_sync_saw_fish = true;
    int micro_idx = 0;
    BobberState last_logged_state = BobberState::None;
    double last_ai_log_t = started - 1.0;
    // 轨迹追踪 + 动态拦截预判：首帧即时对齐，随后每 0.12s 同步鱼影并维护滑动轨迹速度/转向加速度，
    // 在帧间与短暂遮挡期持续外推鱼影位置，按浮标距离动态计算截击提前量。
    bool first_live_snap = true;
    bool ever_saw_real_fish = !has_live_fish_fn;
    double last_fish_sync_t = started - 1.0;
    double last_real_fish_obs_t = started;
    FishTrajectoryTracker tracker;
    FishShadowTracker kalman_tracker;
    tracker.reset(started, static_cast<double>(target_xy.x), static_cast<double>(target_xy.y), s);
    if (prof.predictive_lead && initial_fish_velocity.has_value()) {
        tracker.seed_velocity(initial_fish_velocity->first, initial_fish_velocity->second, s);
    }
    res.final_fish = target_xy;

    auto cancel_cast = [&](bool already_invalid = false) {
        const double cancel_t0 = ctx.clock->now_s();
        // 严禁往干地大幅甩杆画圈探红：无论当前红球还是水面，直接原地抬指松手；
        // 若为红球无效态，等待空闲 HUD 恢复即可；若落水，短等落水后直接单点收杆拉回，全程零甩杆。
        if (!ctx.touch->up(0)) {
            ctx.touch->release_all();
        }
        if (!ctx.should_stop()) {
            if (authorize_release && ctx.should_stop()) {
                res.cancelled = true;
                res.cast_released = false;
                return;
            }
            if (ctx.frames && ctx.hud_probe) {
                bool idle_restored = false;
                int polls_used = 0;
                if (already_invalid) {
                    ctx.clock->sleep_s(0.14);
                    Image last_after_cap;
                    for (int poll = 0; poll < 6 && !ctx.should_stop(); ++poll) {
                        ++polls_used;
                        if (auto after_cap = ctx.frames->capture();
                            after_cap.ok() && !after_cap.value.empty()) {
                            if (ctx.hud_probe->is_idle_hud(after_cap.value.view(), *ctx.mapper)) {
                                idle_restored = true;
                                break;
                            }
                            last_after_cap = std::move(after_cap.value);
                        }
                        if (poll + 1 < 6) {
                            ctx.clock->sleep_s(0.10);
                        }
                    }
                    if (!idle_restored && !ctx.should_stop() && !last_after_cap.empty()) {
                        idle_restored = retract_if_line_still_active(ctx, last_after_cap.view(), 0.0);
                    }
                } else {
                    // 非红球态松手会直接原地落水：等待 0.88s 落水动画完全结束进入可收杆态后再点收杆，
                    // 避免 0.58s 抢点被落水动画吞掉而干等 1.55s 触发二次重拍（4.1s -> ~1.9s）。
                    ctx.clock->sleep_s(0.88);
                    if (!ctx.should_stop()) {
                        if (auto after_cap = ctx.frames->capture();
                            after_cap.ok() && !after_cap.value.empty()) {
                            if (ctx.hud_probe->is_idle_hud(after_cap.value.view(), *ctx.mapper)) {
                                idle_restored = true;
                            } else if (!ctx.should_stop()) {
                                idle_restored = retract_if_line_still_active(ctx, after_cap.value.view(), 0.0);
                            }
                        }
                    }
                }
                (void)polls_used;
                PETIT_DBG_LOG(ctx, "[AIM] cancel_cast already_invalid=" + std::to_string(already_invalid ? 1 : 0) +
                                       " polls=" + std::to_string(polls_used) +
                                       " idle=" + std::to_string(idle_restored ? 1 : 0) +
                                       " dt_ms=" + std::to_string(static_cast<int>(std::lround((ctx.clock->now_s() - cancel_t0) * 1000.0))));
            }
        }
        res.cancelled = true;
        res.cast_released = false;
        telem.cancel_ms += std::max(0.0, (ctx.clock->now_s() - cancel_t0) * 1000.0);
    };

    auto finish_hit_cast = [&](Point bobber, Image frame, bool already_verified = false) -> AimCastOutcome {
        if (authorize_release) {
            auto reject = [&](AimCastStatus status = AimCastStatus::Cancelled) -> AimCastOutcome {
                cancel_cast();
                res.status = status;
                return res;
            };
            if (ctx.should_stop()) return reject(AimCastStatus::Stopped);
            if (!authorize_release(frame.view(), bobber)) return reject();
            if (!already_verified) {
                ctx.clock->sleep_s(0.06);
                if (ctx.should_stop()) return reject(AimCastStatus::Stopped);
                auto second = ctx.frames->capture();
                if (!second.ok()) {
                    return reject(ctx.should_stop() ? AimCastStatus::Stopped : AimCastStatus::CaptureFailed);
                }
                const BobberHit hit = detect_bobber_now(second.value.view(), bobber);
                const double delta = std::hypot(static_cast<double>(hit.center.x) - bobber.x,
                                                static_cast<double>(hit.center.y) - bobber.y);
                if (hit.state != BobberState::Hit || delta > 24.0 * s ||
                    !authorize_release(second.value.view(), hit.center)) {
                    return reject();
                }
                if (ctx.should_stop()) return reject(AimCastStatus::Stopped);
                bobber = hit.center;
                frame = std::move(second.value);
            }
        }
        if (ctx.should_stop()) {
            if (!ctx.touch->up(0)) {
                ctx.touch->release_all();
            }
            res.cast_released = false;
            res.hit_fish = false;
            res.cancelled = true;
            res.status = AimCastStatus::Stopped;
            return res;
        }
        // 分类器命中与几何兜底必须走同一条安全松手路径，避免任一分支漏释放触点。
        if (!ctx.touch->up(0)) {
            ctx.touch->release_all();
            res.cast_released = false;
            res.hit_fish = false;
            res.cancelled = true;
            res.status = AimCastStatus::Cancelled;
            detail::emit_warn(ctx, "抛竿圈居中命中但触控抬起失败，已安全释放全部触点并中止本竿");
            return res;
        }
        res.cast_released = true;
        res.hit_fish = true;
        res.status = AimCastStatus::HitCast;
        res.final_bobber = bobber;
        res.last_frame = std::move(frame);
        finalize_trial(true, "");
        if (prof.fast_damped_first_jump && !use_online_calib) {
            double commit_kx = cast_kx;
            bool commit_obs_x = cast_kx_axis_obs;
            double commit_ky = cast_ky;
            bool commit_obs_y = cast_ky_axis_obs;
            // Round 22/32/34: 端到端真实位移 (bobber - origin_bobber) / stick 直接测量每竿物理增益，
            // 仅在摇杆处于线性中段 (|stick|>=22px, |r|<0.86*R_max) 时采信，杜绝小分母噪点或边界限位毒化会话先验。
            if (v037_origin_bobber.has_value() && !v037_ever_clipped &&
                std::hypot(stick_x, stick_y) < kMaxStickRadius720 * 0.86) {
                const double total_drx = static_cast<double>(bobber.x - v037_origin_bobber->x) / s;
                const double total_dry = static_cast<double>(bobber.y - v037_origin_bobber->y) / s;
                if (std::abs(stick_x) >= 22.0 && std::abs(total_drx) >= 14.0 && (total_drx * stick_x > 0.0)) {
                    commit_kx = total_drx / stick_x;
                    commit_obs_x = true;
                }
                if (std::abs(stick_y) >= 22.0 && std::abs(total_dry) >= 14.0 && (total_dry * stick_y > 0.0)) {
                    commit_ky = total_dry / stick_y;
                    commit_obs_y = true;
                }
            }
            if (commit_obs_x || commit_obs_y) {
                g_v037_session_gain.commit_hit(frame_w, frame_h, phys_short_side, eff_dpi, default_gain,
                                               commit_kx, commit_obs_x, commit_ky, commit_obs_y);
            }
        }
        PETIT_DBG_LOG(ctx, "[AIM] HitCast ms=" +
                               std::to_string(static_cast<int>(std::lround((ctx.clock->now_s() - started) * 1000.0))) +
                               " bob=(" + std::to_string(bobber.x) + "," + std::to_string(bobber.y) +
                               ") fish=(" + std::to_string(res.final_fish.x) + "," + std::to_string(res.final_fish.y) +
                               ") stick=(" + std::to_string(static_cast<int>(std::lround(stick_x))) + "," +
                               std::to_string(static_cast<int>(std::lround(stick_y))) +
                               ") kx=" + std::to_string(static_cast<int>(std::lround(active_kx() * 100.0))) +
                               "% ky=" + std::to_string(static_cast<int>(std::lround(active_ky() * 100.0))) + "%");
        return res;
    };

#ifdef PETIT_DEBUG_LOG
    int dbg_aim_frames = 0;
#endif
    bool capture_aborted = false;
    while ((ctx.clock->now_s() - started) < timeout_s && !ctx.should_stop()) {
        const double cap_t0 = ctx.clock->now_s();
        auto cap = ctx.frames->capture();
        const double cap_dt_ms = std::max(0.0, (ctx.clock->now_s() - cap_t0) * 1000.0);
        telem.cap_ms += cap_dt_ms;
        ++telem.cap_calls;
        if (auto* f = active_fishing_funnel(); f && cap_dt_ms > 0.0) {
            f->record_stage_ms(FunnelStage::Capture, cap_dt_ms);
        }
        if (!cap.ok()) { capture_aborted = true; break; }
        ++aim_loop_frames;
        if (v037_verify_cooldown_frames > 0) --v037_verify_cooldown_frames;
        ++telem.loop_frames;
        PETIT_IF_DEBUG(++dbg_aim_frames;);
        const ImageView fv = cap.value.view();
        const double now = ctx.clock->now_s();

        const BobberHit bh = detect_bobber_now(fv, prev_bobber);
        last_seen_state = bh.state;
        if (bh.state == BobberState::Hit || bh.state == BobberState::Miss) {
            reticle_ever_seen = true;
        }
        // #983 直推快瞄引入 reticle_ever_seen + food_vision 门控；无实时体力视觉读数时按 fail-safe 保守放行 OCR。
        const bool allow_ocr = should_run_aim_stamina_ocr(
            prof.strategy,
            reticle_ever_seen,
            /*food_vision_ready=*/ctx.food != nullptr,
            /*toast_ready=*/ctx.food != nullptr,
            /*has_center_toast_pill=*/false,
            /*stamina_healthy=*/false,
            (bh.state == BobberState::None) ? none_streak : 0,
            (bh.state == BobberState::Red) ? red_streak : 0,
            now - last_stamina_ocr_t);
        if (allow_ocr) {
            last_stamina_ocr_t = now;
        }
        bool toast_rejected = false;
        if (check_aim_toasts(fv, allow_ocr, &toast_rejected)) {
            res.stamina_exhausted = true;
            res.status = AimCastStatus::StaminaExhausted;
            res.last_frame = cap.value.clone();
            (void)ctx.touch->up(0);
            res.cancelled = true;
            res.cast_released = false;
            return res;
        }
        if (toast_rejected) {
            detail::emit_info(ctx, "检测到游戏提示当前位置无法钓鱼/离水面近一点，立即取消本竿");
            cancel_cast();
            res.cast_rejected = true;
            res.status = AimCastStatus::CastRejected;
            res.last_frame = cap.value.clone();
            return res;
        }
        // #712 t=0.30s 右下摇杆鲜红小球极速无效早停检测：
        // 像素 >= 400*s² 比地面红叉淡入快 200-300ms 暴露背海/朝陆死锁起手，立即中止并交由外层重新转向对准。
        if (bh.state != BobberState::Hit && (now - down_ts) >= kCastInvalidEarlyCheckS) {
            const auto knob_red = BobberDetector::detect_cast_knob_red_invalid(fv, *ctx.mapper, cast_pt);
            if (knob_red.is_red_invalid) {
                // 拉黑/标为 CastRejected 前先核查是否因体力不足导致抛竿受拒，体力不足优先触发补食。
                if (check_aim_toasts(fv, /*allow_ocr=*/true, nullptr)) {
                    res.stamina_exhausted = true;
                    res.status = AimCastStatus::StaminaExhausted;
                    res.last_frame = cap.value.clone();
                    (void)ctx.touch->up(0);
                    res.cancelled = true;
                    res.cast_released = false;
                    return res;
                }
                detail::emit_info(ctx, "t=" +
                                           std::to_string(static_cast<int>(std::lround((now - down_ts) * 1000.0))) +
                                           "ms 检测到右下抛竿摇杆红球无效态（red_px=" +
                                           std::to_string(knob_red.red_pixels) +
                                           "），提前中止本竿并重新对准");
                cancel_cast(/*already_invalid=*/true);
                res.cast_rejected = true;
                res.invalid_knob_early_abort = true;
                res.status = AimCastStatus::CastRejected;
                res.last_frame = cap.value.clone();
                return res;
            }
        }
        if (bh.state == BobberState::Red) {
            if (red_started_s < 0.0) red_started_s = now;
            ++red_streak;
            if (red_streak >= 10 && (now - red_started_s) >= 1.2) {
                if (check_aim_toasts(fv, /*allow_ocr=*/true, nullptr)) {
                    res.stamina_exhausted = true;
                    res.status = AimCastStatus::StaminaExhausted;
                    res.last_frame = cap.value.clone();
                    (void)ctx.touch->up(0);
                    res.cancelled = true;
                    res.cast_released = false;
                    return res;
                }
                detail::emit_info(ctx, "抛竿圈持续处于红圈不可抛区（疑似浅滩/岸上），提前取消本竿避免空耗");
                cancel_cast(/*already_invalid=*/true);
                res.cast_rejected = true;
                res.status = AimCastStatus::CastRejected;
                res.last_frame = cap.value.clone();
                return res;
            }
        } else {
            red_streak = 0;
            red_started_s = -1.0;
        }

        if (guard_competitor && !canal_mask_small.empty()) {
            const std::optional<Point> self_pt =
                (bh.state != BobberState::None) ? std::optional<Point>(bh.center) : std::nullopt;
            if (detail::two_frame_competitor_check(ctx, fv, canal_mask_small, 0.09, self_pt)) {
                res.competitor_aborted = true;
                res.status = AimCastStatus::CompetitorAborted;
                cancel_cast();
                return res;
            }
        }

        if (bh.state == BobberState::None) {
            ++dbg_none_frames;
            hit_confirm_streak = 0;
            miss_center_streak = 0;
            near_miss_streak = 0;
            hit_refine_started_s = -1.0;
            hit_refine_ticks = 0;
            direct_settling = false;
            direct_settle_prev_pt.reset();
            direct_settle_prev_gap_720.reset();
            direct_start_bobber.reset();
            direct_target_pt.reset();
            direct_settle_samples = 0;
            last_step_was_direct = false;
            last_step_boundary_clipped = false;
            last_sent_dx = 0.0;
            last_sent_dy = 0.0;
            clear_in_flight();
            if (++none_streak >= 2) {
                prev_bobber.reset();
                prev_bobber_scale = 1.0;
            }
            // 全程从未检出浮标时的零检出自愈：先轻推唤醒遮挡落点圈，再做一次抬手重按，仍无检出则提前早退。
            if (!v037_origin_bobber.has_value() && !prev_bobber.has_value()) {
                const double zero_elapsed = now - started;
                if (!zero_detect_nudged && none_streak >= 3 && std::hypot(stick_x, stick_y) < 1.0) {
                    const double cx = static_cast<double>(fv.width()) * 0.5;
                    const double cy = static_cast<double>(fv.height()) * 0.5;
                    double vx = static_cast<double>(target_xy.x) - cx;
                    double vy = static_cast<double>(target_xy.y) - cy;
                    const double vn = std::hypot(vx, vy);
                    if (vn < 1.0) {
                        vx = 0.0;
                        vy = -1.0;
                    } else {
                        vx /= vn;
                        vy /= vn;
                    }
                    stick_x = vx * 20.0;
                    stick_y = vy * 20.0;
                    cur_ax = std::clamp(
                        cast_pt.x + static_cast<int>(std::lround(stick_x * s)), safe_x0, safe_x1);
                    cur_ay = std::clamp(
                        cast_pt.y + static_cast<int>(std::lround(stick_y * s)), safe_y0, safe_y1);
                    (void)ctx.touch->move(0, cur_ax, cur_ay);
                    zero_detect_nudged = true;
                } else if (!zero_detect_repressed && zero_elapsed >= 1.5) {
                    (void)ctx.touch->up(0);
                    ctx.clock->sleep_s(0.15);
                    if (ctx.should_stop()) break;
                    if (!ctx.touch->down(0, cast_pt.x, cast_pt.y)) break;
                    ctx.clock->sleep_s(0.32);
                    stick_x = 0.0;
                    stick_y = 0.0;
                    cur_ax = std::clamp(cast_pt.x, safe_x0, safe_x1);
                    cur_ay = std::clamp(cast_pt.y, safe_y0, safe_y1);
                    zero_detect_repressed = true;
                    none_streak = 0;
                    continue;
                } else if (zero_detect_repressed && zero_elapsed >= 2.5) {
                    break;
                }
            } else if (prof.fast_damped_first_jump && v037_origin_bobber.has_value() && none_streak >= 6) {
                break;
            }
            ctx.clock->sleep_s(0.06);
            continue;
        }
        none_streak = 0;
        if (!v037_origin_bobber.has_value() && bh.state != BobberState::Red &&
            std::hypot(stick_x, stick_y) < 1.0) {
            v037_origin_bobber = bh.center;
        }

        // FlickCast（PR #429/#536/#603）首段甩指后稳态观测：
        // 等待浮标惯性停稳（帧间漂移 <= 8px）后再放行增益校准与微调；检测明显回弹与越过目标的过冲。
        if (direct_settling) {
            if (bh.state == BobberState::Hit || bh.state == BobberState::Red) {
                if (bh.state == BobberState::Hit) {
                    g_reticle_aim_calib.record_flick_result(/*overshot=*/false);
                } else {
                    g_reticle_aim_calib.reject_trial("red_ring");
                }
                direct_settling = false;
                direct_settle_prev_pt.reset();
                direct_settle_prev_gap_720.reset();
                direct_start_bobber.reset();
                direct_target_pt.reset();
            } else {
                const bool has_prev_sample = direct_settle_prev_pt.has_value();
                const double drift_720 = has_prev_sample
                    ? (std::hypot(static_cast<double>(bh.center.x - direct_settle_prev_pt->x),
                                  static_cast<double>(bh.center.y - direct_settle_prev_pt->y)) / s)
                    : 0.0;
                const double gap_720 = std::hypot(
                    static_cast<double>(bh.center.x - res.final_fish.x),
                    static_cast<double>(bh.center.y - res.final_fish.y)) / s;
                if (direct_settle_prev_gap_720.has_value()) {
                    g_reticle_aim_calib.record_trial_rebound(*direct_settle_prev_gap_720, gap_720);
                }
                const bool moving = has_prev_sample && (drift_720 > kCastDirectDriftPx720);
                if ((!has_prev_sample || moving) && direct_settle_samples < 2) {
                    direct_settle_prev_pt = bh.center;
                    direct_settle_prev_gap_720 = gap_720;
                    ++direct_settle_samples;
                    ctx.clock->sleep_s((gap_720 <= 50.0 || moving) ? kCastDirectSlowGapS : kCastDirectSampleGapS);
                    continue;
                }
                direct_settling = false;
                direct_settle_prev_pt.reset();
                direct_settle_prev_gap_720.reset();
                if (direct_start_bobber.has_value() && direct_target_pt.has_value()) {
                    const double sx0 = static_cast<double>(direct_start_bobber->x);
                    const double sy0 = static_cast<double>(direct_start_bobber->y);
                    const double tx0 = static_cast<double>(direct_target_pt->x);
                    const double ty0 = static_cast<double>(direct_target_pt->y);
                    const double cx0 = static_cast<double>(bh.center.x);
                    const double cy0 = static_cast<double>(bh.center.y);
                    const bool crossed_x =
                        ((sx0 - tx0) * (cx0 - tx0) < 0.0) && (std::abs(cx0 - tx0) > kCastDirectDriftPx720 * s);
                    const bool crossed_y =
                        ((sy0 - ty0) * (cy0 - ty0) < 0.0) && (std::abs(cy0 - ty0) > kCastDirectDriftPx720 * s);
                    g_reticle_aim_calib.record_flick_result(crossed_x || crossed_y);
                }
                direct_start_bobber.reset();
                direct_target_pt.reset();
                if (moving) {
                    // 连续 2 次观测后仍在大幅滑移：拒绝本竿学习并重置移动历史，防残余惯性污染稳定倍率。
                    g_reticle_aim_calib.reject_trial("unsettled_drift");
                    prev_bobber.reset();
                    prev_bobber_scale = 1.0;
                    last_sent_dx = 0.0;
                    last_sent_dy = 0.0;
                    clear_in_flight();
                    last_step_was_direct = false;
                    last_step_boundary_clipped = false;
                }
            }
        }

        // 自校准单指摇杆增益（仅写入本竿临时倍率，真正命中松手后再经滚动中位数 <=8% 限幅晋升稳定倍率）。
        // 先清理超期在途指令，再按同向 FIFO 核销本帧实测浮标位移，避免 1-2 帧采集管线延迟导致重复推杆过冲或错配增益。
        // 实机 Shizuku 虚拟屏 + ONNX 单帧耗时约 220~300ms，2 帧管线延迟可达 0.50~0.55s；
        // v037 在途过期窗口需 >= 0.62s，避免首跳刚发出 2 帧后过早过期导致后续小步错配全部位移拉爆 kx=300%。
        // 3 段微斜坡已消除 Unity OnBeginDrag 500~620ms 首跳冻结，在途窗口收紧至 0.38s 以加速残差核销与追击。
        const double inflight_expire_s =
            (prof.strategy == CastStrategy::V040Adaptive)
                ? 0.46
                : (prof.fast_damped_first_jump ? 0.38 : kInFlightMoveExpireS);
        while (!in_flight_moves.empty() && (now - in_flight_moves.front().ts) > inflight_expire_s) {
            in_flight_moves.pop_front();
        }
        last_bobber_step_720 = 0.0;
        if (prev_bobber.has_value()) {
            const double drx = (bh.center.x - prev_bobber->x) / s;
            const double dry = (bh.center.y - prev_bobber->y) / s;
            last_bobber_step_720 = std::hypot(drx, dry);
            const bool had_in_flight = !in_flight_moves.empty();
            auto consume_in_flight_axis = [&](int axis, double dr, double live_k, bool& out_partial) -> double {
                out_partial = false;
                if (std::abs(dr) < 4.0) return 0.0;
                const double safe_k = std::max(0.5, live_k);
                double rem = dr;
                double paired_d = 0.0;
                for (auto& m : in_flight_moves) {
                    double& md = (axis == 0) ? m.dx : m.dy;
                    if (std::abs(md) < 0.5) continue;
                    if (md * rem <= 0.0) continue;
                    const double expected_dr = md * safe_k;
                    if (std::abs(rem) >= 0.40 * std::abs(expected_dr)) {
                        paired_d += md;
                        const double consumed_dr =
                            std::copysign(std::min(std::abs(rem), std::abs(expected_dr)), rem);
                        md = 0.0;
                        rem -= consumed_dr;
                        if (std::abs(rem) < 4.0) break;
                    } else {
                        const double consumed_d = rem / safe_k;
                        paired_d += consumed_d;
                        md -= consumed_d;
                        rem = 0.0;
                        out_partial = true;
                        break;
                    }
                }
                while (!in_flight_moves.empty() &&
                       std::abs(in_flight_moves.front().dx) < 0.5 &&
                       std::abs(in_flight_moves.front().dy) < 0.5) {
                    in_flight_moves.pop_front();
                }
                return paired_d;
            };
            bool partial_x = false;
            bool partial_y = false;
            const double paired_dx = consume_in_flight_axis(0, drx, active_kx(), partial_x);
            const double paired_dy = consume_in_flight_axis(1, dry, active_ky(), partial_y);
            const double cal_dx = had_in_flight ? paired_dx : last_sent_dx;
            const double cal_dy = had_in_flight ? paired_dy : last_sent_dy;
            // v037 单竿局部有效增益估计与分轴 EMA 细化：首跳首次观测直接初始化，后续干净大步移位按 X/Y 独立更新
            // （适应实机斜俯视角 ky < kx 的各向异性）；仅消费完整核销的真实位移，杜绝 partial=rem/safe_k 的自循环锁死。
            if (prof.fast_damped_first_jump && !use_online_calib &&
                bh.state != BobberState::Red && !last_step_boundary_clipped &&
                (!partial_x || !partial_y) &&
                std::hypot(stick_x, stick_y) < kMaxStickRadius720 * 0.94) {
                const double cal_mag = std::hypot(cal_dx, cal_dy);
                const double dr_mag = std::hypot(drx, dry);
                const double dot = cal_dx * drx + cal_dy * dry;
                const double min_mag = cast_gain_calibrated ? 10.0 : 8.0;
                const double min_cos = cast_gain_calibrated ? 0.78 : 0.68;
                if (cal_mag >= min_mag && dr_mag >= min_mag && dot > min_cos * cal_mag * dr_mag) {
                    const double k_lo = std::min(0.45, default_gain * 0.28);
                    const double k_hi = default_gain * 1.12;
                    const double est_iso = std::clamp(dr_mag / cal_mag, k_lo, k_hi);
                    const double axis_min_cal = cast_gain_calibrated ? 10.0 : 8.0;
                    const bool clean_x = (!partial_x && std::abs(cal_dx) >= axis_min_cal && std::abs(drx) >= 6.0 && (cal_dx * drx > 0.0));
                    const bool clean_y = (!partial_y && std::abs(cal_dy) >= axis_min_cal && std::abs(dry) >= 6.0 && (cal_dy * dry > 0.0));
                    if (clean_x || clean_y) {
                        const double est_kx = clean_x ? std::clamp(drx / cal_dx, k_lo, k_hi) : est_iso;
                        const double est_ky = clean_y ? std::clamp(dry / cal_dy, k_lo, k_hi) : est_iso;
                        if (!cast_gain_calibrated) {
                            cast_kx = est_kx;
                            cast_ky = est_ky;
                            cast_kx_axis_obs = clean_x;
                            cast_ky_axis_obs = clean_y;
                            cast_gain_calibrated = true;
                        } else {
                            if (clean_x) {
                                cast_kx = cast_kx_axis_obs ? (0.65 * cast_kx + 0.35 * est_kx) : (0.50 * cast_kx + 0.50 * est_kx);
                                cast_kx_axis_obs = true;
                            } else if (!cast_kx_axis_obs && !partial_x) {
                                cast_kx = 0.65 * cast_kx + 0.35 * est_iso;
                            }
                            if (clean_y) {
                                cast_ky = cast_ky_axis_obs ? (0.65 * cast_ky + 0.35 * est_ky) : (0.50 * cast_ky + 0.50 * est_ky);
                                cast_ky_axis_obs = true;
                            } else if (!cast_ky_axis_obs && !partial_y) {
                                cast_ky = 0.65 * cast_ky + 0.35 * est_iso;
                            }
                        }
                    }
                }
            }
            const bool allow_gain_cal =
                use_online_calib && (bh.state != BobberState::Red) &&
                (std::hypot(stick_x, stick_y) < kMaxStickRadius720 * 0.92);
            const bool scale_stable =
                (bh.scale <= 0.0 || prev_bobber_scale <= 0.0 ||
                 std::abs(bh.scale / prev_bobber_scale - 1.0) <= 0.18);
            if (allow_gain_cal && scale_stable) {
                if (last_step_was_direct) {
                    // PR #429/#536 直接位移校准护栏：半途限位或边界截断偏离预期 > max(8px, 40%) 时跳过更新增益，
                    // 但保留 prev_bobber 与 last_sent_dx/dy 使下方 motion_clamp_streak 仍能准确统计顶边限位。
                    const double exp_x = cal_dx * g_reticle_aim_calib.live_kx();
                    const double exp_y = cal_dy * g_reticle_aim_calib.live_ky();
                    const double tol_x = std::max(kCastDirectDriftPx720, std::abs(exp_x) * kCastDirectMaxTravelError);
                    const double tol_y = std::max(kCastDirectDriftPx720, std::abs(exp_y) * kCastDirectMaxTravelError);
                    const bool x_ok = (std::abs(drx - exp_x) <= tol_x);
                    const bool y_ok = (std::abs(dry - exp_y) <= tol_y);
                    if (!last_step_boundary_clipped && x_ok && y_ok) {
                        g_reticle_aim_calib.observe_live_axis(0, cal_dx, drx);
                        g_reticle_aim_calib.observe_live_axis(1, cal_dy, dry);
                    }
                } else {
                    g_reticle_aim_calib.observe_live_axis(0, cal_dx, drx);
                    g_reticle_aim_calib.observe_live_axis(1, cal_dy, dry);
                }
            }
            const double sent = std::hypot(last_sent_dx, last_sent_dy);
            const double moved = std::hypot(drx, dry);
            double pending_stick_sum = 0.0;
            for (const auto& m : in_flight_moves) {
                pending_stick_sum += std::hypot(m.dx, m.dy);
            }
            const bool pending_meaningful_move =
                !in_flight_moves.empty() && (pending_stick_sum >= prof.motion_clamp_min_sent_720);
            const bool pinned_on_edge =
                (std::hypot(stick_x, stick_y) >= kMaxStickRadius720 * 0.90) && (moved < 10.0);
            const auto [c_fx, c_fy] = prof.predictive_lead
                ? tracker.predict_position(now, s)
                : std::make_pair(static_cast<double>(res.final_fish.x), static_cast<double>(res.final_fish.y));
            const double approx_d_720 =
                std::hypot(static_cast<double>(bh.center.x) - c_fx, static_cast<double>(bh.center.y) - c_fy) / s;
            // 仅当圈已贴近鱼身 (<=38px) 亮圈精调时豁免限位中止；远距亮圈或 3D 躯干扇区限位须触发 clamped 重靠岸。
            const bool allow_clamp_check = (bh.state != BobberState::Hit) || (approx_d_720 > 38.0);
            if (allow_clamp_check &&
                (((sent >= prof.motion_clamp_min_sent_720 || pending_meaningful_move) && moved < 6.0) ||
                 (pinned_on_edge && approx_d_720 > 45.0))) {
                if (++motion_clamp_streak >= 2) {
                    res.clamped = true;
                    break;
                }
            } else if (!prof.enable_dist_stall_clamp || moved >= 7.0) {
                motion_clamp_streak = 0;
            }
            if (prof.enable_dist_stall_clamp) {
                if (allow_clamp_check && approx_d_720 > 46.0) {
                    if (approx_d_720 + 4.5 < best_stall_dist_720) {
                        best_stall_dist_720 = approx_d_720;
                        dist_stall_streak = 0;
                    } else if (sent >= 4.0 || std::hypot(stick_x, stick_y) >= 34.0) {
                        if (++dist_stall_streak >= 3) {
                            res.clamped = true;
                            break;
                        }
                    }
                } else {
                    dist_stall_streak = 0;
                    best_stall_dist_720 = std::min(best_stall_dist_720, approx_d_720);
                }
            }
        }
        last_step_was_direct = false;
        last_step_boundary_clipped = false;
        prev_bobber = bh.center;
        prev_bobber_scale = bh.scale;
        res.final_bobber = bh.center;

        // 实时鱼影位置同步前置到 Hit 判定之前：即使首帧鱼竿框即亮（擦边/浅水高亮），也先刷新真实鱼身中心再判断是否对心。
        // 已知上一帧目标位置且置信可靠时优先走局部裁窗（~300x300 对齐缩放）提速并消除远鱼跳锁，失锁/触边即刻回退全海面 ROI。
        const double fish_sync_interval_s = prof.fast_damped_first_jump ? 0.06 : 0.12;
        if (has_live_fish_fn && (first_live_snap || (now - last_fish_sync_t) >= fish_sync_interval_s)) {
            const auto [pred_now_x, pred_now_y] = prof.predictive_lead
                ? tracker.predict_position(now, s)
                : std::make_pair(static_cast<double>(res.final_fish.x), static_cast<double>(res.final_fish.y));
            const bool solid_lock_active =
                !first_live_snap && (last_seen_state == BobberState::Hit || bh.state == BobberState::Hit);
            const double match_r =
                first_live_snap ? (250.0 * s)
                : solid_lock_active ? (75.0 * s)
                : (ever_saw_real_fish && fish_miss_ticks < 2) ? (88.0 * s)
                                                               : (165.0 * s);
            // v037 进瞄前刚完成鱼影锁定，首帧同样优先走局部裁窗（未命中/近边自动回退全海面），直省首跳前 40~70ms。
            const bool allow_local_crop = (prof.fast_damped_first_jump || !first_live_snap) &&
                                          last_sync_saw_fish && (fish_miss_ticks == 0) &&
                                          static_cast<bool>(local_fish_detect_fn);
            const Point pred_pt{
                std::clamp(static_cast<int>(std::lround(pred_now_x)), 0, std::max(0, fv.width() - 1)),
                std::clamp(static_cast<int>(std::lround(pred_now_y)), 0, std::max(0, fv.height() - 1)),
            };
            const double fish_t0 = ctx.clock->now_s();
            const AimLocalCropMatchResult match_res = detect_aim_fish_coarse_to_fine(
                fv, pred_pt, bh.center, bh.state, s, match_r, allow_local_crop,
                local_fish_detect_fn, live_fish_detect_fn);
            const double fish_dt_ms = std::max(0.0, (ctx.clock->now_s() - fish_t0) * 1000.0);
            telem.fish_ms += fish_dt_ms;
            ++telem.fish_calls;
            if (auto* f = active_fishing_funnel(); f && fish_dt_ms > 0.0) {
                f->record_stage_ms(FunnelStage::Recognition, fish_dt_ms);
            }
            if (match_res.matched.has_value()) {
                const FishShadow& matched_fish = *match_res.matched;
                const bool was_first_live_snap = first_live_snap;
                if (first_live_snap) {
                    const double snap_d = std::hypot(
                        static_cast<double>(matched_fish.cx) - pred_now_x,
                        static_cast<double>(matched_fish.cy) - pred_now_y);
                    if (prof.predictive_lead && initial_fish_velocity.has_value()) {
                        if (snap_d <= 140.0 * s && (now - started) >= 0.05) {
                            tracker.observe(now, static_cast<double>(matched_fish.cx),
                                            static_cast<double>(matched_fish.cy), s);
                        } else {
                            tracker.reset(now, static_cast<double>(matched_fish.cx),
                                          static_cast<double>(matched_fish.cy), s);
                            tracker.seed_velocity(initial_fish_velocity->first, initial_fish_velocity->second, s);
                        }
                    } else if (prof.predictive_lead && snap_d <= 110.0 * s && (now - started) >= 0.04) {
                        // 利用进瞄起手 -> 首帧实检的位移立即测出初速并使 observation_count >= 2，
                        // 避免首帧即亮实线时因速度为 0 误判成静止鱼跳过二次轨迹预判。
                        tracker.observe(now, static_cast<double>(matched_fish.cx),
                                        static_cast<double>(matched_fish.cy), s);
                    } else {
                        tracker.reset(now, static_cast<double>(matched_fish.cx),
                                      static_cast<double>(matched_fish.cy), s);
                    }
                    first_live_snap = false;
                } else if (prof.predictive_lead) {
                    const double obs_jump = std::hypot(
                        static_cast<double>(matched_fish.cx) - pred_now_x,
                        static_cast<double>(matched_fish.cy) - pred_now_y);
                    if (obs_jump <= 72.0 * s) {
                        tracker.observe(now, static_cast<double>(matched_fish.cx),
                                        static_cast<double>(matched_fish.cy), s);
                    } else {
                        tracker.reset(now, static_cast<double>(matched_fish.cx),
                                      static_cast<double>(matched_fish.cy), s);
                    }
                } else {
                    tracker.reset(now, static_cast<double>(matched_fish.cx),
                                  static_cast<double>(matched_fish.cy), s);
                }
                if (prof.predictive_lead) {
                    (void)kalman_tracker.update(now, {matched_fish}, s);
                    if (!was_first_live_snap) {
                        if (const auto kf = kalman_tracker.match_near({matched_fish.cx, matched_fish.cy}, 90.0, s, false);
                            kf.has_value() && kf->confirm_streak >= 3 && kf->has_reliable_velocity()) {
                            tracker.blend_velocity(kf->vx, kf->vy, 0.35, s);
                        }
                    }
                }
                const double moved_from_prev_720 =
                    std::hypot(static_cast<double>(matched_fish.cx - res.final_fish.x),
                               static_cast<double>(matched_fish.cy - res.final_fish.y)) / s;
                if (moved_from_prev_720 > 16.0) {
                    v037_occluded_sweep_steps = 0;
                }
                res.final_fish = Point{matched_fish.cx, matched_fish.cy};
                fish_miss_ticks = 0;
                last_sync_saw_fish = true;
                ever_saw_real_fish = true;
                last_real_fish_obs_t = now;
            } else {
                last_sync_saw_fish = false;
                tracker.note_miss();
                if (prof.predictive_lead) {
                    (void)kalman_tracker.update(now, {}, s);
                }
                // 浮标白圈真正盖在鱼身正上方 (<=58px) 且按下后已实际观测到鱼影且近期 1.6s 内有真实鱼影观测时，
                // 视为正常遮挡而非鱼影消失；按下后全程未见鱼时绝不豁免。
                const double d_reticle_fish_720 =
                    std::hypot(static_cast<double>(bh.center.x) - pred_now_x,
                               static_cast<double>(bh.center.y) - pred_now_y) / s;
                if (ever_saw_real_fish && d_reticle_fish_720 <= 58.0 && (now - last_real_fish_obs_t) <= 1.6) {
                    fish_miss_ticks = 0;
                } else {
                    ++fish_miss_ticks;
                }
            }
            last_fish_sync_t = now;
            const double d_abort_720 =
                std::hypot(static_cast<double>(bh.center.x) - pred_now_x,
                           static_cast<double>(bh.center.y) - pred_now_y) / s;
            // v037 空水快撤：长按后从未在实时帧中观测到真实鱼影且连续失锁时提前取消；
            // 远距 (>120px) 0.40s/3 拍快撤；近距 (<=36px) 白圈易直接遮挡真实鱼影，需先放行完整 4 点十字微扫
            // （含横向 ±24px）再于 0.90s/5 拍收手，避免仅扫完 2 步纵向就在 0.65s 误撤真鱼；
            // 中距 (36..120px) 首跳推杆后 0.95s/5 拍止损（避免空追 1.45s 假鱼影）。
            const int empty_abort_ticks =
                (d_abort_720 > 120.0) ? 3
                : (d_abort_720 <= 36.0 && v037_occluded_sweep_steps < 4) ? 7
                : 5;
            const double empty_abort_min_s =
                (d_abort_720 > 120.0) ? 0.40
                : (d_abort_720 <= 36.0 && v037_occluded_sweep_steps < 4) ? 1.25
                : (v037_occluded_sweep_steps >= 4) ? 0.90
                : 0.95;
            if (prof.fast_damped_first_jump && strict_hit && bh.state != BobberState::Hit &&
                !ever_saw_real_fish && fish_miss_ticks >= empty_abort_ticks && (now - started) >= empty_abort_min_s) {
                detail::emit_info(ctx, "瞄准起始未检出真实鱼影，快速取消抛竿");
                break;
            }
            // v037 近距微扫后快撤：曾见过真实鱼影但随后连续失锁 >=6 拍、距上次观测 >=1.20s、
            // 且已完成完整 4 点十字微扫仍无实线命中时，立即取消避免 dist<=12px 僵局干等 8.8s 超时；
            // 若连续两轮 4 点微扫 (8 步) 仍从未亮实线 (best_hit_t < 0) 且已耗时 >=2.2s，亦判定为礁石/水草误报快撤。
            if (prof.fast_damped_first_jump && strict_hit && bh.state != BobberState::Hit &&
                ever_saw_real_fish &&
                ((v037_occluded_sweep_steps >= 4 && fish_miss_ticks >= 6 &&
                  (now - last_real_fish_obs_t) >= 1.20) ||
                 (v037_occluded_sweep_steps >= 8 && best_hit_t < 0.0 && (now - started) >= 2.20))) {
                detail::emit_info(ctx, "近距四向微扫后鱼影仍无命中，快速取消抛竿");
                break;
            }
            const double miss_abort_min_d = (prof.fast_fish_miss_abort_ticks < 8) ? 90.0 : 110.0;
            const double miss_abort_min_s = (prof.fast_fish_miss_abort_ticks < 8) ? 0.8 : 1.2;
            if (strict_hit && bh.state != BobberState::Hit &&
                fish_miss_ticks >= prof.fast_fish_miss_abort_ticks && d_abort_720 > miss_abort_min_d &&
                (now - started) >= miss_abort_min_s) {
                detail::emit_info(ctx, "瞄准期间鱼影连续消失（疑似浅滩误报或已游离），取消抛竿");
                break;
            }
        }
        auto [cur_fx, cur_fy] = prof.predictive_lead
            ? tracker.predict_position(now, s)
            : std::make_pair(static_cast<double>(res.final_fish.x), static_cast<double>(res.final_fish.y));
        res.final_fish = Point{
            std::clamp(static_cast<int>(std::lround(cur_fx)), safe_x0, safe_x1),
            std::clamp(static_cast<int>(std::lround(cur_fy)), safe_y0, safe_y1),
        };
        const double fish_sp_720 = prof.predictive_lead ? (tracker.speed() / s) : 0.0;
        const double pre_d_body_720 = std::hypot(static_cast<double>(bh.center.x) - cur_fx,
                                                 static_cast<double>(bh.center.y) - cur_fy) / s;
        // 4.0 反尾追画圈：近距 (<=50px) 白圈遮挡鱼影会导致 YOLO 框中心抖动产生伪速度，
        // 故 4.0 仅在远距 (>50px) 且连续 >=3 帧平滑游动 (22..120px/s) 时启用提前量，近距严格直指真实鱼心。
        const bool outer_valid_lead =
            (prof.strategy == CastStrategy::V040Adaptive)
                ? (prof.predictive_lead && pre_d_body_720 > 50.0 &&
                   tracker.observation_count() >= 3 && fish_sp_720 >= 22.0 && fish_sp_720 <= 120.0)
                : (prof.predictive_lead && (fish_sp_720 <= 145.0));
        const double intercept_reticle_speed_720 = prof.fast_damped_first_jump ? 460.0 : 260.0;
        const auto [raw_aim_x, raw_aim_y] = outer_valid_lead
            ? tracker.predict_intercept(now, bh.center, s, intercept_reticle_speed_720)
            : std::make_pair(cur_fx, cur_fy);
        double aim_tx = std::clamp(raw_aim_x, static_cast<double>(safe_x0), static_cast<double>(safe_x1));
        double aim_ty = std::clamp(raw_aim_y, static_cast<double>(safe_y0), static_cast<double>(safe_y1));
        Point active_bobber_center = bh.center;
        const double d_body_720 = pre_d_body_720;
        // 3D 俯视透视纵向压缩约 1.35×（椭圆半径 rx≈56, ry≈36）：纵向偏 26..29px 即为明显擦边！
        // 放行严格按真实鱼身中心椭圆距离判准（预测截击点仅驱动摇杆移动，绝不用 min(body,aim) 放宽门槛）。
        auto ellip_dist_720 = [&](double x1, double y1, double x2, double y2) {
            const double dx = (x1 - x2) / s;
            const double dy = ((y1 - y2) / s) * 1.35;
            return std::hypot(dx, dy);
        };
        const double d_body_ellip = ellip_dist_720(bh.center.x, bh.center.y, cur_fx, cur_fy);
        const double d_aim_ellip = ellip_dist_720(bh.center.x, bh.center.y, aim_tx, aim_ty);
        // v037 近距游动鱼影短时前馈（90ms，上限 14px）：仅在有效游速 (12..110px/s) 启用，防伪速度推飞（4.0 近距禁用前馈防尾追画圈）。
        if (prof.fast_damped_first_jump && prof.strategy != CastStrategy::V040Adaptive &&
            outer_valid_lead && fish_sp_720 >= 12.0 && d_body_720 <= 28.0) {
            double ffx = (tracker.vx() / s) * 0.09;
            double ffy = (tracker.vy() / s) * 0.09;
            const double fmag = std::hypot(ffx, ffy);
            if (fmag > 14.0) {
                ffx *= (14.0 / fmag);
                ffy *= (14.0 / fmag);
            }
            aim_tx = std::clamp(aim_tx + ffx * s, static_cast<double>(safe_x0), static_cast<double>(safe_x1));
            aim_ty = std::clamp(aim_ty + ffy * s, static_cast<double>(safe_y0), static_cast<double>(safe_y1));
        }
        // 静止鱼影要求压准鱼身中心；游动鱼影须同时贴近鱼身中心与短截击点，绝不在鱼尾擦边提前松手！
        const double d_center_720 = (fish_sp_720 >= 15.0) ? std::max(d_body_ellip, d_aim_ellip * 0.85) : d_body_ellip;

        // 实机黄金对心阈值：
        // - 居中直抛：椭圆距离 <=24px（|dx|<=24, |dy|<=17.7，落在鱼身核心区后立即确认松手，防止过度拉拽把亮圈拖离鱼口）；
        // - 精调放行：擦边亮圈（>24px）绝不首拍仓促抛竿，柔和向鱼心拉近 >=0.35s 且 >=3 拍后，若仍稳定实心亮圈且 <=36px，
        //   则果断抛竿防错过可钓真鱼；同时记忆最佳近距亮圈摇杆位，若微调脱靶则自动回拉。
        constexpr double kCenteredHitDist720 = 24.0;
        constexpr double kRefineFallbackDist720 = 36.0;
        constexpr double kHitRefineBudgetS = 0.35;
        const double p_solid_now = bh.ai_probs[static_cast<std::size_t>(ReticleClass::Solid)];
        const double p_miss_now = bh.ai_probs[static_cast<std::size_t>(ReticleClass::Miss)];
        const double eff_p_solid_now =
            (bh.ai_label == ReticleClass::Solid) ? std::max(p_solid_now, bh.ai_confidence) : p_solid_now;
        last_d_body_720 = d_body_720;

        // 统一实线框确认门禁：
        // - AI 可用时若分类器明确判为虚线/非实线或实线置信显著偏低，严禁 centered_now / refined_close_enough 绕过抛竿；
        // - 纯几何路径（无 AI）同样必须通过实线覆盖率与连续性校验，杜绝虚线框假 Hit 盲抛。
        auto is_verified_solid_reticle = [&](const BobberHit& h) -> bool {
            if (h.state != BobberState::Hit) return false;
            if (h.ai_used) {
                const double p_sol = h.ai_probs[static_cast<std::size_t>(ReticleClass::Solid)];
                const double p_ms = h.ai_probs[static_cast<std::size_t>(ReticleClass::Miss)];
                const double eff_sol =
                    (h.ai_label == ReticleClass::Solid) ? std::max(p_sol, h.ai_confidence) : p_sol;
                // 当白实圈紧贴角色帽子/遮挡物导致 AI 判 None（非 Miss）时，若传统环几何高度确信实线且已精准套鱼，允许放行。
                if (h.ai_label == ReticleClass::None && p_ms < 0.25 && d_body_720 <= 26.0 &&
                    h.ring_cov >= 0.55 && h.ring_transitions <= 8) {
                    return true;
                }
                if (h.ai_label != ReticleClass::Solid && p_sol < 0.72) return false;
                // v037 实线框最小置信门槛（热更新可调，默认 0.58 拦截水波反光假实线）。
                const double min_solid_conf =
                    (prof.fast_damped_first_jump && h.ai_label == ReticleClass::Solid && p_ms < 0.38)
                        ? eff_v037_min_solid_conf
                        : std::max(0.55, eff_v037_min_solid_conf);
                if (eff_sol < min_solid_conf) return false;
                if (h.ai_label != ReticleClass::Solid && p_ms >= 0.40) return false;
                return true;
            }
            return (h.ring_cov >= 0.50) && (h.ring_transitions <= 10);
        };
        const bool reticle_solid_verified = is_verified_solid_reticle(bh);

        // 4.0 全时段自适应虚线防死磕门禁：
        // 当落点圈已逼近目标附近 (<=38px) 但持续显示虚线（木桥/石块/浅滩/非真鱼）达连续 4 帧或累计 5 帧，
        // 立刻果断撤竿并标记 dashed_aborted，杜绝原地画圈、偶发置信闪烁清零与死磕同一不可抛点。
        if (prof.strategy == CastStrategy::V040Adaptive) {
            const bool v040_dashed_near =
                (bh.state == BobberState::Miss) && !reticle_solid_verified && (d_body_720 <= 38.0) &&
                (!bh.ai_used || (bh.ai_label == ReticleClass::Miss && eff_p_solid_now < 0.25));
            v040_dashed_target_streak = v040_dashed_near ? (v040_dashed_target_streak + 1) : 0;
            if (v040_dashed_near) {
                ++v040_dashed_near_total;
            }
            if (v040_dashed_target_streak >= 4 || v040_dashed_near_total >= 5) {
                dashed_cancel_abort = true;
                res.dashed_aborted = true;
                detail::emit_info(ctx, "4.0 准星持续虚线（dist=" +
                                           std::to_string(static_cast<int>(std::lround(d_body_720))) +
                                           "px solid=" + std::to_string(static_cast<int>(std::lround(eff_p_solid_now * 100.0))) +
                                           "% streak=" + std::to_string(v040_dashed_target_streak) +
                                           " total=" + std::to_string(v040_dashed_near_total) +
                                           "），立刻撤竿并跳过该点");
                break;
            }
        }

        // 静止假鱼影（海底礁石/珊瑚/水草/空水误报）快速甄别：
        // - MobileRefined 保持 6 帧快取消；
        // - v034_classic 在 AI 明确连续 10 帧居中判虚线（p_solid<15%）时同样安全取消，杜绝空水误报盲抛或死等。
        if (prof.enable_static_rock_fast_miss) {
            const bool static_rock_miss =
                (bh.state == BobberState::Miss) && bh.ai_used && (d_body_720 <= 22.0) &&
                (fish_sp_720 < 14.0) && (eff_p_solid_now < 0.08);
            static_rock_miss_streak = static_rock_miss ? (static_rock_miss_streak + 1) : 0;
            const int static_rock_limit = prof.fast_damped_first_jump ? 8 : 6;
            if (static_rock_miss_streak >= static_rock_limit) {
                dashed_cancel_abort = true;
                res.dashed_aborted = true;
                detail::emit_info(ctx, "静止阴影中心持续无亮圈（dist=" +
                                           std::to_string(static_cast<int>(std::lround(d_body_720))) +
                                           "px solid=" + std::to_string(static_cast<int>(std::lround(eff_p_solid_now * 100.0))) +
                                           "%），判定海底礁石/水草误报并取消抛竿");
                break;
            }
            ai_dashed_center_streak = 0;
        } else {
            static_rock_miss_streak = 0;
            const bool ai_confirmed_dashed_center =
                bh.ai_used && !reticle_solid_verified && (d_body_720 <= 24.0) &&
                (fish_sp_720 < 14.0) && (bh.ai_label == ReticleClass::Miss) && (eff_p_solid_now < 0.15);
            ai_dashed_center_streak = ai_confirmed_dashed_center ? (ai_dashed_center_streak + 1) : 0;
            if (ai_dashed_center_streak >= 10) {
                dashed_cancel_abort = true;
                res.dashed_aborted = true;
                detail::emit_info(ctx, "准星居中持续为虚线框未转实线（dist=" +
                                           std::to_string(static_cast<int>(std::lround(d_body_720))) +
                                           "px solid=" + std::to_string(static_cast<int>(std::lround(eff_p_solid_now * 100.0))) +
                                           "%），判定鱼影误报并取消抛竿");
                break;
            }
        }

        // 深色鱼身上极窄几何实线兜底：
        // 严禁在 AI 判 Miss、p_solid 偏低或几何呈虚线断环时靠中心模板分 bh.score 绕过盲抛虚线框！
        const bool geom_strong_solid_ring = (bh.ring_cov >= 0.68) && (bh.ring_transitions <= 8);
        const bool ai_allows_geom_solid =
            bh.ai_used && (bh.ai_label != ReticleClass::Miss) &&
            (p_solid_now >= 0.55) && (p_solid_now > p_miss_now);
        const bool geom_obs_fresh =
            !has_live_fish_fn ||
            (ever_saw_real_fish && fish_miss_ticks < 6 && (now - last_real_fish_obs_t) <= 2.2);
        const bool geometric_candidate =
            !prof.verify_fish_before_release && (bh.state == BobberState::Miss) &&
            geom_strong_solid_ring && ai_allows_geom_solid && geom_obs_fresh &&
            (d_body_720 <= (prof.strict_geometric_candidate ? 18.0 : 20.0));
        miss_center_streak = geometric_candidate ? (miss_center_streak + 1) : 0;
        const bool geometric_hit = geometric_candidate && (miss_center_streak >= 2);
        if (geometric_hit) {
            detail::emit_info(ctx, "抛竿圈几何连续实线居中（dist=" +
                                       std::to_string(static_cast<int>(std::lround(d_body_720))) +
                                       "px cov=" + std::to_string(static_cast<int>(std::lround(bh.ring_cov * 100.0))) +
                                       "% solid=" + std::to_string(static_cast<int>(std::lround(p_solid_now * 100.0))) +
                                       "%），连续 2 帧确认松手抛竿");
            return finish_hit_cast(bh.center, std::move(cap.value));
        }
        if (bh.state == BobberState::Hit && reticle_solid_verified) {
            if (telem.first_hit_ms < 0.0) {
                telem.first_hit_ms = std::max(0.0, (ctx.clock->now_s() - telem.aim_started_s) * 1000.0);
            }
            // 一旦进入 Hit 态即关闭首段甩枪，后续走常规微调或落点复核。
            direct_pending = false;

            if (prof.verify_fish_before_release && live_fish_detect_fn) {
                const double v2_t0 = ctx.clock->now_s();
                // 上游 PR #229/#246 落点复核微调：保持按住 contact 0 重抓全视野无遮罩帧，
                // 校验 100px 内近邻鱼影（偏心 >=28px 最多柔和居中 1 次再复核）、40px 内亮圈遮挡豁免，
                // 或在鱼影游离至 100..210px / 实线闪灭时原地重锚继续瞄准。
                bool confirmed_verified_hit = false;
                bool relocated_target = false;
                bool stale_recheck_abort = false;
                Image verified_frame;
                Point verified_bobber = bh.center;
                Point anchor_bobber = bh.center;

                for (int verify_pass = 0; verify_pass < 2 && !ctx.should_stop(); ++verify_pass) {
                    ++telem.verify2_passes;
                    const double vcap_t0 = ctx.clock->now_s();
                    auto rcap = ctx.frames->capture();
                    const double vcap_dt_ms = std::max(0.0, (ctx.clock->now_s() - vcap_t0) * 1000.0);
                    telem.cap_ms += vcap_dt_ms;
                    ++telem.cap_calls;
                    if (auto* f = active_fishing_funnel(); f && vcap_dt_ms > 0.0) {
                        f->record_stage_ms(FunnelStage::Capture, vcap_dt_ms);
                    }
                    if (!rcap.ok()) {
                        capture_aborted = true;
                        break;
                    }
                    const ImageView rfv = rcap.value.view();
                    const double rnow = ctx.clock->now_s();
                    const BobberHit rbh = detect_bobber_now(rfv, anchor_bobber);
                    if (rbh.state == BobberState::Red) {
                        last_seen_state = BobberState::Red;
                        prev_bobber = rbh.center;
                        prev_bobber_scale = rbh.scale;
                        res.final_bobber = rbh.center;
                        last_sent_dx = 0.0;
                        last_sent_dy = 0.0;
                        clear_in_flight();
                        break;
                    }
                    if (rbh.state != BobberState::Hit || !is_verified_solid_reticle(rbh)) {
                        const Point ref_pt = (rbh.state == BobberState::Miss) ? rbh.center : anchor_bobber;
                        if (rbh.state == BobberState::Miss) {
                            prev_bobber = rbh.center;
                            prev_bobber_scale = rbh.scale;
                            res.final_bobber = rbh.center;
                            active_bobber_center = rbh.center;
                        }
                        const auto full_fishes = live_fish_detect_fn(rfv);
                        const FishShadow* relocated = nullptr;
                        double best_rel_d = kCastTargetSnapRadius720 * s + 1.0;
                        for (const auto& f : full_fishes) {
                            const double d = std::hypot(static_cast<double>(f.cx - ref_pt.x),
                                                        static_cast<double>(f.cy - ref_pt.y));
                            if (d <= kCastTargetSnapRadius720 * s && d < best_rel_d) {
                                best_rel_d = d;
                                relocated = &f;
                            }
                        }
                        if (relocated != nullptr) {
                            tracker.reset(rnow, static_cast<double>(relocated->cx), static_cast<double>(relocated->cy), s);
                            res.final_fish = Point{relocated->cx, relocated->cy};
                            cur_fx = static_cast<double>(relocated->cx);
                            cur_fy = static_cast<double>(relocated->cy);
                            aim_tx = std::clamp(cur_fx, static_cast<double>(safe_x0), static_cast<double>(safe_x1));
                            aim_ty = std::clamp(cur_fy, static_cast<double>(safe_y0), static_cast<double>(safe_y1));
                            fish_miss_ticks = 0;
                            last_sync_saw_fish = true;
                            ever_saw_real_fish = true;
                            last_real_fish_obs_t = rnow;
                            last_fish_sync_t = rnow;
                            recheck_center_nudge_count = 0;
                            relocated_target = true;
                        }
                        last_sent_dx = 0.0;
                        last_sent_dy = 0.0;
                        break;
                    }

                    const double drift_720 = std::hypot(static_cast<double>(rbh.center.x - anchor_bobber.x),
                                                        static_cast<double>(rbh.center.y - anchor_bobber.y)) / s;
                    anchor_bobber = rbh.center;
                    active_bobber_center = rbh.center;
                    prev_bobber = rbh.center;
                    prev_bobber_scale = rbh.scale;
                    res.final_bobber = rbh.center;

                    const auto full_fishes = live_fish_detect_fn(rfv);
                    const FishShadow* nearby = nullptr;
                    double nearby_d_720 = kCastVerifyRadius720 + 1.0;
                    const FishShadow* relocated = nullptr;
                    double relocated_d_720 = kCastTargetSnapRadius720 + 1.0;
                    for (const auto& f : full_fishes) {
                        const double d_720 = std::hypot(static_cast<double>(f.cx - rbh.center.x),
                                                        static_cast<double>(f.cy - rbh.center.y)) / s;
                        if (d_720 <= kCastVerifyRadius720 && d_720 < nearby_d_720) {
                            nearby_d_720 = d_720;
                            nearby = &f;
                        } else if (d_720 > kCastVerifyRadius720 && d_720 <= kCastTargetSnapRadius720 &&
                                   d_720 < relocated_d_720) {
                            relocated_d_720 = d_720;
                            relocated = &f;
                        }
                    }

                    if (nearby != nullptr) {
                        if (prof.predictive_lead) {
                            tracker.observe(rnow, static_cast<double>(nearby->cx), static_cast<double>(nearby->cy), s);
                            (void)kalman_tracker.update(rnow, {*nearby}, s);
                        } else {
                            tracker.reset(rnow, static_cast<double>(nearby->cx), static_cast<double>(nearby->cy), s);
                        }
                        res.final_fish = Point{nearby->cx, nearby->cy};
                        fish_miss_ticks = 0;
                        last_sync_saw_fish = true;
                        ever_saw_real_fish = true;
                        last_real_fish_obs_t = rnow;
                        last_fish_sync_t = rnow;

                        const double post_det_now = ctx.clock->now_s();
                        const double det_elapsed = std::clamp(post_det_now - rnow, 0.0, 0.20);
                        const double v_sp_720 = prof.predictive_lead ? (tracker.speed() / s) : 0.0;
                        double target_cx = static_cast<double>(nearby->cx);
                        double target_cy = static_cast<double>(nearby->cy);
                        double pred_d_720 = nearby_d_720;
                        if (prof.predictive_lead && v_sp_720 >= 12.0) {
                            const double lead_t = det_elapsed + 0.12;
                            double lx = (tracker.vx() / s) * lead_t;
                            double ly = (tracker.vy() / s) * lead_t;
                            const double lmag = std::hypot(lx, ly);
                            if (lmag > 28.0) {
                                lx *= (28.0 / lmag);
                                ly *= (28.0 / lmag);
                            }
                            target_cx += lx * s;
                            target_cy += ly * s;
                            pred_d_720 = std::hypot(
                                static_cast<double>(rbh.center.x) - target_cx,
                                static_cast<double>(rbh.center.y) - target_cy) / s;
                        }

                        const double remain_s = timeout_s - (post_det_now - started);
                        const double eff_offset_720 = std::max(nearby_d_720, pred_d_720);
                        const bool is_adaptive_v2 =
                            (prof.strategy == CastStrategy::AdaptiveFlick ||
                             prof.strategy == CastStrategy::IndependentReticle);
                        bool do_center_nudge = false;
                        double center_base_frac = kCastCenterMaxFrac;
                        double center_max_step_720 = kCastCenterMaxStepPx720;
                        double center_nudge_sleep_s = kCastCenterNudgeSleepS;
                        if (is_adaptive_v2) {
                            const ReleaseSafetyGateDecision gate = evaluate_release_safety_gate(ReleaseSafetyGateInput{
                                .has_fish = true,
                                .solid_line_stable = true,
                                .offset_720 = eff_offset_720,
                                .clamped_at_edge = (edge_clamp_streak > 0),
                                .in_direct_or_predict_tier = (prof.strategy == CastStrategy::IndependentReticle),
                                .tracked_target = ever_saw_real_fish,
                                .recenter_count = recheck_center_nudge_count,
                                .min_offset_720 = resolve_recenter_min_offset_720(prof.strategy, recheck_center_nudge_count),
                                .has_time_budget = (remain_s > kCastCenterMinRemainS),
                            });
                            if (gate.action == ReleaseSafetyAction::Recenter) {
                                do_center_nudge = true;
                                center_base_frac = (recheck_center_nudge_count >= 1) ? 0.70 : prof.solid_nudge_frac;
                                center_max_step_720 = prof.solid_nudge_cap_px_720;
                                center_nudge_sleep_s = prof.solid_nudge_sleep_s;
                            } else if (gate.action == ReleaseSafetyAction::ContinueAimOrCancel) {
                                detail::emit_info(ctx, "落点复核偏心 " +
                                                           std::to_string(static_cast<int>(std::lround(eff_offset_720))) +
                                                           "px >= 40px 安全门禁，拦截直接松手继续闭环瞄准");
                                continue;
                            }
                        } else if (recheck_center_nudge_count == 0 && eff_offset_720 >= kCastCenterMinOffset720 &&
                                   remain_s > kCastCenterMinRemainS) {
                            do_center_nudge = true;
                        }
                        if (do_center_nudge) {
                            ++recheck_center_nudge_count;
                            const double edge_dx_720 = (target_cx - static_cast<double>(rbh.center.x)) / s;
                            const double edge_dy_720 = (target_cy - static_cast<double>(rbh.center.y)) / s;
                            const double edge_dist_720 = std::max(1e-3, std::hypot(edge_dx_720, edge_dy_720));
                            const double step_frac = std::min(center_base_frac, center_max_step_720 / edge_dist_720);
                            const double safe_kx = std::max(1.0, g_reticle_aim_calib.live_kx());
                            const double safe_ky = std::max(1.0, g_reticle_aim_calib.live_ky());
                            const AntiWindupStickStep aw_step = compute_reticle_anti_windup_step(
                                stick_x, stick_y,
                                edge_dx_720 * step_frac, edge_dy_720 * step_frac,
                                1.0 / safe_kx, 1.0 / safe_ky,
                                center_max_step_720, kMaxStickRadius720);
                            if (std::hypot(aw_step.delta_sx, aw_step.delta_sy) >= 1.5) {
                                const int nax = std::clamp(
                                    static_cast<int>(std::lround(cast_pt.x + aw_step.next_sx * s)), safe_x0, safe_x1);
                                const int nay = std::clamp(
                                    static_cast<int>(std::lround(cast_pt.y + aw_step.next_sy * s)), safe_y0, safe_y1);
                                const bool moved = (!authorize_release || !ctx.should_stop()) &&
                                                   ctx.touch->move(0, nax, nay);
                                if (moved) {
                                    g_reticle_aim_calib.record_trial_motion(/*is_direct=*/false, /*is_probing=*/false, /*is_retry=*/false);
                                    last_sent_dx = static_cast<double>(nax - cur_ax) / s;
                                    last_sent_dy = static_cast<double>(nay - cur_ay) / s;
                                    push_in_flight(last_sent_dx, last_sent_dy, rnow);
                                    stick_x = static_cast<double>(nax - cast_pt.x) / s;
                                    stick_y = static_cast<double>(nay - cast_pt.y) / s;
                                    cur_ax = nax;
                                    cur_ay = nay;
                                    detail::emit_info(ctx, "落点复核检出偏心 " +
                                                               std::to_string(static_cast<int>(std::lround(nearby_d_720))) +
                                                               "px，执行第 " + std::to_string(recheck_center_nudge_count) +
                                                               " 次柔和居中后重核");
                                    ctx.clock->sleep_s(center_nudge_sleep_s);
                                    continue;
                                }
                                last_sent_dx = 0.0;
                                last_sent_dy = 0.0;
                            }
                        }
                        verified_bobber = rbh.center;
                        verified_frame = std::move(rcap.value);
                        confirmed_verified_hit = true;
                        break;
                    }

                    if (relocated != nullptr) {
                        v037_occluded_reject_streak = 0;
                        if (prof.predictive_lead) {
                            const auto [epx, epy] = tracker.predict_position(rnow, s);
                            if (std::hypot(static_cast<double>(relocated->cx) - epx,
                                           static_cast<double>(relocated->cy) - epy) <= 72.0 * s) {
                                tracker.observe(rnow, static_cast<double>(relocated->cx), static_cast<double>(relocated->cy), s);
                            } else {
                                tracker.reset(rnow, static_cast<double>(relocated->cx), static_cast<double>(relocated->cy), s);
                            }
                            (void)kalman_tracker.update(rnow, {*relocated}, s);
                            const auto [pfx, pfy] = tracker.predict_position(rnow, s);
                            cur_fx = pfx;
                            cur_fy = pfy;
                            const auto [pax, pay] = tracker.predict_intercept(
                                rnow, active_bobber_center, s, intercept_reticle_speed_720);
                            aim_tx = std::clamp(pax, static_cast<double>(safe_x0), static_cast<double>(safe_x1));
                            aim_ty = std::clamp(pay, static_cast<double>(safe_y0), static_cast<double>(safe_y1));
                        } else {
                            tracker.reset(rnow, static_cast<double>(relocated->cx), static_cast<double>(relocated->cy), s);
                            cur_fx = static_cast<double>(relocated->cx);
                            cur_fy = static_cast<double>(relocated->cy);
                            aim_tx = std::clamp(cur_fx, static_cast<double>(safe_x0), static_cast<double>(safe_x1));
                            aim_ty = std::clamp(cur_fy, static_cast<double>(safe_y0), static_cast<double>(safe_y1));
                        }
                        res.final_fish = Point{relocated->cx, relocated->cy};
                        fish_miss_ticks = 0;
                        last_sync_saw_fish = true;
                        ever_saw_real_fish = true;
                        last_real_fish_obs_t = rnow;
                        last_fish_sync_t = rnow;
                        last_sent_dx = 0.0;
                        last_sent_dy = 0.0;
                        recheck_center_nudge_count = 0;
                        relocated_target = true;
                        detail::emit_info(ctx, "落点复核发现鱼影已游离至 " +
                                                   std::to_string(static_cast<int>(std::lround(relocated_d_720))) +
                                                   "px，保持按竿原地重锚重瞄");
                        break;
                    }

                    // 亮圈遮挡鱼影豁免：无 210px 内游离鱼影、落点漂移 <= 40px、按下后确实见过鱼影且观测未陈旧时允许放行。
                    const bool obs_fresh = ever_saw_real_fish && ((rnow - last_real_fish_obs_t) <= 3.0);
                    if (drift_720 <= kCastRecheckDrift720 && obs_fresh) {
                        verified_bobber = rbh.center;
                        verified_frame = std::move(rcap.value);
                        confirmed_verified_hit = true;
                        detail::emit_info(ctx, "落点复核白圈遮挡鱼影（drift=" +
                                                   std::to_string(static_cast<int>(std::lround(drift_720))) +
                                                   "px），确认豁免松手抛竿");
                        break;
                    }

                    if (strict_hit && !obs_fresh) {
                        stale_recheck_abort = true;
                        detail::emit_info(ctx, "落点复核期间鱼影缺失超过 3 秒，放弃本次陈旧亮圈并取消抛竿");
                        break;
                    }
                    last_sent_dx = 0.0;
                    last_sent_dy = 0.0;
                    break;
                }

                telem.verify2_ms += std::max(0.0, (ctx.clock->now_s() - v2_t0) * 1000.0);
                if (relocated_target) {
                    ++telem.verify2_relocates;
                }
                if (capture_aborted || stale_recheck_abort) {
                    break;
                }
                if (confirmed_verified_hit) {
                    return finish_hit_cast(verified_bobber, std::move(verified_frame), /*already_verified=*/true);
                }
                hit_confirm_streak = 0;
                hit_refine_started_s = -1.0;
                hit_refine_ticks = 0;
                if (!relocated_target) {
                    ctx.clock->sleep_s(0.05);
                    continue;
                }
                // relocated_target=true 时不松手，直接落入下方摇杆追踪立刻推向新锚点。
            } else if (prof.fast_damped_first_jump && live_fish_detect_fn) {
                if (v037_verify_cooldown_frames > 0) {
                    // r90: 冷却期间绝不掉入非 v037 的 else 分支强抛，直接落入下方摇杆追踪拉近鱼心！
                } else {
                const double v2_t0 = ctx.clock->now_s();
                // v037 极速二次判定 + 主动收心微调（借鉴 PC PR #707 全比例收心并结合本竿增益）：
                // 保持按住 contact 0 重抓复核帧，拦截单帧假实线（S4）与逃逸（S6）；若偏心 >=18px 则全比例快速收心再复核。
                bool confirmed_v037_hit = false;
                bool relocated_v037 = false;
                bool stale_v037_abort = false;
                int v037_nudges = 0;
                int v037_nudge_waits = 0;
                int v037_solid_confirm_streak = 0;
                Image verified_frame;
                Point verified_bobber = bh.center;
                Point anchor_bobber = bh.center;

                for (int verify_pass = 0; verify_pass < 4 && !ctx.should_stop(); ++verify_pass) {
                    ++telem.verify2_passes;
                    const double vcap_t0 = ctx.clock->now_s();
                    auto rcap = ctx.frames->capture();
                    const double vcap_dt_ms = std::max(0.0, (ctx.clock->now_s() - vcap_t0) * 1000.0);
                    telem.cap_ms += vcap_dt_ms;
                    ++telem.cap_calls;
                    if (auto* f = active_fishing_funnel(); f && vcap_dt_ms > 0.0) {
                        f->record_stage_ms(FunnelStage::Capture, vcap_dt_ms);
                    }
                    if (!rcap.ok()) {
                        capture_aborted = true;
                        break;
                    }
                    const ImageView rfv = rcap.value.view();
                    const double rnow = ctx.clock->now_s();
                    const BobberHit rbh = detect_bobber_now(rfv, anchor_bobber);
                    if (rbh.state == BobberState::Red) {
                        last_seen_state = BobberState::Red;
                        prev_bobber = rbh.center;
                        prev_bobber_scale = rbh.scale;
                        res.final_bobber = rbh.center;
                        last_sent_dx = 0.0;
                        last_sent_dy = 0.0;
                        clear_in_flight();
                        break;
                    }
                    if (rbh.state != BobberState::Hit || !is_verified_solid_reticle(rbh)) {
                        const Point ref_pt = (rbh.state == BobberState::Miss) ? rbh.center : anchor_bobber;
                        if (rbh.state == BobberState::Miss) {
                            prev_bobber = rbh.center;
                            prev_bobber_scale = rbh.scale;
                            res.final_bobber = rbh.center;
                            active_bobber_center = rbh.center;
                        }
                        const auto full_fishes = live_fish_detect_fn(rfv);
                        const FishShadow* relocated = nullptr;
                        double best_rel_d = kCastTargetSnapRadius720 * s + 1.0;
                        for (const auto& f : full_fishes) {
                            const double d = std::hypot(static_cast<double>(f.cx - ref_pt.x),
                                                        static_cast<double>(f.cy - ref_pt.y));
                            if (d <= kCastTargetSnapRadius720 * s && d < best_rel_d) {
                                best_rel_d = d;
                                relocated = &f;
                            }
                        }
                        if (relocated != nullptr) {
                            if (prof.predictive_lead) {
                                const auto [epx, epy] = tracker.predict_position(rnow, s);
                                if (std::hypot(static_cast<double>(relocated->cx) - epx,
                                               static_cast<double>(relocated->cy) - epy) <= 72.0 * s) {
                                    tracker.observe(rnow, static_cast<double>(relocated->cx), static_cast<double>(relocated->cy), s);
                                } else {
                                    tracker.reset(rnow, static_cast<double>(relocated->cx), static_cast<double>(relocated->cy), s);
                                }
                                (void)kalman_tracker.update(rnow, {*relocated}, s);
                                const auto [pfx, pfy] = tracker.predict_position(rnow, s);
                                cur_fx = pfx;
                                cur_fy = pfy;
                                const auto [pax, pay] = tracker.predict_intercept(
                                    rnow, active_bobber_center, s, intercept_reticle_speed_720);
                                aim_tx = std::clamp(pax, static_cast<double>(safe_x0), static_cast<double>(safe_x1));
                                aim_ty = std::clamp(pay, static_cast<double>(safe_y0), static_cast<double>(safe_y1));
                            } else {
                                tracker.reset(rnow, static_cast<double>(relocated->cx), static_cast<double>(relocated->cy), s);
                                cur_fx = static_cast<double>(relocated->cx);
                                cur_fy = static_cast<double>(relocated->cy);
                                aim_tx = std::clamp(cur_fx, static_cast<double>(safe_x0), static_cast<double>(safe_x1));
                                aim_ty = std::clamp(cur_fy, static_cast<double>(safe_y0), static_cast<double>(safe_y1));
                            }
                            res.final_fish = Point{relocated->cx, relocated->cy};
                            fish_miss_ticks = 0;
                            last_sync_saw_fish = true;
                            ever_saw_real_fish = true;
                            last_real_fish_obs_t = rnow;
                            last_fish_sync_t = rnow;
                            if (best_rel_d > 55.0 * s) {
                                // 鱼影逃逸至远端：重置首跳标志以立刻用已标定增益一步跃迁追击。
                                fast_jump_done = false;
                                clear_in_flight();
                            }
                            relocated_v037 = true;
                        }
                        last_sent_dx = 0.0;
                        last_sent_dy = 0.0;
                        break;
                    }

                    const double drift_720 = std::hypot(static_cast<double>(rbh.center.x - anchor_bobber.x),
                                                        static_cast<double>(rbh.center.y - anchor_bobber.y)) / s;
                    if (v037_nudges > 0 && drift_720 >= 4.0) {
                        clear_in_flight();
                    }
                    anchor_bobber = rbh.center;
                    active_bobber_center = rbh.center;
                    prev_bobber = rbh.center;
                    prev_bobber_scale = rbh.scale;
                    res.final_bobber = rbh.center;

                    const auto [r_pred_fx, r_pred_fy] = prof.predictive_lead
                        ? tracker.predict_position(rnow, s)
                        : std::make_pair(cur_fx, cur_fy);
                    const double r_fish_sp_720 = prof.predictive_lead ? (tracker.speed() / s) : 0.0;

                    // Round 20/25/r88 抛竿判定加速：仅当无在途推杆（或已落地 >= settle_s）、浮标已停稳
                    // (drift <= release_max_drift)、已测速且确认慢速/静止鱼影 (<15px/s) 居中 (<16px) 时跳过重复检鱼直抛。
                    const bool v037_inflight_settled =
                        in_flight_moves.empty() || ((rnow - in_flight_moves.back().ts) >= eff_v037_nudge_settle_s);
                    if (verify_pass == 0 && v037_inflight_settled && drift_720 <= eff_v037_release_max_drift_720 &&
                        ever_saw_real_fish && last_sync_saw_fish &&
                        (rnow - last_real_fish_obs_t) <= 0.25 &&
                        (!prof.predictive_lead || tracker.observation_count() >= 2) &&
                        r_fish_sp_720 < 15.0) {
                        const double cur_d_720 = std::hypot(
                            static_cast<double>(rbh.center.x) - r_pred_fx,
                            static_cast<double>(rbh.center.y) - r_pred_fy) / s;
                        if (cur_d_720 < std::min(16.0, eff_v037_release_max_dist_720)) {
                            verified_bobber = rbh.center;
                            verified_frame = std::move(rcap.value);
                            confirmed_v037_hit = true;
                            break;
                        }
                    }

                    // 优先复用局部裁窗检鱼提速，无近邻命中时再回退全海面检鱼以捕获惊鱼逃逸。
                    const double vfish_t0 = ctx.clock->now_s();
                    std::vector<FishShadow> full_fishes;
                    if (local_fish_detect_fn) {
                        const int crop_half = std::max(120, static_cast<int>(std::lround(150.0 * s)));
                        const int cx0 = std::clamp(rbh.center.x - crop_half, 0, std::max(0, rfv.width() - 1));
                        const int cy0 = std::clamp(rbh.center.y - crop_half, 0, std::max(0, rfv.height() - 1));
                        const int cx1 = std::clamp(rbh.center.x + crop_half, cx0 + 1, rfv.width());
                        const int cy1 = std::clamp(rbh.center.y + crop_half, cy0 + 1, rfv.height());
                        full_fishes = local_fish_detect_fn(rfv, Rect{cx0, cy0, cx1 - cx0, cy1 - cy0});
                    }
                    if (full_fishes.empty()) {
                        full_fishes = live_fish_detect_fn(rfv);
                    }
                    const double vfish_dt_ms = std::max(0.0, (ctx.clock->now_s() - vfish_t0) * 1000.0);
                    telem.fish_ms += vfish_dt_ms;
                    ++telem.fish_calls;
                    if (auto* f = active_fishing_funnel(); f && vfish_dt_ms > 0.0) {
                        f->record_stage_ms(FunnelStage::Recognition, vfish_dt_ms);
                    }
                    const FishShadow* nearby = nullptr;
                    double nearby_d_720 = kCastVerifyRadius720 + 1.0;
                    const FishShadow* relocated = nullptr;
                    double relocated_d_720 = kCastTargetSnapRadius720 + 1.0;
                    for (const auto& f : full_fishes) {
                        const double d_720 = std::hypot(static_cast<double>(f.cx - rbh.center.x),
                                                        static_cast<double>(f.cy - rbh.center.y)) / s;
                        if (d_720 <= kCastVerifyRadius720 && d_720 < nearby_d_720) {
                            nearby_d_720 = d_720;
                            nearby = &f;
                        } else if (d_720 > kCastVerifyRadius720 && d_720 <= kCastTargetSnapRadius720 &&
                                   d_720 < relocated_d_720) {
                            relocated_d_720 = d_720;
                            relocated = &f;
                        }
                    }

                    if (nearby != nullptr) {
                        v037_occluded_reject_streak = 0;
                        // r92: 同鱼关联防跳变（<=72px 才更新速度，超过 72px 视为双鱼切换/头尾跳变重置速度，杜绝 ±180px/s 伪速度乒乓）。
                        if (prof.predictive_lead) {
                            const auto [epx, epy] = tracker.predict_position(rnow, s);
                            if (std::hypot(static_cast<double>(nearby->cx) - epx,
                                           static_cast<double>(nearby->cy) - epy) <= 72.0 * s) {
                                tracker.observe(rnow, static_cast<double>(nearby->cx), static_cast<double>(nearby->cy), s);
                            } else {
                                tracker.reset(rnow, static_cast<double>(nearby->cx), static_cast<double>(nearby->cy), s);
                            }
                            (void)kalman_tracker.update(rnow, {*nearby}, s);
                        } else {
                            tracker.observe(rnow, static_cast<double>(nearby->cx), static_cast<double>(nearby->cy), s);
                        }
                        res.final_fish = Point{nearby->cx, nearby->cy};
                        fish_miss_ticks = 0;
                        last_sync_saw_fish = true;
                        ever_saw_real_fish = true;
                        last_real_fish_obs_t = rnow;
                        last_fish_sync_t = rnow;

                        const double post_det_now = ctx.clock->now_s();
                        const double det_elapsed = std::clamp(post_det_now - rnow, 0.0, 0.20);
                        const double remain_s = timeout_s - (post_det_now - started);
                        const double v_sp_720 = tracker.speed() / s;
                        // r92/r93: 伪速度熔断（真海鱼正常游速 <=145px/s；>145px/s 通常是多鱼/头尾框跳变伪速度，关闭提前量防推飞）。
                        const bool valid_lead_speed = prof.predictive_lead && (v_sp_720 >= 12.0) && (v_sp_720 <= 145.0);
                        double pred_d_720 = nearby_d_720;
                        if (valid_lead_speed) {
                            const double release_lead_s = det_elapsed + 0.12;
                            double rlx = (tracker.vx() / s) * release_lead_s;
                            double rly = (tracker.vy() / s) * release_lead_s;
                            const double rlmag = std::hypot(rlx, rly);
                            if (rlmag > 28.0) {
                                rlx *= (28.0 / rlmag);
                                rly *= (28.0 / rlmag);
                            }
                            const double pfx = static_cast<double>(nearby->cx) + rlx * s;
                            const double pfy = static_cast<double>(nearby->cy) + rly * s;
                            pred_d_720 = std::hypot(
                                static_cast<double>(rbh.center.x) - pfx,
                                static_cast<double>(rbh.center.y) - pfy) / s;
                        }
                        // r100/r115: 实心命中即稳停直抛 + 轻阻尼防甩飞：
                        // 1) 静态/慢速鱼实心命中且 <= 18px（或已收心/重锚 <= 36px）直接松手；
                        // 2) r115 高置信实心命中快速通道：实心标定 >= 0.84 且 <= 46px 且浮标停稳时直接松手，避免因 core_release_r 过严强行微调后取消；
                        // 3) 超出阈值才柔和微调：步幅封顶 32px（原 75px）、阻尼 0.78、kx/ky 钳制 [0.75/0.60, 1.35]，彻底杜绝往左上甩飞！
                        const bool pseudo_speed = (v_sp_720 > 145.0);
                        const bool dynamic_or_reloc = pseudo_speed || (telem.verify2_relocates > 0) || (v037_nudges >= 1 && v_sp_720 >= 20.0);
                        const double core_release_r_720 = (telem.verify2_relocates > 0)
                            ? eff_v037_release_max_dist_720
                            : (dynamic_or_reloc ? 36.0 : 18.0);
                        const bool high_conf_solid_fast_release =
                            (v037_nudges >= 1 || remain_s < 0.85) &&
                            (rbh.state == BobberState::Hit) &&
                            is_verified_solid_reticle(rbh) &&
                            (!rbh.ai_used || rbh.ai_confidence >= 0.84) &&
                            (nearby_d_720 <= 46.0) &&
                            (drift_720 <= eff_v037_release_max_drift_720);
                        // 实心圈一旦被 reticle_cls_int8 确认亮起且浮标已停稳（drift <= max_drift），
                        // 不论 V040Adaptive 还是 V037Fast（白线鱼塘策略），直接锁死松手，
                        // 既杜绝飞行中抢放空竿，又禁止实心亮起后继续向鱼心微调把实心圈顶出抛竿半径触发红球/clamped 误撤。
                        const bool v040_ai_solid_lock =
                            (prof.strategy == CastStrategy::V040Adaptive ||
                             prof.strategy == CastStrategy::V037FastPrecise ||
                             prof.strategy == CastStrategy::AdaptiveFlick) &&
                            rbh.ai_used &&
                            (rbh.ai_label == ReticleClass::Solid) &&
                            (drift_720 <= eff_v037_release_max_drift_720) &&
                            ((rbh.ai_confidence >= 0.88 && nearby_d_720 <= 125.0) ||
                             (rbh.ai_confidence >= 0.78 && nearby_d_720 <= 85.0) ||
                             (rbh.ai_confidence >= 0.68 && nearby_d_720 <= 62.0));
                        const bool solid_core_ready =
                            high_conf_solid_fast_release ||
                            v040_ai_solid_lock ||
                            ((nearby_d_720 <= core_release_r_720) &&
                             (!valid_lead_speed || v_sp_720 < 18.0 || dynamic_or_reloc) &&
                             (!rbh.ai_used || rbh.ai_confidence >= 0.65));
                        const double nudge_thresh_720 = (valid_lead_speed && v_sp_720 >= 18.0) ? 16.0 : 18.0;
                        const double max_off_720 = (valid_lead_speed && v_sp_720 >= 18.0)
                            ? std::max(nearby_d_720, pred_d_720)
                            : nearby_d_720;
                        const bool need_nudge = !solid_core_ready && (max_off_720 >= nudge_thresh_720);
                        const int max_v037_nudges =
                            ((prof.strategy == CastStrategy::V040Adaptive && rbh.ai_used && rbh.ai_label == ReticleClass::Solid) ||
                             (rbh.ai_used && dynamic_or_reloc && nearby_d_720 <= eff_v037_release_max_dist_720)) ? 1 : 2;
                        if (need_nudge && remain_s > 0.22) {
                            // 若上一拍刚发出的收心指令仍在管线在途，先等其落地（最多 4 拍 / settle_s）再决定是否补推，杜绝叠推过冲。
                            if (v037_nudges > 0 && drift_720 < 4.0 && v037_nudge_waits < 4 &&
                                !in_flight_moves.empty() && (post_det_now - in_flight_moves.back().ts) <= eff_v037_nudge_settle_s) {
                                ++v037_nudge_waits;
                                ctx.clock->sleep_s(0.035);
                                continue;
                            }
                            if (v037_nudges < max_v037_nudges) {
                                ++v037_nudges;
                                double target_cx = static_cast<double>(nearby->cx);
                                double target_cy = static_cast<double>(nearby->cy);
                                // 仅对真实平滑游动鱼 (18..110px/s) 施加温和前瞻（上限 16px），杜绝头尾跳变把杆甩飞。
                                if (valid_lead_speed && v_sp_720 >= 18.0 && v_sp_720 <= 110.0) {
                                    const double lead_t = det_elapsed + 0.12;
                                    double lx = (tracker.vx() / s) * lead_t;
                                    double ly = (tracker.vy() / s) * lead_t;
                                    const double lmag = std::hypot(lx, ly);
                                    if (lmag > 16.0) {
                                        lx *= (16.0 / lmag);
                                        ly *= (16.0 / lmag);
                                    }
                                    target_cx += lx * s;
                                    target_cy += ly * s;
                                }
                                const double edge_dx_720 = (target_cx - static_cast<double>(rbh.center.x)) / s;
                                const double edge_dy_720 = (target_cy - static_cast<double>(rbh.center.y)) / s;
                                const double edge_dist_720 = std::hypot(edge_dx_720, edge_dy_720);
                                const double max_step_720 = 32.0;
                                const double nudge_gain = 0.78;
                                const double step_frac = (edge_dist_720 > 1e-3)
                                    ? std::min(nudge_gain, max_step_720 / edge_dist_720)
                                    : nudge_gain;
                                const double safe_kx = std::clamp(active_kx(), 0.75, 1.35);
                                const double safe_ky = std::clamp(active_ky(), 0.60, 1.35);
                                const AntiWindupStickStep aw_step = compute_reticle_anti_windup_step(
                                    stick_x, stick_y,
                                    edge_dx_720 * step_frac, edge_dy_720 * step_frac,
                                    1.0 / safe_kx, 1.0 / safe_ky,
                                    max_step_720, kMaxStickRadius720);
                                if (std::hypot(aw_step.delta_sx, aw_step.delta_sy) >= 1.5) {
                                    const int nax = std::clamp(
                                        static_cast<int>(std::lround(cast_pt.x + aw_step.next_sx * s)), safe_x0, safe_x1);
                                    const int nay = std::clamp(
                                        static_cast<int>(std::lround(cast_pt.y + aw_step.next_sy * s)), safe_y0, safe_y1);
                                    const bool moved = (!authorize_release || !ctx.should_stop()) &&
                                                       ctx.touch->move(0, nax, nay);
                                    if (moved) {
                                        last_sent_dx = static_cast<double>(nax - cur_ax) / s;
                                        last_sent_dy = static_cast<double>(nay - cur_ay) / s;
                                        push_in_flight(last_sent_dx, last_sent_dy, ctx.clock->now_s());
                                        stick_x = static_cast<double>(nax - cast_pt.x) / s;
                                        stick_y = static_cast<double>(nay - cast_pt.y) / s;
                                        cur_ax = nax;
                                        cur_ay = nay;
                                        ctx.clock->sleep_s(0.045);
                                        continue;
                                    }
                                    last_sent_dx = 0.0;
                                    last_sent_dy = 0.0;
                                }
                            } else if (nearby_d_720 > eff_v037_release_max_dist_720) {
                                // r91/r113: 2 次收心后若白圈高置信实线(>=0.80)且稳停在 70px 内（大鱼头-体心偏距或高速游鱼），直接放竿；
                                // 否则最多重试 1 次外层重锚即快撤，杜绝死循环与大鱼误撤，同时仍严禁 >70px 盲甩。
                                const bool inflight_settled =
                                    in_flight_moves.empty() ||
                                    ((post_det_now - in_flight_moves.back().ts) >= eff_v037_nudge_settle_s);
                                if ((nearby_d_720 <= 70.0 && rbh.ai_confidence >= 0.80) ||
                                    (telem.verify2_relocates >= 1 && nearby_d_720 <= 66.0 && rbh.ai_confidence >= 0.76)) {
                                    if (inflight_settled && drift_720 <= eff_v037_release_max_drift_720) {
                                        verified_bobber = rbh.center;
                                        verified_frame = std::move(rcap.value);
                                        confirmed_v037_hit = true;
                                        break;
                                    }
                                }
                                ++v037_far_release_rejects;
                                if (remain_s <= 0.25 || v037_far_release_rejects >= 2) {
                                    stale_v037_abort = true;
                                    break;
                                }
                                const auto [pfx, pfy] = tracker.predict_position(post_det_now, s);
                                cur_fx = pfx;
                                cur_fy = pfy;
                                const auto [pax, pay] = valid_lead_speed
                                    ? tracker.predict_intercept(post_det_now, rbh.center, s, intercept_reticle_speed_720)
                                    : std::make_pair(pfx, pfy);
                                aim_tx = std::clamp(pax, static_cast<double>(safe_x0), static_cast<double>(safe_x1));
                                aim_ty = std::clamp(pay, static_cast<double>(safe_y0), static_cast<double>(safe_y1));
                                clear_in_flight();
                                last_sent_dx = 0.0;
                                last_sent_dy = 0.0;
                                v037_verify_cooldown_frames = 1;
                                relocated_v037 = true;
                                break;
                            }
                        }
                        // r88/r89 松手刹车：刚推完收心且在途指令尚未落地或浮标仍在高速滑行时，再等 1 拍停稳再松手，严禁半空抬指甩偏。
                        const bool pending_nudge_inflight =
                            (v037_nudges > 0) && !in_flight_moves.empty() &&
                            ((post_det_now - in_flight_moves.back().ts) < eff_v037_nudge_settle_s);
                        if ((pending_nudge_inflight || drift_720 > eff_v037_release_max_drift_720) &&
                            verify_pass < 3 && remain_s > 0.20) {
                            v037_solid_confirm_streak = 0;
                            ctx.clock->sleep_s(0.035);
                            continue;
                        }
                        // 实心亮圈松手稳定门：高速游动鱼 (|v|>80px/s) 或直达首跳后的首帧实线必须连续 2 帧确认实心亮圈未掉线再松手，
                        // 期间冻结微调，确保抬指瞬间实心圈稳亮，杜绝擦边甩脱造成的 0 碰钩空竿。
                        ++v037_solid_confirm_streak;
                        const bool need_two_frame_solid_confirm =
                            (v_sp_720 > 80.0) || (fast_jump_done && verify_pass == 0);
                        if (need_two_frame_solid_confirm && v037_solid_confirm_streak < 2 &&
                            verify_pass < 3 && remain_s > 0.20) {
                            ctx.clock->sleep_s(0.035);
                            continue;
                        }
                        if (nearby_d_720 > eff_v037_release_max_dist_720) {
                            if ((v040_ai_solid_lock ||
                                 (v037_nudges >= 2 && nearby_d_720 <= 70.0 && rbh.ai_confidence >= 0.80)) &&
                                !pending_nudge_inflight && drift_720 <= eff_v037_release_max_drift_720) {
                                verified_bobber = rbh.center;
                                verified_frame = std::move(rcap.value);
                                confirmed_v037_hit = true;
                                break;
                            }
                            ++v037_far_release_rejects;
                            if (remain_s <= 0.25 || v037_far_release_rejects >= 2) {
                                stale_v037_abort = true;
                                break;
                            }
                            clear_in_flight();
                            last_sent_dx = 0.0;
                            last_sent_dy = 0.0;
                            v037_verify_cooldown_frames = 1;
                            relocated_v037 = true;
                            break;
                        }
                        verified_bobber = rbh.center;
                        verified_frame = std::move(rcap.value);
                        confirmed_v037_hit = true;
                        break;
                    }

                    const double d_solid_to_pred_720 =
                        std::hypot(static_cast<double>(rbh.center.x) - r_pred_fx,
                                   static_cast<double>(rbh.center.y) - r_pred_fy) / s;
                    // r88 + 多鱼锁鱼防护：严禁在未锁定真实鱼影或偏离 > occluded_max_dist_720 时借“遮挡豁免”空水盲抛；
                    // 多鱼场景 (relocated != nullptr) 仅当已锁定过真实鱼影且 1.8s 内在目标附近出现稳停强实线时才直接放竿，
                    // 否则一律先进入 relocated 锁定一条真实鱼影再抛。
                    const bool pre_cast_occluded_fresh =
                        !eff_v037_require_real_fish && !ever_saw_real_fish && ((rnow - started) <= 2.4) &&
                        (d_solid_to_pred_720 <= eff_v037_occluded_max_dist_720);
                    const bool locked_real_fish_occluded =
                        ever_saw_real_fish && ((rnow - last_real_fish_obs_t) <= 1.8) &&
                        (d_solid_to_pred_720 <= eff_v037_occluded_max_dist_720);
                    const bool obs_fresh =
                        (ever_saw_real_fish && ((rnow - last_real_fish_obs_t) <= 2.2) &&
                         (d_solid_to_pred_720 <= eff_v037_occluded_max_dist_720)) ||
                        pre_cast_occluded_fresh;
                    const bool obs_truly_stale =
                        ever_saw_real_fish ? ((rnow - last_real_fish_obs_t) > 2.6) : ((rnow - started) > 2.4);
                    const bool inflight_done =
                        in_flight_moves.empty() || ((rnow - in_flight_moves.back().ts) >= eff_v037_nudge_settle_s);
                    const bool stable_occluded =
                        inflight_done && obs_fresh && (drift_720 <= eff_v037_release_max_drift_720);
                    const double strong_ai_solid_conf =
                        (prof.strategy == CastStrategy::V040Adaptive) ? 0.72 : 0.80;
                    const bool strong_ai_solid =
                        rbh.ai_used && is_verified_solid_reticle(rbh) &&
                        (rbh.ai_label == ReticleClass::Solid && rbh.ai_confidence >= strong_ai_solid_conf);
                    const bool allow_occluded_release =
                        (relocated == nullptr)
                            ? stable_occluded
                            : (inflight_done && locked_real_fish_occluded &&
                               (drift_720 <= eff_v037_release_max_drift_720) && strong_ai_solid);
                    if (allow_occluded_release) {
                        verified_bobber = rbh.center;
                        verified_frame = std::move(rcap.value);
                        confirmed_v037_hit = true;
                        break;
                    }

                    if (relocated != nullptr) {
                        // r96/r100：鱼群锁靶防跳鱼——浮标已经实心亮起且停稳、且近期确实见过鱼影时，
                        // r114: 仅当白圈实心高置信 (>=0.82) 且紧贴原锁定目标 (<=62px，鱼身被白圈自身遮挡) 时才允许原地放竿，
                        // 严禁在距原目标 >62px（如 r40 Cast#7 距真鱼 112px 的波浪误报）时借此分支盲抛空水导致等咬超时！
                        const double d_bob_to_pred_720 =
                            std::hypot(static_cast<double>(rbh.center.x) - r_pred_fx,
                                       static_cast<double>(rbh.center.y) - r_pred_fy) / s;
                        const bool solid_locked_on_school =
                            rbh.state == BobberState::Hit && is_verified_solid_reticle(rbh) &&
                            (!rbh.ai_used || rbh.ai_confidence >= 0.82) &&
                            (d_bob_to_pred_720 <= 62.0) &&
                            (drift_720 <= eff_v037_release_max_drift_720) &&
                            (telem.verify2_relocates >= 1 ||
                             (ever_saw_real_fish && ((rnow - last_real_fish_obs_t) <= 1.8)));
                        if (solid_locked_on_school) {
                            verified_bobber = rbh.center;
                            verified_frame = std::move(rcap.value);
                            confirmed_v037_hit = true;
                            break;
                        }
                        v037_occluded_reject_streak = 0;
                        if (prof.predictive_lead) {
                            const auto [epx, epy] = tracker.predict_position(rnow, s);
                            if (std::hypot(static_cast<double>(relocated->cx) - epx,
                                           static_cast<double>(relocated->cy) - epy) <= 72.0 * s) {
                                tracker.observe(rnow, static_cast<double>(relocated->cx), static_cast<double>(relocated->cy), s);
                            } else {
                                tracker.reset(rnow, static_cast<double>(relocated->cx), static_cast<double>(relocated->cy), s);
                            }
                            (void)kalman_tracker.update(rnow, {*relocated}, s);
                            const auto [pfx, pfy] = tracker.predict_position(rnow, s);
                            cur_fx = pfx;
                            cur_fy = pfy;
                            const auto [pax, pay] = tracker.predict_intercept(
                                rnow, active_bobber_center, s, intercept_reticle_speed_720);
                            aim_tx = std::clamp(pax, static_cast<double>(safe_x0), static_cast<double>(safe_x1));
                            aim_ty = std::clamp(pay, static_cast<double>(safe_y0), static_cast<double>(safe_y1));
                        } else {
                            tracker.reset(rnow, static_cast<double>(relocated->cx), static_cast<double>(relocated->cy), s);
                            cur_fx = static_cast<double>(relocated->cx);
                            cur_fy = static_cast<double>(relocated->cy);
                            aim_tx = std::clamp(cur_fx, static_cast<double>(safe_x0), static_cast<double>(safe_x1));
                            aim_ty = std::clamp(cur_fy, static_cast<double>(safe_y0), static_cast<double>(safe_y1));
                        }
                        res.final_fish = Point{relocated->cx, relocated->cy};
                        fish_miss_ticks = 0;
                        last_sync_saw_fish = true;
                        ever_saw_real_fish = true;
                        last_real_fish_obs_t = rnow;
                        last_fish_sync_t = rnow;
                        last_sent_dx = 0.0;
                        last_sent_dy = 0.0;
                        if (relocated_d_720 > 90.0 && v037_jump_resets < 1) {
                            ++v037_jump_resets;
                            fast_jump_done = false;
                            clear_in_flight();
                        }
                        relocated_v037 = true;
                        break;
                    }

                    if (strict_hit && obs_truly_stale) {
                        stale_v037_abort = true;
                        break;
                    }
                    if (verify_pass == 0 && drift_720 <= eff_v037_release_max_drift_720 * 1.5 && obs_fresh) {
                        // 首拍微漂或刚停稳时短等一帧复核确认实线稳定再放行。
                        ctx.clock->sleep_s(0.035);
                        continue;
                    }
                    // r91: 打破遮挡实线原地 16 帧死锁（v_pass=16, v_nudge=0）：
                    // 1) 连续 2 拍高置信实线(>=0.85)且在 68px 内且刚见过真鱼/起手新鲜 -> 确认实线遮挡放竿；
                    // 2) 否则立即给 3 帧冷却交回外层循环主动微移/微扫/快撤，绝不原地冻住摇杆干耗超时！
                    ++v037_occluded_reject_streak;
                    const bool high_conf_solid_occluded =
                        (v037_occluded_reject_streak >= 2) &&
                        !obs_truly_stale &&
                        (rbh.ai_confidence >= 0.85) &&
                        (d_solid_to_pred_720 <= 68.0) &&
                        inflight_done &&
                        (drift_720 <= eff_v037_release_max_drift_720);
                    if (high_conf_solid_occluded) {
                        verified_bobber = rbh.center;
                        verified_frame = std::move(rcap.value);
                        confirmed_v037_hit = true;
                        break;
                    }
                    if (v037_occluded_reject_streak >= 2) {
                        v037_verify_cooldown_frames = 3;
                    }
                    last_sent_dx = 0.0;
                    last_sent_dy = 0.0;
                    break;
                }

                telem.verify2_ms += std::max(0.0, (ctx.clock->now_s() - v2_t0) * 1000.0);
                telem.verify2_nudges += v037_nudges;
                if (relocated_v037) {
                    ++telem.verify2_relocates;
                }
                if (capture_aborted || stale_v037_abort) {
                    break;
                }
                if (confirmed_v037_hit) {
                    return finish_hit_cast(verified_bobber, std::move(verified_frame), /*already_verified=*/true);
                }
                hit_confirm_streak = 0;
                hit_refine_started_s = -1.0;
                hit_refine_ticks = 0;
                if (!relocated_v037) {
                    ctx.clock->sleep_s(eff_loop_sleep_s);
                    continue;
                }
                }
            } else {
                // 白圈正盖鱼身 (<=45px) 且 ONNX 实时确认实心命中 (solid>=85%) 且按下后确实见过鱼影时属正常遮挡，
                // 以 <=3.0s 且 <=10 次连续漏检封顶，避免静止误亮或全程未见鱼绕过陈旧鱼影护栏。
                const bool solid_occluding_fish = ever_saw_real_fish && should_exempt_solid_occlusion(
                    bh.ai_used, p_solid_now, d_body_720, now - last_real_fish_obs_t, fish_miss_ticks);
                const bool stale_fish_obs =
                    has_live_fish_fn && !solid_occluding_fish &&
                    ((!ever_saw_real_fish && fish_miss_ticks >= 2) ||
                     (fish_miss_ticks >= 6) || ((now - last_real_fish_obs_t) > 2.2));
                const bool mirage_far_empty =
                    (has_live_fish_fn && (fish_miss_ticks >= 4) && (d_body_720 > 130.0)) || stale_fish_obs;
                if (!mirage_far_empty) {
                    lost_hit_recover_tries = 0;
                    // 按策略执行实线偏心收心（v034_classic 最多 1 次 ±18dp，mobile_refined 最多 2 次 ±26dp；v037 为 0 见实即抛）。
                    if (solid_center_nudges < prof.max_solid_center_nudges && bh.ai_used &&
                        g_reticle_aim_calib.total_samples() >= 2) {
                        const double edge_dx = (cur_fx - bh.center.x) / s;
                        const double edge_dy = (cur_fy - bh.center.y) / s;
                        const double edge_dist = std::hypot(edge_dx, edge_dy);
                        if (edge_dist > prof.solid_nudge_min_edge_720 && edge_dist <= prof.solid_nudge_max_edge_720) {
                            ++solid_center_nudges;
                            const double frac =
                                std::min(prof.solid_nudge_cap_px_720, edge_dist * prof.solid_nudge_frac) / edge_dist;
                            const AntiWindupStickStep aw_solid = compute_reticle_anti_windup_step(
                                stick_x, stick_y,
                                edge_dx * frac, edge_dy * frac,
                                1.0 / std::max(1.0, g_reticle_aim_calib.live_kx()),
                                1.0 / std::max(1.0, g_reticle_aim_calib.live_ky()),
                                prof.solid_nudge_max_stick_step, kMaxStickRadius720);
                            const double nx = aw_solid.next_sx;
                            const double ny = aw_solid.next_sy;
                            if (std::abs(nx - stick_x) >= 2.0 || std::abs(ny - stick_y) >= 2.0) {
                                const int nax = std::clamp(
                                    static_cast<int>(std::lround(cast_pt.x + nx * s)), safe_x0, safe_x1);
                                const int nay = std::clamp(
                                    static_cast<int>(std::lround(cast_pt.y + ny * s)), safe_y0, safe_y1);
                                const bool moved = (!authorize_release || !ctx.should_stop()) &&
                                                   ctx.touch->move(0, nax, nay);
                                if (moved) {
                                    last_sent_dx = static_cast<double>(nax - cur_ax) / s;
                                    last_sent_dy = static_cast<double>(nay - cur_ay) / s;
                                    push_in_flight(last_sent_dx, last_sent_dy, now);
                                    stick_x = static_cast<double>(nax - cast_pt.x) / s;
                                    stick_y = static_cast<double>(nay - cast_pt.y) / s;
                                    cur_ax = nax;
                                    cur_ay = nay;
                                    detail::emit_info(ctx, "抛竿圈已实线但偏心 " +
                                                               std::to_string(static_cast<int>(std::lround(edge_dist))) +
                                                               "px，向鱼心滑动收心一次");
                                    ctx.clock->sleep_s(prof.solid_nudge_sleep_s);
                                    continue;
                                }
                                last_sent_dx = 0.0;
                                last_sent_dy = 0.0;
                            }
                        }
                    }
                    if (d_center_720 <= 48.0 &&
                        (best_hit_t < 0.0 || (now - best_hit_t) > 0.80 || d_center_720 <= best_hit_d + 2.0)) {
                        best_hit_sx = stick_x;
                        best_hit_sy = stick_y;
                        best_hit_d = d_center_720;
                        best_hit_t = now;
                    }
                }
                if (strict_hit && stale_fish_obs && (now - last_real_fish_obs_t) > 3.0) {
                    detail::emit_info(ctx, "瞄准期间鱼影持续缺失超过 3 秒，放弃本次陈旧亮圈并取消抛竿");
                    break;
                }
                if (hit_refine_started_s < 0.0) {
                    hit_refine_started_s = now;
                    hit_refine_ticks = 0;
                }
                ++hit_refine_ticks;
                const double hit_refine_elapsed = now - hit_refine_started_s;
                const bool centered_now = (d_center_720 <= kCenteredHitDist720);
                const bool refined_close_enough =
                    (d_center_720 <= kRefineFallbackDist720) &&
                    (hit_refine_elapsed >= kHitRefineBudgetS && hit_refine_ticks >= 3);
                // v034_classic 恢复 bde0de4 宽容实线确抛（不设 d_body_720 门槛）；mobile_refined 保持鱼心距离护栏。
                // 高置信度实线亮圈（solid>=92% 或 p_solid>=90%）时放宽鱼心距离至 82px，避免大鱼/游动鱼在已触发实线判定时仍微调错失良机。
                const bool high_conf_solid =
                    (p_solid_now >= 0.80) ||
                    (bh.ai_label == ReticleClass::Solid && bh.ai_confidence >= 0.82);
                const bool close_enough_for_ai_solid =
                    !prof.require_ai_solid_dist_gate ||
                    (d_body_720 <= (high_conf_solid ? 96.0 : 64.0)) || solid_occluding_fish ||
                    (hit_refine_ticks >= 4 && d_body_720 <= 96.0);
                const bool ai_solid_confirmed =
                    bh.ai_used && reticle_solid_verified && close_enough_for_ai_solid &&
                    (!has_live_fish_fn || fish_miss_ticks <= 2 || solid_occluding_fish) &&
                    (p_solid_now >= 0.78 ||
                     (bh.ai_label == ReticleClass::Solid && bh.ai_confidence >= 0.80));

                if (!mirage_far_empty && reticle_solid_verified &&
                    (ai_solid_confirmed || centered_now || refined_close_enough)) {
                    // 递增必须在内层：放到外层会在第一帧递增后又清零，永远等不到第 2 帧
                    if (ai_solid_confirmed || ++hit_confirm_streak >= 2) {
                        if (bh.ai_used) {
                            detail::emit_info(ctx, "抛竿圈居中锁定鱼身 [reticle_cls=" +
                                                       std::string(reticle_class_to_string(bh.ai_label)) +
                                                       " solid=" + std::to_string(static_cast<int>(std::lround(p_solid_now * 100.0))) +
                                                       "% dist=" + std::to_string(static_cast<int>(std::lround(d_body_720))) +
                                                       "px ellip=" + std::to_string(static_cast<int>(std::lround(d_center_720))) +
                                                       "px pos=(" + std::to_string(bh.center.x) + "," + std::to_string(bh.center.y) +
                                                       ") body=(" + std::to_string(res.final_fish.x) + "," + std::to_string(res.final_fish.y) +
                                                       ")]，松手抛竿");
                        } else {
                            detail::emit_info(ctx, "抛竿圈居中连续 2 帧视觉确认实线命中（dist=" +
                                                       std::to_string(static_cast<int>(std::lround(d_body_720))) +
                                                       "px），松手抛竿");
                        }
                        return finish_hit_cast(bh.center, std::move(cap.value));
                    }
                    // 已居中但无 ONNX 分类器时稳杆等待第 2 帧复核，防单帧浪花误抛浅滩空水。
                    last_sent_dx = 0.0;
                    last_sent_dy = 0.0;
                    ctx.clock->sleep_s(0.05);
                    continue;
                }
                // 亮圈但仍偏离鱼身中心（擦边/远距误亮）：清零连帧计数，落入下方摇杆追踪继续拉向鱼身中心！
                hit_confirm_streak = 0;
            }
        } else {
            hit_confirm_streak = 0;
            hit_refine_started_s = -1.0;
            hit_refine_ticks = 0;
        }

        if (bh.state != last_logged_state || (now - last_ai_log_t) >= 0.50) {
            last_logged_state = bh.state;
            last_ai_log_t = now;
            const char* cls_str = bh.ai_used
                ? reticle_class_to_string(bh.ai_label)
                : (bh.state == BobberState::Red ? "red" : (bh.state == BobberState::Hit ? "solid" : "miss"));
            const int conf_pct = bh.ai_used
                ? static_cast<int>(std::lround(bh.ai_confidence * 100.0))
                : static_cast<int>(std::lround(std::clamp(bh.score, 0.0, 1.0) * 100.0));
            const char* prefix = (bh.state == BobberState::Hit) ? "抛竿圈已亮继续向鱼心微调 [" : "抛竿圈瞄准中 [";
            detail::emit_info(ctx, std::string(prefix) + "reticle_cls=" + std::string(cls_str) +
                                       " conf=" + std::to_string(conf_pct) +
                                       "% dist=" + std::to_string(static_cast<int>(std::lround(d_body_720))) +
                                       "px ellip=" + std::to_string(static_cast<int>(std::lround(d_center_720))) +
                                       "px pos=(" + std::to_string(active_bobber_center.x) + "," + std::to_string(active_bobber_center.y) +
                                       ") body=(" + std::to_string(res.final_fish.x) + "," + std::to_string(res.final_fish.y) +
                                       ") v=(" + std::to_string(static_cast<int>(std::lround(prof.predictive_lead ? tracker.vx() : 0.0))) + "," +
                                       std::to_string(static_cast<int>(std::lround(prof.predictive_lead ? tracker.vy() : 0.0))) +
                                       ") -> aim=(" + std::to_string(static_cast<int>(std::lround(aim_tx))) + "," +
                                       std::to_string(static_cast<int>(std::lround(aim_ty))) + ")]");
        }

        double ex = (aim_tx - active_bobber_center.x) / s;
        double ey = (aim_ty - active_bobber_center.y) / s;
        const double dist = std::hypot(ex, ey);

        // FlickCast（PR #429/#536）首段直达甩枪：首次实时同步鱼影完成且距离 >75px 时绕过 24dp 步长限制，
        // 按分轴置信度比例与射线-圆周保向公式一步推到位并进入 120ms 稳态观测。
        if (direct_pending && !first_live_snap) {
            direct_pending = false;
            if (bh.state != BobberState::Hit && dist > kCastDirectMinDist720) {
                const double direct_frac = g_reticle_aim_calib.direct_fraction(ex, ey);
                const MobileFlickStickTarget flick = compute_mobile_flick_stick_target(
                    stick_x, stick_y, ex * direct_frac, ey * direct_frac,
                    g_reticle_aim_calib.live_kx(), g_reticle_aim_calib.live_ky(),
                    /*calibrated=*/true, kMaxStickRadius720);
                const int raw_ax = static_cast<int>(std::lround(cast_pt.x + flick.next_sx * s));
                const int raw_ay = static_cast<int>(std::lround(cast_pt.y + flick.next_sy * s));
                const int ax = std::clamp(raw_ax, safe_x0, safe_x1);
                const int ay = std::clamp(raw_ay, safe_y0, safe_y1);
                const bool moved = (!authorize_release || !ctx.should_stop()) &&
                                   ctx.touch->move(0, ax, ay);
                if (moved) {
                    direct_settling = true;
                    direct_settle_samples = 0;
                    direct_settle_prev_pt.reset();
                    direct_settle_prev_gap_720.reset();
                    direct_start_bobber = active_bobber_center;
                    direct_target_pt = Point{
                        static_cast<int>(std::lround(aim_tx)),
                        static_cast<int>(std::lround(aim_ty)),
                    };
                    last_step_was_direct = true;
                    last_step_boundary_clipped = flick.boundary_clipped || (ax != raw_ax) || (ay != raw_ay);
                    g_reticle_aim_calib.record_trial_motion(/*is_direct=*/true, /*is_probing=*/false, /*is_retry=*/false);

                    last_sent_dx = static_cast<double>(ax - cur_ax) / s;
                    last_sent_dy = static_cast<double>(ay - cur_ay) / s;
                    push_in_flight(last_sent_dx, last_sent_dy, now);
                    stick_x = static_cast<double>(ax - cast_pt.x) / s;
                    stick_y = static_cast<double>(ay - cast_pt.y) / s;
                    cur_ax = ax;
                    cur_ay = ay;
                    detail::emit_info(ctx, "甩枪首段直达 [dist=" + std::to_string(static_cast<int>(std::lround(dist))) +
                                               "px scale=" + std::to_string(static_cast<int>(std::lround(direct_frac * 100.0))) +
                                               "% stick=(" + std::to_string(static_cast<int>(std::lround(stick_x))) + "," +
                                               std::to_string(static_cast<int>(std::lround(stick_y))) + ")" +
                                               (flick.boundary_clipped ? " clipped" : "") + "]");
                    ctx.clock->sleep_s(kCastDirectSettleS);
                    continue;
                }
                last_sent_dx = 0.0;
                last_sent_dy = 0.0;
            }
        }

        // #712/#727 V034Classic DPI 补偿首步直达 + Anti-Windup（<= 0.95*R_max）：
        // 首次出现远距 Miss (>95px) 时按实测逆增益 K_inv 保守直推 0.85×（绝不超拉撞墙），随后全部交由残差增量微调收口，
        // 保留 0.3.4 爽快直达节奏同时根治 1080P 过冲与撞界零点漂移。
        if (cast_strategy == CastStrategy::V034Classic && !v034_first_miss_jump_done &&
            bh.state == BobberState::Miss && dist > 95.0) {
            const double safe_kx = std::max(1.0, g_reticle_aim_calib.live_kx());
            const double safe_ky = std::max(1.0, g_reticle_aim_calib.live_ky());
            const AntiWindupStickStep jump = compute_reticle_anti_windup_step(
                stick_x, stick_y, ex * 0.85, ey * 0.85,
                1.0 / safe_kx, 1.0 / safe_ky,
                kMaxStickRadius720 * 0.85, kMaxStickRadius720);
            const int ax = std::clamp(static_cast<int>(std::lround(cast_pt.x + jump.next_sx * s)), safe_x0, safe_x1);
            const int ay = std::clamp(static_cast<int>(std::lround(cast_pt.y + jump.next_sy * s)), safe_y0, safe_y1);
            const bool moved = (!authorize_release || !ctx.should_stop()) &&
                               ctx.touch->move(0, ax, ay);
            if (moved) {
                v034_first_miss_jump_done = true;
                last_sent_dx = static_cast<double>(ax - cur_ax) / s;
                last_sent_dy = static_cast<double>(ay - cur_ay) / s;
                push_in_flight(last_sent_dx, last_sent_dy, now);
                stick_x = static_cast<double>(ax - cast_pt.x) / s;
                stick_y = static_cast<double>(ay - cast_pt.y) / s;
                cur_ax = ax;
                cur_ay = ay;
                ctx.clock->sleep_s(prof.loop_sleep_s);
                continue;
            }
            last_sent_dx = 0.0;
            last_sent_dy = 0.0;
        }

        // 0.3.7 极速精准：直接基于物理短边/DPI 归一化标称增益执行 85% 确定性阻尼首跳（>45px），
        // 去除冷启动保守试探与在线校准漂移，借助在途 FIFO 核销与 60ms 紧凑节拍快速收敛。
        // 严禁在已亮实线命中 (BobberState::Hit) 时触发大跳偏离鱼影。
        if (prof.fast_damped_first_jump && !fast_jump_done &&
            bh.state != BobberState::Red && bh.state != BobberState::Hit &&
            dist > prof.fast_first_jump_min_dist_720) {
            const double safe_kx = std::max(0.50, active_kx());
            const double safe_ky = std::max(0.50, active_ky());
            const double damped_frac = cast_gain_calibrated
                ? std::min(0.94, eff_v037_first_jump_frac + 0.06)
                : (v037_has_session_prior ? std::min(0.92, eff_v037_first_jump_frac + 0.04) : eff_v037_first_jump_frac);
            const MobileFlickStickTarget flick = compute_mobile_flick_stick_target(
                stick_x, stick_y, ex * damped_frac, ey * damped_frac,
                safe_kx, safe_ky, /*calibrated=*/true, kMaxStickRadius720);
            const int raw_ax = static_cast<int>(std::lround(cast_pt.x + flick.next_sx * s));
            const int raw_ay = static_cast<int>(std::lround(cast_pt.y + flick.next_sy * s));
            const int ax = std::clamp(raw_ax, safe_x0, safe_x1);
            const int ay = std::clamp(raw_ay, safe_y0, safe_y1);
            bool moved = false;
            if (!authorize_release || !ctx.should_stop()) {
                // Unity UI IBeginDragHandler 在首次跨越 pixelDragThreshold 的 ACTION_MOVE 上仅触发 OnBeginDrag，
                // 单次大跳瞬移会导致准星卡死 500~620ms 直到下一次 MOVE 才动。从摇杆零点起跳时拆分为 3 段微斜坡
                // （唤醒拖曳 -> 触发 OnDrag -> 落点）仅耗 24ms，彻底消除首跳冻结。
                const double jump_px = std::hypot(static_cast<double>(ax - cur_ax), static_cast<double>(ay - cur_ay));
                if (std::hypot(stick_x, stick_y) < 4.0 && jump_px >= 16.0 * s) {
                    const double frac1 = std::clamp(std::max(0.20, (14.0 * s) / jump_px), 0.20, 0.50);
                    const int mid1_x = std::clamp(static_cast<int>(std::lround(cur_ax + (ax - cur_ax) * frac1)), safe_x0, safe_x1);
                    const int mid1_y = std::clamp(static_cast<int>(std::lround(cur_ay + (ay - cur_ay) * frac1)), safe_y0, safe_y1);
                    const int mid2_x = std::clamp(static_cast<int>(std::lround(cur_ax + (ax - cur_ax) * 0.65)), safe_x0, safe_x1);
                    const int mid2_y = std::clamp(static_cast<int>(std::lround(cur_ay + (ay - cur_ay) * 0.65)), safe_y0, safe_y1);
                    bool ok = ctx.touch->move(0, mid1_x, mid1_y);
                    if (ok) {
                        ctx.clock->sleep_s(0.012);
                        ok = (!authorize_release || !ctx.should_stop()) && ctx.touch->move(0, mid2_x, mid2_y);
                    }
                    if (ok) {
                        ctx.clock->sleep_s(0.012);
                        ok = (!authorize_release || !ctx.should_stop()) && ctx.touch->move(0, ax, ay);
                    }
                    moved = ok;
                } else {
                    moved = ctx.touch->move(0, ax, ay);
                }
            }
            if (moved) {
                fast_jump_done = true;
                last_step_was_direct = true;
                last_step_boundary_clipped = flick.boundary_clipped || (ax != raw_ax) || (ay != raw_ay);
                if (last_step_boundary_clipped) v037_ever_clipped = true;
                if (use_online_calib) {
                    g_reticle_aim_calib.record_trial_motion(/*is_direct=*/true, /*is_probing=*/false, /*is_retry=*/false);
                }
                last_sent_dx = static_cast<double>(ax - cur_ax) / s;
                last_sent_dy = static_cast<double>(ay - cur_ay) / s;
                push_in_flight(last_sent_dx, last_sent_dy, ctx.clock->now_s());
                stick_x = static_cast<double>(ax - cast_pt.x) / s;
                stick_y = static_cast<double>(ay - cast_pt.y) / s;
                cur_ax = ax;
                cur_ay = ay;
                detail::emit_info(ctx, "0.3.7直达首跳 [dist=" + std::to_string(static_cast<int>(std::lround(dist))) +
                                           "px scale=" + std::to_string(static_cast<int>(std::lround(damped_frac * 100.0))) +
                                           "% stick=(" + std::to_string(static_cast<int>(std::lround(stick_x))) + "," +
                                           std::to_string(static_cast<int>(std::lround(stick_y))) + ")" +
                                           (flick.boundary_clipped ? " clipped" : "") + "]");
                ctx.clock->sleep_s(eff_loop_sleep_s);
                continue;
            }
            last_sent_dx = 0.0;
            last_sent_dy = 0.0;
        }

        // 扣除仍在采集/触控管线中尚未反映到画面的在途位移（同向非反转截断），防止 L=1..2 延迟叠加重复推杆导致过冲。
        if (!in_flight_moves.empty()) {
            double pend_x = 0.0;
            double pend_y = 0.0;
            const double safe_kx = std::max(0.5, active_kx());
            const double safe_ky = std::max(0.5, active_ky());
            for (const auto& m : in_flight_moves) {
                pend_x += m.dx * safe_kx;
                pend_y += m.dy * safe_ky;
            }
            auto deduct_pending = [&](double err, double pend) -> double {
                if (err > 0.0 && pend > 0.0) {
                    if (prof.fast_damped_first_jump && cast_gain_calibrated && (pend - err) > 14.0) {
                        return (err - pend) * 0.75;
                    }
                    return std::max(0.0, err - pend);
                }
                if (err < 0.0 && pend < 0.0) {
                    if (prof.fast_damped_first_jump && cast_gain_calibrated && (err - pend) > 14.0) {
                        return (err - pend) * 0.75;
                    }
                    return std::min(0.0, err - pend);
                }
                return err;
            };
            ex = deduct_pending(ex, pend_x);
            ey = deduct_pending(ey, pend_y);
            // 仅对 0.3.7/4.0 且最新在途指令处于 1-2 帧采集延迟窗口内时跳过本拍推杆：
            // 首跳尚在途且尚未标定本竿增益时，将跳过门槛放宽至 20px，避免在首跳未落地前盲目叠加第二杆造成过冲。
            const double fresh_window_s = (prof.strategy == CastStrategy::V040Adaptive) ? 0.16 : 0.13;
            const bool fresh_in_flight = (now - in_flight_moves.back().ts) <= fresh_window_s;
            const double inflight_skip_px = cast_gain_calibrated ? 9.0 : (fast_jump_done ? 20.0 : 12.0);
            if (prof.fast_damped_first_jump && fresh_in_flight && std::hypot(ex, ey) <= inflight_skip_px) {
                last_sent_dx = 0.0;
                last_sent_dy = 0.0;
                ctx.clock->sleep_s(eff_loop_sleep_s);
                continue;
            }
        }

        // 4.0 2D 绕鱼画圈检测 + 反向制动 + 硬熔断：
        // 同时监控：(1) 准星相对鱼心的累计有向扫角 |ΣΔθ|，(2) 误差向量大角度反转/折返次数 dir_flips；
        // 一旦出现大角度反转先等在途指令落地并施加 0.55× 强阻尼；若扫角 >=165° 或折返 >=4 次仍未实线锁鱼，立刻稳杆复检或果断撤竿。
        double v040_extra_damp = 1.0;
        if (prof.strategy == CastStrategy::V040Adaptive) {
            const double raw_ex_for_osc = ex;
            const double raw_ey_for_osc = ey;
            const double cur_err_mag = std::hypot(raw_ex_for_osc, raw_ey_for_osc);
            const double prev_err_mag = std::hypot(prev_aim_ex, prev_aim_ey);
            if (fast_jump_done && d_body_720 >= 12.0 && d_body_720 <= 130.0) {
                const double cur_ang = std::atan2(
                    static_cast<double>(active_bobber_center.y) - cur_fy,
                    static_cast<double>(active_bobber_center.x) - cur_fx);
                if (v040_has_prev_angle) {
                    const double d_ang = std::remainder(cur_ang - v040_prev_angle_rad, 2.0 * 3.14159265358979323846);
                    if (std::abs(d_ang) <= 2.2) {
                        v040_orbit_angle_rad += d_ang;
                    }
                }
                v040_prev_angle_rad = cur_ang;
                v040_has_prev_angle = true;
            }
            bool big_turn_or_flip = false;
            if (has_prev_aim_err && cur_err_mag > 8.0 && prev_err_mag > 8.0) {
                const double cos_turn = (prev_aim_ex * raw_ex_for_osc + prev_aim_ey * raw_ey_for_osc) /
                                        std::max(1e-6, cur_err_mag * prev_err_mag);
                if (cos_turn < 0.25) { // 误差方向偏转 > 75°（折返或切向绕圈）
                    big_turn_or_flip = true;
                    if (cos_turn < -0.10) {
                        ++v040_dir_flips;
                    }
                }
                if (prev_aim_ex * ex < 0.0 && std::abs(ex) > 6.0 && std::abs(prev_aim_ex) > 6.0) {
                    ex *= 0.55;
                }
                if (prev_aim_ey * ey < 0.0 && std::abs(ey) > 6.0 && std::abs(prev_aim_ey) > 6.0) {
                    ey *= 0.55;
                }
            }
            prev_aim_ex = raw_ex_for_osc;
            prev_aim_ey = raw_ey_for_osc;
            has_prev_aim_err = true;

            const double orbit_deg = std::abs(v040_orbit_angle_rad) * (180.0 / 3.14159265358979323846);
            if (orbit_deg >= 165.0 || v040_dir_flips >= 4) {
                if (!v040_orbit_hold_used && d_body_720 <= 40.0) {
                    v040_orbit_hold_used = true;
                    last_sent_dx = 0.0;
                    last_sent_dy = 0.0;
                    clear_in_flight();
                    ctx.clock->sleep_s(0.05);
                    continue;
                }
                dashed_cancel_abort = true;
                res.dashed_aborted = true;
                detail::emit_info(ctx, "4.0 触发防画圈硬熔断（orbit=" +
                                           std::to_string(static_cast<int>(std::lround(orbit_deg))) +
                                           "° flips=" + std::to_string(v040_dir_flips) +
                                           " dist=" + std::to_string(static_cast<int>(std::lround(d_body_720))) +
                                           "px），立刻撤竿并跳过该点");
                break;
            }
            if (big_turn_or_flip) {
                v040_extra_damp = (v040_dir_flips >= 2) ? 0.50 : 0.65;
                // 若存在未落地在途指令，先等 1 拍停稳再反向修正，绝不在惯性滑行中叠反向推杆！
                if (!in_flight_moves.empty() && (now - in_flight_moves.back().ts) < 0.18) {
                    last_sent_dx = 0.0;
                    last_sent_dy = 0.0;
                    ctx.clock->sleep_s(eff_loop_sleep_s);
                    continue;
                }
            }
        }

        // Astra 10b §5.3 可达性预判：仅在首跳落地稳定（frames>=3、无在途指令、浮标已停稳 <=16px/帧）
        // 且连续 2 帧摇杆顶边 (>=0.90*R_max) 仍显著超出可达扇区 (>1.18*R_max) 时才判 clamped 退出，
        // 避免在首跳刚发出的第 2 帧（浮标仍在飞行中）误杀可达鱼影。
        const double cur_stick_r_now = std::hypot(stick_x, stick_y);
        const double cur_err_dist_now = std::hypot(ex, ey);
        if (prof.enable_reachability_precheck && bh.state == BobberState::Miss &&
            aim_loop_frames >= 3 &&
            cur_stick_r_now >= kMaxStickRadius720 * 0.90 && cur_err_dist_now > 50.0) {
            if (persistent_clamp_since_s < 0.0) {
                persistent_clamp_since_s = now;
                persistent_clamp_best_dist_720 = cur_err_dist_now;
            } else if (cur_err_dist_now < persistent_clamp_best_dist_720 - 10.0) {
                persistent_clamp_since_s = now;
                persistent_clamp_best_dist_720 = cur_err_dist_now;
            } else if ((now - persistent_clamp_since_s) >= 1.5) {
                ++edge_clamp_streak;
                res.clamped = true;
                detail::emit_info(ctx, "0.3.7摇杆持续顶边 1.5s 无收敛 [dist=" +
                                           std::to_string(static_cast<int>(std::lround(cur_err_dist_now))) +
                                           "px]，快速放弃远鱼");
                break;
            }
        } else if (bh.state == BobberState::Hit ||
                   cur_stick_r_now < kMaxStickRadius720 * 0.85 ||
                   cur_err_dist_now <= 45.0) {
            persistent_clamp_since_s = -1.0;
            persistent_clamp_best_dist_720 = 1e9;
        }
        if (prof.enable_reachability_precheck && bh.state == BobberState::Miss && cur_err_dist_now > 45.0 &&
            aim_loop_frames >= 3 && in_flight_moves.empty() && last_bobber_step_720 <= 16.0) {
            const double safe_kx = std::max(1.0, active_kx());
            const double safe_ky = std::max(1.0, active_ky());
            const double cur_stick_r = cur_stick_r_now;
            const double req_stick_r = std::hypot(stick_x + ex / safe_kx, stick_y + ey / safe_ky);
            if (cur_stick_r >= kMaxStickRadius720 * 0.90 && req_stick_r > kMaxStickRadius720 * 1.18) {
                ++reachability_clamp_streak;
                if (reachability_clamp_streak >= 2) {
                    ++edge_clamp_streak;
                    res.clamped = true;
                    detail::emit_info(ctx, "0.3.7可达性预判超限 [dist=" +
                                               std::to_string(static_cast<int>(std::lround(std::hypot(ex, ey)))) +
                                               "px req_r=" + std::to_string(static_cast<int>(std::lround(req_stick_r))) +
                                               "px]，提前结束并重靠岸");
                    break;
                }
            } else {
                reachability_clamp_streak = 0;
            }
        } else {
            reachability_clamp_streak = 0;
        }

        const double near_miss_max_dist = prof.verify_fish_before_release ? 34.0 : 32.0;
        const bool near_miss = (bh.state == BobberState::Miss) && (dist <= near_miss_max_dist);
        near_miss_streak = near_miss ? (near_miss_streak + 1) : 0;
        // r88 近距柔和微扫：
        // 4.0 模式严禁 4 点十字转圈微扫：先原地稳杆 2 帧等分类器复检，仍虚线时仅沿单轴做最多 2 步 ±8px 直线微探，
        // 彻底消除近距画圈/抽搐感；其余策略保留原有 4 点微扫。
        const int v037_sweep_min_streak =
            (prof.strategy == CastStrategy::V040Adaptive) ? 3 : ((dist <= 14.0) ? 3 : 2);
        const bool v037_occluded_sweep_ready =
            prof.fast_damped_first_jump && near_miss && (near_miss_streak >= v037_sweep_min_streak) &&
            (prof.strategy != CastStrategy::V040Adaptive || v037_occluded_sweep_steps < 2);
        if (near_miss && dist <= 12.0 && !v037_occluded_sweep_ready &&
            (!prof.verify_fish_before_release || near_miss_streak < 3)) {
            // 圈已经压住鱼身时任何偏移都只会制造 2->10->11->10 的极限环；保持不动等分类器自己复检。
            last_sent_dx = 0.0;
            last_sent_dy = 0.0;
            ctx.clock->sleep_s(prof.fast_damped_first_jump ? eff_loop_sleep_s : 0.06);
            continue;
        }
        bool used_probing_sweep = false;
        if (v037_occluded_sweep_ready) {
            if (prof.strategy == CastStrategy::V040Adaptive) {
                const double sw = std::min(eff_v037_micro_sweep_step_720, 8.0);
                const double oy = (v037_occluded_sweep_steps == 0) ? -sw : sw;
                ey += oy;
            } else {
                // v037 遮挡近距 4 点微扫：
                // 若已知鱼影游动速度 (>=15px/s)，优先沿游动方向前探再切向补扫；静止/慢鱼用柔和 ±step 十字微扫。
                const double v_sp_720 = prof.predictive_lead ? (tracker.speed() / s) : 0.0;
                const double sw = eff_v037_micro_sweep_step_720;
                double ox = 0.0;
                double oy = 0.0;
                if (v_sp_720 >= 15.0) {
                    const double ux = (tracker.vx() / s) / v_sp_720;
                    const double uy = (tracker.vy() / s) / v_sp_720;
                    const double px = -uy;
                    const double py = ux;
                    const std::array<std::pair<double, double>, 4> kV037VelSweep = {{
                        {(sw * 1.4) * ux, (sw * 1.4) * uy},
                        {(sw * 2.4) * ux, (sw * 2.4) * uy},
                        {(sw * 1.1) * px, (sw * 1.1) * py},
                        {(-sw * 1.1) * px, (-sw * 1.1) * py},
                    }};
                    std::tie(ox, oy) = kV037VelSweep[
                        static_cast<std::size_t>(v037_occluded_sweep_steps) % kV037VelSweep.size()];
                } else {
                    const std::array<std::pair<double, double>, 4> kV037OccludedSweep = {{
                        {0.0, -sw}, {0.0, sw}, {sw, 0.0}, {-sw, 0.0},
                    }};
                    std::tie(ox, oy) = kV037OccludedSweep[
                        static_cast<std::size_t>(v037_occluded_sweep_steps) % kV037OccludedSweep.size()];
                }
                ex += ox;
                ey += oy;
            }
            ++v037_occluded_sweep_steps;
            used_probing_sweep = true;
        } else if (near_miss && !prof.disable_near_miss_probing) {
            if (prof.verify_fish_before_release && near_miss_streak >= 3) {
                constexpr std::array<std::pair<double, double>, 6> kHexMicroSweep = {{
                    {6.0, 0.0}, {3.0, 5.2}, {-3.0, 5.2},
                    {-6.0, 0.0}, {-3.0, -5.2}, {3.0, -5.2},
                }};
                const auto [ox, oy] = kHexMicroSweep[static_cast<std::size_t>(micro_idx) % kHexMicroSweep.size()];
                ex += ox;
                ey += oy;
                ++micro_idx;
                used_probing_sweep = true;
            } else {
                const auto [ox, oy] = detail::reticle_near_miss_offset(dist, near_miss_streak, micro_idx);
                if (ox != 0.0 || oy != 0.0) {
                    ex += ox;
                    ey += oy;
                    ++micro_idx;
                    used_probing_sweep = true;
                }
            }
        }

        const bool recover_lost_hit =
            !prof.verify_fish_before_release &&
            (bh.state == BobberState::Miss) && (best_hit_t >= 0.0) &&
            ((now - best_hit_t) <= 0.60) && (best_hit_d <= 36.0) &&
            (!last_sync_saw_fish || fish_miss_ticks >= 1) && (lost_hit_recover_tries < 2);
        double next_sx = 0.0;
        double next_sy = 0.0;
        if (recover_lost_hit) {
            ++lost_hit_recover_tries;
            next_sx = best_hit_sx;
            next_sy = best_hit_sy;
        } else if (prof.strategy == CastStrategy::V040Adaptive) {
            std::tie(next_sx, next_sy) = detail::reticle_damped_vector_v040(
                stick_x, stick_y, ex, ey, active_kx(), active_ky(), cast_gain_calibrated, v040_extra_damp);
        } else if (prof.fast_damped_first_jump) {
            std::tie(next_sx, next_sy) = detail::reticle_deadbeat_vector_v037(
                stick_x, stick_y, ex, ey, active_kx(), active_ky(), cast_gain_calibrated);
        } else {
            // deadbeat：按有效增益（其余策略为单竿实时倍率）算出目标手指位置。
            next_sx = detail::reticle_deadbeat_axis(stick_x, ex, active_kx());
            next_sy = detail::reticle_deadbeat_axis(stick_y, ey, active_ky());
        }
        if (use_online_calib) {
            g_reticle_aim_calib.record_trial_motion(/*is_direct=*/false, used_probing_sweep, recover_lost_hit);
        }
        const double next_len = std::hypot(next_sx, next_sy);
        if (next_len > kMaxStickRadius720) {
            // #712 Anti-Windup 射线-圆周保向裁剪至 <= 0.95*R_max (114px@720)：
            // 保留朝目标方向推进分量，绝不超拉撞墙引发回拉零点漂移。
            const AntiWindupStickStep aw_clip = compute_reticle_anti_windup_step(
                stick_x, stick_y,
                next_sx - stick_x, next_sy - stick_y,
                1.0, 1.0,
                kMaxStickRadius720, kMaxStickRadius720);
            next_sx = aw_clip.next_sx;
            next_sy = aw_clip.next_sy;
            // v037 扣除在途后的剩余误差已落入鱼身核心区 (<=18px)、或仍有在途位移、或浮标仍在高速飞行 (>16px/帧) 时，
            // 贴边等待首跳/惯性滑行落地而非误判不可达。
            const bool v037_still_gliding =
                prof.fast_damped_first_jump &&
                (std::hypot(ex, ey) <= 18.0 || last_bobber_step_720 > 16.0 || !in_flight_moves.empty());
            if (!v037_still_gliding) {
                ++edge_clamp_streak;
                // 连续两轮都顶到边界且没能拉近就判定够不着：找鱼很贵，不能把时间花在反复顶边界上
                if (edge_clamp_streak >= 2) {
                    res.clamped = true;
                    break;
                }
            } else {
                edge_clamp_streak = 0;
            }
        } else {
            edge_clamp_streak = 0;
        }
        const int ax = std::clamp(static_cast<int>(std::lround(cast_pt.x + next_sx * s)), safe_x0, safe_x1);
        const int ay = std::clamp(static_cast<int>(std::lround(cast_pt.y + next_sy * s)), safe_y0, safe_y1);
        const bool moved = (!authorize_release || !ctx.should_stop()) &&
                           ctx.touch->move(0, ax, ay);
        if (moved) {
            last_sent_dx = static_cast<double>(ax - cur_ax) / s;
            last_sent_dy = static_cast<double>(ay - cur_ay) / s;
            push_in_flight(last_sent_dx, last_sent_dy, now);
            stick_x = static_cast<double>(ax - cast_pt.x) / s;
            stick_y = static_cast<double>(ay - cast_pt.y) / s;
            cur_ax = ax;
            cur_ay = ay;
        } else {
            last_sent_dx = 0.0;
            last_sent_dy = 0.0;
        }
        ctx.clock->sleep_s(eff_loop_sleep_s);
    }

    if (ctx.should_stop()) {
        (void)ctx.touch->up(0);
        res.cancelled = true;
        res.cast_released = false;
        res.status = AimCastStatus::Stopped;
    } else if (capture_aborted) {
        (void)ctx.touch->up(0);
        res.cancelled = true;
        res.cast_released = false;
        res.status = AimCastStatus::CaptureFailed;
    } else if (res.clamped) {
        // 仅在 strict_hit 模式下，若摇杆触边受限时落点圈已稳定实心白圈锁中目标鱼影附近（<=105px@720P，
        // 或刚通过二次实心复核仅末帧瞬时闪烁且 <=85px@720P），直接校验放行抛竿；
        // 非 strict_hit 模式或落点圈仍远离目标（如超出射程/被遮挡）必须取消并返回 Clamped，绝不盲放。
        bool release_solid_clamped = false;
        const Point clamp_fish_ref =
            (res.final_fish.x > 0 && res.final_fish.y > 0) ? res.final_fish : target_xy;
        const double clamp_dist_720 =
            (res.final_bobber.x > 0 && res.final_bobber.y > 0)
                ? (std::hypot(static_cast<double>(res.final_bobber.x - clamp_fish_ref.x),
                              static_cast<double>(res.final_bobber.y - clamp_fish_ref.y)) /
                   std::max(0.5, s))
                : 1e9;
        const bool solid_hit_clamped_near =
            (last_seen_state == BobberState::Hit && clamp_dist_720 <= 105.0) ||
            (telem.verify2_passes > 0 && last_seen_state == BobberState::None && clamp_dist_720 <= 85.0);
        // 策略 B：取消前实心最后复核闸门。即使鱼影追踪框发生跳变导致 clamp_dist_720 > 105px，
        // 只要末帧处于 Hit 态且复采确认高置信 AI Solid (>=0.80) 并通过水域授权，直接放行抛竿，
        // 杜绝 cancel_cast() 抬手落水命中后 0.88s 误点收杆。
        const bool solid_hit_clamped_precancel =
            (last_seen_state == BobberState::Hit && !solid_hit_clamped_near);
        if (strict_hit && (solid_hit_clamped_near || solid_hit_clamped_precancel) && !dashed_cancel_abort) {
            auto fin_cap = ctx.frames->capture();
            if (fin_cap.ok() && !fin_cap.value.empty()) {
                const BobberHit cbh = detect_bobber_now(fin_cap.value.view(), res.final_bobber);
                const bool fresh_solid_ok =
                    solid_hit_clamped_near
                        ? ((cbh.state == BobberState::Hit) &&
                           (!cbh.ai_used || (cbh.ai_label == ReticleClass::Solid && cbh.ai_confidence >= 0.72)))
                        : ((cbh.state == BobberState::Hit) &&
                           cbh.ai_used && cbh.ai_label == ReticleClass::Solid && cbh.ai_confidence >= 0.80);
                if (fresh_solid_ok) {
                    res.final_bobber = cbh.center;
                    release_solid_clamped = !authorize_release ||
                                            authorize_release(fin_cap.value.view(), res.final_bobber);
                }
            }
        }
        if (release_solid_clamped && ctx.touch->up(0)) {
            res.clamped = false;
            res.cast_released = true;
            res.hit_fish = true;
            res.status = AimCastStatus::Released;
            PETIT_DBG_LOG(ctx, "[AIM] ClampedSolidRelease bob=(" + std::to_string(res.final_bobber.x) + "," +
                                   std::to_string(res.final_bobber.y) + ") precancel=" +
                                   std::to_string(solid_hit_clamped_precancel ? 1 : 0));
        } else {
            cancel_cast();
            res.status = AimCastStatus::Clamped;
        }
    } else if (last_seen_state == BobberState::Red) {
        if (auto fin_cap = ctx.frames->capture();
            fin_cap.ok() && !fin_cap.value.empty() &&
            check_aim_toasts(fin_cap.value.view(), /*allow_ocr=*/true, nullptr)) {
            res.stamina_exhausted = true;
            res.status = AimCastStatus::StaminaExhausted;
            res.last_frame = fin_cap.value.clone();
            (void)ctx.touch->up(0);
            res.cancelled = true;
            res.cast_released = false;
        } else {
            cancel_cast(/*already_invalid=*/true);
            res.cast_rejected = true;
            res.status = AimCastStatus::CastRejected;
        }
    } else if (strict_hit || dashed_cancel_abort ||
               (has_live_fish_fn &&
                (fish_miss_ticks >= 6 || (ctx.clock->now_s() - last_real_fish_obs_t) > 2.2))) {
        // 全程从未见到任何抛竿圈（none_frames>0 且从未记录有效浮标）说明手指未进入抛竿态；若向右上 (1218,336) 斜拖 190px，
        // 会把右侧镜头直接抬成平视天空导致白线与水面全丢，此时直接抬手松开即可。
        const bool never_saw_reticle =
            (dbg_none_frames > 0 && last_seen_state == BobberState::None &&
             res.final_bobber.x == 0 && res.final_bobber.y == 0);
        bool precancel_solid_release = false;
        if (!never_saw_reticle && !dashed_cancel_abort && last_seen_state == BobberState::Hit &&
            res.final_bobber.x > 0 && res.final_bobber.y > 0) {
            auto fin_cap = ctx.frames->capture();
            if (fin_cap.ok() && !fin_cap.value.empty()) {
                const BobberHit cbh = detect_bobber_now(fin_cap.value.view(), res.final_bobber);
                if (cbh.state == BobberState::Hit &&
                    cbh.ai_used && cbh.ai_label == ReticleClass::Solid && cbh.ai_confidence >= 0.80) {
                    res.final_bobber = cbh.center;
                    precancel_solid_release = !authorize_release ||
                                              authorize_release(fin_cap.value.view(), res.final_bobber);
                }
            }
        }
        if (precancel_solid_release && ctx.touch->up(0)) {
            res.cast_released = true;
            res.hit_fish = true;
            res.status = AimCastStatus::Released;
            PETIT_DBG_LOG(ctx, "[AIM] PreCancelSolidRelease bob=(" + std::to_string(res.final_bobber.x) + "," +
                                   std::to_string(res.final_bobber.y) + ")");
        } else {
            cancel_cast(/*already_invalid=*/never_saw_reticle);
            res.status = AimCastStatus::Cancelled;
        }
    } else {
        if (!ctx.touch->up(0)) {
            ctx.touch->release_all();
            res.cancelled = true;
            res.cast_released = false;
            res.status = AimCastStatus::Cancelled;
        } else {
            res.cast_released = true;
            res.status = AimCastStatus::Released;
            // 吐竿落下那一刻：画面里同时有拌准圈与浮标落点，是抛竿环节最有价值的样本
            detail::emit_shot(ctx, "cast", "released", "cast_released");
        }
    }
    PETIT_DBG_LOG(ctx, "[AIM] Exit status=" + std::to_string(static_cast<int>(res.status)) +
                           " ms=" + std::to_string(static_cast<int>(std::lround((ctx.clock->now_s() - started) * 1000.0))) +
                           " frames=" + std::to_string(dbg_aim_frames) +
                           " none_frames=" + std::to_string(dbg_none_frames) +
                           " d_body=" + std::to_string(static_cast<int>(std::lround(last_d_body_720))) +
                           "px clamps(edge=" + std::to_string(edge_clamp_streak) +
                           ",mot=" + std::to_string(motion_clamp_streak) +
                           ",dist=" + std::to_string(dist_stall_streak) +
                           ") miss_ticks=" + std::to_string(fish_miss_ticks));
    return res;
}

std::optional<ReacquiredFish> reacquire_nearby_fish(
    TaskContext& ctx,
    const FishShadow& original_target,
    const std::function<std::vector<FishShadow>(const ImageView&)>& detect_fn,
    const Image* first_frame,
    double search_radius_px_720,
    int max_frames,
    double interval_s) {
    if (!ctx.frames || !ctx.clock || !ctx.mapper || !detect_fn) {
        return std::nullopt;
    }
    const double s = std::max(0.25, ctx.mapper->scale());
    const int attempts = std::max(1, max_frames);

    for (int attempt = 0; attempt < attempts; ++attempt) {
        if (attempt > 0 && interval_s > 0.0) {
            ctx.clock->sleep_s(interval_s);
        }
        if (ctx.should_stop()) {
            return std::nullopt;
        }
        Image frame;
        if (attempt == 0 && first_frame != nullptr && !first_frame->empty()) {
            frame = first_frame->clone();
        } else {
            auto cap = ctx.frames->capture();
            if (!cap.ok()) return std::nullopt;
            frame = std::move(cap.value);
        }

        const auto cands = detect_fn(frame.view());
        const FishShadow* best = nullptr;
        double best_dist = search_radius_px_720 + 1.0;
        for (const auto& f : cands) {
            if (f.is_gold != original_target.is_gold) {
                continue;
            }
            const double d_720 = std::hypot(static_cast<double>(f.cx - original_target.cx),
                                            static_cast<double>(f.cy - original_target.cy)) / s;
            if (d_720 <= search_radius_px_720 && d_720 < best_dist) {
                best_dist = d_720;
                best = &f;
            }
        }
        if (best != nullptr) {
            return ReacquiredFish{*best, std::move(frame)};
        }
    }
    return std::nullopt;
}

namespace detail {

bool two_frame_competitor_check(TaskContext& ctx,
                                const ImageView& frame1,
                                const ImageView& canal_small,
                                double interval_s,
                                std::optional<Point> self_bobber) {
    const auto h1 = detect_bazaar_competitor(frame1, canal_small, self_bobber);
    if (!h1.detected) return false;
    ctx.clock->sleep_s(interval_s);
    auto c2 = ctx.frames->capture();
    if (!c2.ok()) return false;
    const auto h2 = detect_bazaar_competitor(c2.value.view(), canal_small, self_bobber);
    if (!h2.detected || h2.is_bobber != h1.is_bobber) return false;
    const double s = std::max(0.25, ctx.mapper->scale());
    return std::hypot(h2.center.x - h1.center.x, h2.center.y - h1.center.y) <= 120.0 * s;
}

AimCastResult aim_and_cast_reticle(TaskContext& ctx,
                                   Point target_xy,
                                   double fallback_hold_s,
                                   double timeout_s,
                                   bool strict_hit,
                                   bool cancel_down,
                                   OceanSide coast_side,
                                   bool guard_competitor,
                                   const ImageView& canal_mask_small) {
    const AimCastOutcome o = aim_and_cast_reticle_guarded(
        ctx, target_xy, fallback_hold_s, timeout_s, strict_hit, cancel_down,
        coast_side, guard_competitor, canal_mask_small);
    AimCastResult r{};
    r.cast_released = o.cast_released;
    r.hit_fish = o.hit_fish;
    r.clamped = o.clamped;
    r.cancelled = o.cancelled;
    r.competitor_aborted = o.competitor_aborted;
    r.final_bobber = o.final_bobber;
    return r;
}

} // namespace detail

// ---- AutoReel（手动抛竿·自动提竿收线） ----

AutoReelConfig AutoReelConfig::from_json(std::string_view json_text) {
    AutoReelConfig cfg{};
    if (json_text.empty()) return cfg;
    auto parsed = parse_json(json_text);
    if (!parsed.ok() || !parsed.value.is_object()) return cfg;
    const auto& obj = parsed.value;
    if (const auto* v = obj.find("max_catches"); v && v->is_number()) {
        cfg.max_catches = std::clamp(v->as_int(0), 0, 200);
    }
    if (const auto* v = obj.find("auto_eat"); v && v->is_bool()) cfg.auto_eat = v->as_bool();
    if (const auto* v = obj.find("ocr_catch_name"); v && v->is_bool()) cfg.ocr_catch_name = v->as_bool();
    if (const auto* v = obj.find("auto_radiant_screenshot"); v && v->is_bool()) {
        cfg.radiant_screenshot.enabled = v->as_bool();
    }
    if (const auto* v = obj.find("radiant_screenshot_dir"); v && v->is_string()) {
        cfg.radiant_screenshot.dir = v->as_string();
    }
    if (const auto* v = obj.find("radiant_screenshot_mask_uid"); v && v->is_bool()) {
        cfg.radiant_screenshot.mask_uid = v->as_bool();
    }
    if (const auto* v = obj.find("gentle_redline"); v && v->is_bool()) cfg.gentle_redline = v->as_bool();
    if (const auto* v = obj.find("reel_timeout_s"); v && v->is_number()) {
        cfg.reel_timeout_s = std::clamp(v->as_double(60.0), 15.0, 120.0);
    }
    return cfg;
}

FixedFishingResult run_auto_reel(TaskContext& ctx, const AutoReelConfig& cfg) {
    FixedFishingResult res{};
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper || !ctx.bite) {
        res.reason = FishingStopReason::CaptureFailed;
        res.message = "缺少必要依赖";
        return res;
    }

    IlluminantCache illum(IlluminantCache::kDefaultRefreshIntervalS);
    const double start_t = ctx.clock->now_s();
    double last_activity = start_t;
    double last_hb = start_t;
    int wait_frame_idx = 0;
    int radiant_catches = 0;
    constexpr int kSafetyRefineStride = 6;
    CastButtonWatcher btn_watcher;
    detail::emit_info(ctx, "开始自动提竿收线监听（目标=" +
                               (cfg.max_catches > 0 ? (std::to_string(cfg.max_catches) + " 条") : std::string("持续")) +
                               "，请手动抛竿）");

    detail::EatDiagnostics eat_diag{};
    detail::FishSessionMetricGuard session_guard(
        ctx, "auto_reel", "assist", start_t, [&]() {
            detail::FishSessionEndMetric m{};
            m.casts = res.casts_attempted;
            m.catches = res.total_catches;
            m.radiant_catches = radiant_catches;
            m.new_catches = res.new_catches;
            m.red_events = res.red_events;
            m.eats = res.eat_attempts;
            m.escaped = res.escaped;
            m.bite_timeouts = 0;
            m.reel_timeouts = res.reel_timeouts;
            m.timeouts = res.reel_timeouts;
            return m;
        });

    while (!ctx.should_stop()) {
        const double iter_start_s = ctx.clock->now_s();
        const double next_tick_s = iter_start_s + kWaitBiteFastPollS;
        if (cfg.max_catches > 0 && res.total_catches >= cfg.max_catches) {
            res.reason = FishingStopReason::CompletedMaxCasts;
            res.message = "已达目标上鱼数";
            break;
        }
        const double now_t = iter_start_s;
        if (cfg.max_idle_s > 0.0 && (now_t - last_activity) >= cfg.max_idle_s) {
            res.reason = FishingStopReason::Stopped;
            res.message = "长时间未检测到咬钩，空闲自动结束";
            break;
        }
        if (now_t - last_hb >= 20.0) {
            last_hb = now_t;
            detail::emit_info(ctx, "等待咬钩中（已上鱼 " + std::to_string(res.total_catches) +
                                       " 条，收线超时 " + std::to_string(res.reel_timeouts) +
                                       " 次，断线脱钩 " + std::to_string(res.escaped) + " 次）……");
        }
        auto cap = ctx.frames->capture();
        if (!cap.ok()) {
            res.reason = FishingStopReason::CaptureFailed;
            res.message = cap.error;
            break;
        }
        const ImageView fv = cap.value.view();
        const double post_cap_t = ctx.clock->now_s();
        // 咬钩检测优先于补食，避免鱼已上钩时强行点食物槽既吞食又错过提竿；
        // 与定点/巡海统一：30Hz 按钮小 ROI 黄波极速直通 + 按需 is_idle_hud 校验 + HSV 门控精搜。
        const int cur_frame_idx = wait_frame_idx++;
        const bool safety_refine = ((cur_frame_idx % kSafetyRefineStride) == 0);
        const CastButtonWatchResult btn = btn_watcher.step(fv, *ctx.mapper, post_cap_t);
        bool idle_checked = false;
        bool idle_now = false;
        auto check_idle_once = [&]() -> bool {
            if (!idle_checked) {
                idle_checked = true;
                idle_now = (ctx.hud_probe != nullptr && ctx.hud_probe->is_idle_hud(fv, *ctx.mapper));
            }
            return idle_now;
        };
        const bool bite_by_ring = btn.triggered && !check_idle_once();
        bool bite_by_icon = false;
        if (!bite_by_ring && ctx.bite->ready()) {
            const BiteGateResult gate =
                BiteDetector::evaluate_bite_gate(fv, *ctx.mapper, std::nullopt, /*sample_cast_ring=*/false);
            if (gate.bobber_triggered || btn.candidate || safety_refine) {
                bite_by_icon = ctx.bite->detect(fv, *ctx.mapper).has_value();
            }
        }
        if (bite_by_ring || bite_by_icon) {
            ++res.casts_attempted;
            last_activity = ctx.clock->now_s();
            last_hb = last_activity;
            detail::emit_info(ctx, bite_by_ring ? "主按钮小 ROI 黄波命中咬钩！开始自动收线控线……"
                                                : "检测到咬钩！开始自动收线控线……");
            FixedFishingConfig fcfg{};
            fcfg.reel_timeout_s = cfg.reel_timeout_s;
            fcfg.gentle_redline = cfg.gentle_redline;
            fcfg.ocr_catch_name = cfg.ocr_catch_name;
            ReelResult rr = run_reel_loop(ctx, fcfg, illum);
            btn_watcher.reset();
            res.red_events += rr.red_events;
            res.pulse_taps += rr.pulse_taps;
            if (rr.outcome == ReelOutcome::Caught || rr.outcome == ReelOutcome::NewCatch) {
                detail::SettleReelOptions sopts{};
                sopts.ocr_catch_name = cfg.ocr_catch_name;
                sopts.radiant_screenshot = false;
                sopts.strict_pond_result = false;
                sopts.max_dialogue_dismiss_clicks = 6;
                sopts.dialogue_dismiss_sleep_s = 0.40;
                const detail::SettleReelResult settled = detail::settle_reel_outcome(ctx, rr, sopts);
                if (settled.outcome == detail::SettledReelOutcome::Stopped) {
                    res.reason = FishingStopReason::Stopped;
                    res.message = "已手动停止";
                    break;
                }
                if (settled.outcome != detail::SettledReelOutcome::Caught) {
                    ++res.escaped;
                    detail::emit_warn(ctx, settled.confirmed_by_line_snap_ocr
                                               ? "检测到断线/脱钩提示，不计入钓获条数"
                                               : "收竿未检测到有效渔获提示，按断线/脱钩处理不计入钓获条数");
                    ctx.clock->sleep_s(0.35);
                    continue;
                }
                ++res.total_catches;
                if (settled.is_new_catch) ++res.new_catches;
                const std::optional<std::string> fish_name = cfg.ocr_catch_name ? settled.fish_name : std::nullopt;
                if (fish_name.has_value()) res.harvest_counts[*fish_name] += 1;
                if (settled.is_radiant) ++radiant_catches;
                const std::string display_name =
                    fish_name.has_value()
                        ? *fish_name
                        : std::string(cfg.ocr_catch_name ? "已上鱼（待图鉴识别）" : "已上鱼（未开启鱼名识别）");
                detail::emit_ok(ctx, "上鱼：" + display_name +
                                         (settled.is_radiant ? "【焕彩】" : "") +
                                         (settled.is_new_catch ? "（新图鉴！）" : "") +
                                         "｜累计 " + std::to_string(res.total_catches) + " 条（红线 " +
                                         std::to_string(res.red_events) + "）");
                detail::FishCatchMetric cm{};
                cm.task = session_guard.task();
                cm.mode = session_guard.mode();
                cm.session_id = session_guard.session_id();
                cm.fish_name = fish_name.value_or("");
                cm.is_radiant = settled.is_radiant;
                cm.is_new = settled.is_new_catch;
                cm.is_gold_shadow = false;
                cm.casts = res.casts_attempted;
                cm.catches = res.total_catches;
                cm.red_events = res.red_events;
                cm.eats = res.eat_attempts;
                cm.escaped = res.escaped;
                cm.bite_timeouts = 0;
                cm.reel_timeouts = res.reel_timeouts;
                cm.timeouts = res.reel_timeouts;
                cm.duration_s = session_guard.elapsed_s();
                detail::emit_fish_catch(ctx, cm);
            } else if (rr.outcome == ReelOutcome::Stopped) {
                res.reason = FishingStopReason::Stopped;
                res.message = "已手动停止";
                break;
            } else if (rr.outcome == ReelOutcome::CaptureFailed) {
                res.reason = FishingStopReason::CaptureFailed;
                res.message = "收线过程中截屏失败";
                break;
            } else if (rr.outcome == ReelOutcome::Timeout) {
                ++res.reel_timeouts;
                detail::emit_fish_cast_result(ctx, "auto_reel", "auto_reel", session_guard.session_id(),
                                              "reel_timeout", 0, 0, res.reel_timeouts);
                detail::emit_warn(ctx, "收线拉鱼超时，鱼已脱钩（累计收线超时 " + std::to_string(res.reel_timeouts) + " 次）");
            }
            ctx.clock->sleep_s(0.35);
            continue;
        }
        if (cfg.auto_eat && ctx.food && (cur_frame_idx % kSafetyRefineStride) == 0 &&
            is_pre_eat_hud_ready(ctx, fv, /*require_idle_hud=*/true)) {
            const auto fst = ctx.food->inspect(fv, *ctx.mapper);
            if (fst.hunger_zero || fst.low_stamina_toast) {
                AutoEatConfig ecfg{};
                ecfg.defer_when_slot_hidden = false;
                const bool force_eat = fst.low_stamina_toast && !fst.hunger_zero;
                bool pre_blocked = false;
                const auto er = run_safe_eat_guarded(ctx, ecfg, force_eat, 2.6, 0.12, &pre_blocked);
                res.eat_attempts += er.attempts;
                if (!pre_blocked) {
                    if (er.outcome == EatOutcome::Stopped) {
                        res.reason = FishingStopReason::Stopped;
                        res.message = er.message;
                        break;
                    }
                    if (er.outcome == EatOutcome::NoFoodConfigured) {
                        eat_diag.set(detail::classify_eat_stop_reason(er, false, cfg.auto_eat));
                        res.reason = FishingStopReason::OutOfStaminaNoFood;
                        res.message = detail::eat_stop_reason_cn(eat_diag.reason);
                        break;
                    }
                    if (er.outcome == EatOutcome::CircuitBroken) {
                        eat_diag.set(detail::classify_eat_stop_reason(er, false, cfg.auto_eat));
                        res.reason = FishingStopReason::EatCircuitBroken;
                        res.message = detail::eat_stop_reason_cn(eat_diag.reason);
                        break;
                    }
                    if (er.outcome == EatOutcome::CaptureFailed) {
                        res.reason = FishingStopReason::CaptureFailed;
                        res.message = er.message;
                        break;
                    }
                }
            }
        }
        detail::sleep_until_deadline(ctx.clock, next_tick_s);
    }
    if (ctx.should_stop()) {
        res.reason = FishingStopReason::Stopped;
        res.message = "已手动停止";
    }
    if (res.message.empty()) {
        res.message = detail::fishing_stop_reason_cn(res.reason);
    }
    ctx.touch->release_all();
    res.summary = format_harvest_summary(res.harvest_counts, res.total_catches);
    if (radiant_catches > 0) {
        if (!res.summary.empty()) res.summary += "｜";
        res.summary += "【焕彩】×" + std::to_string(radiant_catches);
    }
    session_guard.finish(detail::fishing_stop_reason_to_metric_status(res.reason),
                         detail::resolve_fishing_interrupt_reason(res.reason, eat_diag.reason));
    return res;
}

// ---- PatrolFishingConfig & S1 首次触控前校验 / PiConfigAck v2 ----

namespace {

constexpr std::array<std::uint32_t, 64> kPatrolSha256K = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
};

inline std::uint32_t patrol_rotr32(std::uint32_t x, unsigned n) {
    return (x >> n) | (x << (32u - n));
}

class PatrolSha256 {
public:
    PatrolSha256() {
        h_ = {0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
              0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};
    }

    void update(const void* data, std::size_t len) {
        const auto* p = static_cast<const std::uint8_t*>(data);
        total_len_ += len;
        while (len > 0) {
            const std::size_t take = std::min(len, buffer_.size() - buffer_len_);
            std::memcpy(buffer_.data() + buffer_len_, p, take);
            buffer_len_ += take;
            p += take;
            len -= take;
            if (buffer_len_ == buffer_.size()) {
                compress(buffer_.data());
                buffer_len_ = 0;
            }
        }
    }

    std::array<std::uint8_t, 32> finish() {
        const std::uint64_t bit_len = total_len_ * 8u;
        buffer_[buffer_len_++] = 0x80u;
        if (buffer_len_ > 56u) {
            while (buffer_len_ < 64u) buffer_[buffer_len_++] = 0;
            compress(buffer_.data());
            buffer_len_ = 0;
        }
        while (buffer_len_ < 56u) buffer_[buffer_len_++] = 0;
        for (int i = 7; i >= 0; --i) {
            buffer_[buffer_len_++] = static_cast<std::uint8_t>((bit_len >> (i * 8)) & 0xFFu);
        }
        compress(buffer_.data());
        std::array<std::uint8_t, 32> out{};
        for (std::size_t i = 0; i < 8; ++i) {
            const std::uint32_t v = h_[i];
            out[i * 4 + 0] = static_cast<std::uint8_t>((v >> 24) & 0xFFu);
            out[i * 4 + 1] = static_cast<std::uint8_t>((v >> 16) & 0xFFu);
            out[i * 4 + 2] = static_cast<std::uint8_t>((v >> 8) & 0xFFu);
            out[i * 4 + 3] = static_cast<std::uint8_t>(v & 0xFFu);
        }
        return out;
    }

private:
    void compress(const std::uint8_t* block) {
        std::array<std::uint32_t, 64> w{};
        for (int i = 0; i < 16; ++i) {
            w[static_cast<std::size_t>(i)] =
                (static_cast<std::uint32_t>(block[i * 4]) << 24) |
                (static_cast<std::uint32_t>(block[i * 4 + 1]) << 16) |
                (static_cast<std::uint32_t>(block[i * 4 + 2]) << 8) |
                static_cast<std::uint32_t>(block[i * 4 + 3]);
        }
        for (int i = 16; i < 64; ++i) {
            const std::uint32_t s0 = patrol_rotr32(w[static_cast<std::size_t>(i - 15)], 7) ^
                                     patrol_rotr32(w[static_cast<std::size_t>(i - 15)], 18) ^
                                     (w[static_cast<std::size_t>(i - 15)] >> 3);
            const std::uint32_t s1 = patrol_rotr32(w[static_cast<std::size_t>(i - 2)], 17) ^
                                     patrol_rotr32(w[static_cast<std::size_t>(i - 2)], 19) ^
                                     (w[static_cast<std::size_t>(i - 2)] >> 10);
            w[static_cast<std::size_t>(i)] =
                w[static_cast<std::size_t>(i - 16)] + s0 + w[static_cast<std::size_t>(i - 7)] + s1;
        }
        std::uint32_t a = h_[0], b = h_[1], c = h_[2], d = h_[3];
        std::uint32_t e = h_[4], f = h_[5], g = h_[6], h = h_[7];
        for (int i = 0; i < 64; ++i) {
            const std::uint32_t S1 = patrol_rotr32(e, 6) ^ patrol_rotr32(e, 11) ^ patrol_rotr32(e, 25);
            const std::uint32_t ch = (e & f) ^ (~e & g);
            const std::uint32_t temp1 = h + S1 + ch + kPatrolSha256K[static_cast<std::size_t>(i)] +
                                        w[static_cast<std::size_t>(i)];
            const std::uint32_t S0 = patrol_rotr32(a, 2) ^ patrol_rotr32(a, 13) ^ patrol_rotr32(a, 22);
            const std::uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            const std::uint32_t temp2 = S0 + maj;
            h = g;
            g = f;
            f = e;
            e = d + temp1;
            d = c;
            c = b;
            b = a;
            a = temp1 + temp2;
        }
        h_[0] += a;
        h_[1] += b;
        h_[2] += c;
        h_[3] += d;
        h_[4] += e;
        h_[5] += f;
        h_[6] += g;
        h_[7] += h;
    }

    std::array<std::uint32_t, 8> h_{};
    std::array<std::uint8_t, 64> buffer_{};
    std::size_t buffer_len_ = 0;
    std::uint64_t total_len_ = 0;
};

std::string read_stamp_str_field(const JsonValue& stamp, std::string_view camel, std::string_view snake) {
    if (const auto* v = stamp.find(camel); v && v->is_string()) return v->as_string();
    if (const auto* v = stamp.find(snake); v && v->is_string()) return v->as_string();
    return {};
}

std::optional<int> read_stamp_int_field(const JsonValue& stamp, std::string_view camel, std::string_view snake) {
    const JsonValue* v = stamp.find(camel);
    if (!v) v = stamp.find(snake);
    if (!v || !v->is_number()) return std::nullopt;
    const double d = v->as_double(0.0);
    if (!std::isfinite(d) || std::abs(d - std::round(d)) > 1e-9) return std::nullopt;
    return static_cast<int>(std::llround(d));
}

JsonValue build_patrol_semantic_values_obj(const PatrolFishingConfig& cfg, std::string_view action_name) {
    const std::string eff_action =
        action_name.empty() ? std::string("PetitCoastalFishing") : std::string(action_name);
    const std::string norm_patrol_mode = (cfg.patrol_mode == "one_way") ? "one_way" : "loop";
    const std::string norm_shore_mode = (cfg.shore_mode == "legacy_1d") ? "legacy_1d" : "contour_2d";
    const int eff_max_catches = cfg.effective_max_catches();

    // 16 键严格对齐 S1/SP-01 跨端语义子集契约：仅 string/bool/int、零浮点，JsonValue::Object 自动按 ASCII 升序序列化。
    JsonValue obj = JsonValue::object();
    obj.set("action", eff_action);
    obj.set("auto_claim_footprints", cfg.effective_auto_claim_footprints());
    obj.set("catch_limit_active", !cfg.patrol_only && (eff_max_catches > 0));
    obj.set("continuous_sprint", cfg.effective_continuous_sprint());
    obj.set("custom_stop", cfg.custom_stop);
    obj.set("effective_auto_nav_to_coast", cfg.effective_auto_nav_to_coast());
    obj.set("effective_max_catches", eff_max_catches);
    obj.set("effective_patrol_seconds", cfg.effective_patrol_seconds());
    obj.set("effective_use_cached_map", cfg.effective_use_cached_map());
    obj.set("effective_use_map", cfg.effective_use_map());
    obj.set("patrol_mode", norm_patrol_mode);
    obj.set("patrol_only", cfg.patrol_only);
    obj.set("schema_version", 2);
    obj.set("shore_mode", norm_shore_mode);
    obj.set("use_map", cfg.use_map);
    obj.set("use_onnx", cfg.use_onnx);
    return obj;
}

bool is_whitespace_only(std::string_view sv) {
    for (unsigned char ch : sv) {
        if (ch != ' ' && ch != '\t' && ch != '\r' && ch != '\n') return false;
    }
    return true;
}

} // namespace

std::string sha256_hex_lower(std::string_view data) {
    PatrolSha256 sha;
    sha.update(data.data(), data.size());
    const auto digest = sha.finish();
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(64);
    for (std::uint8_t byte : digest) {
        out.push_back(kHex[(byte >> 4) & 0x0Fu]);
        out.push_back(kHex[byte & 0x0Fu]);
    }
    return out;
}

std::string format_patrol_semantic_values_json(const PatrolFishingConfig& cfg, std::string_view action_name) {
    return build_patrol_semantic_values_obj(cfg, action_name).dump();
}

namespace {

void apply_pier_tuning_json_obj(const JsonValue& obj, PierBypassTuningConfig& dst) {
    if (!obj.is_object()) return;
    auto rd_bool = [&](std::string_view k, bool& out) {
        if (const auto* v = obj.find(k); v && v->is_bool()) out = v->as_bool();
    };
    auto rd_int = [&](std::string_view k, int lo, int hi, int& out) {
        if (const auto* v = obj.find(k); v && v->is_number()) {
            out = std::clamp(v->as_int(out), lo, hi);
        }
    };
    auto rd_dbl = [&](std::string_view k, double lo, double hi, double& out) {
        if (const auto* v = obj.find(k); v && v->is_number()) {
            const double d = v->as_double(out);
            if (std::isfinite(d)) out = std::clamp(d, lo, hi);
        }
    };
    rd_bool("texture_filter_enabled", dst.texture_filter_enabled);
    rd_int("texture_grad_thr", 2, 60, dst.texture_grad_thr);
    rd_dbl("texture_min_grad_ratio", 0.0, 0.80, dst.texture_min_grad_ratio);
    rd_int("texture_min_comp_area_720", 500, 30000, dst.texture_min_comp_area_720);

    rd_dbl("tidal_ratio_guard", 0.05, 0.90, dst.tidal_ratio_guard);
    rd_int("tidal_ahead_min_px", 4000, 120000, dst.tidal_ahead_min_px);
    rd_int("tidal_feet_min_px", 2000, 60000, dst.tidal_feet_min_px);
    rd_int("under_feet_min_px", 1500, 50000, dst.under_feet_min_px);
    rd_int("eff_feet_min_px", 1500, 50000, dst.eff_feet_min_px);
    rd_int("eff_feet_front_min_px", 1000, 40000, dst.eff_feet_front_min_px);
    rd_int("ahead_min_px", 4000, 80000, dst.ahead_min_px);
    rd_int("total_min_px", 6000, 120000, dst.total_min_px);
    rd_int("total_ahead_min_px", 2000, 60000, dst.total_ahead_min_px);

    rd_dbl("phase1_deadline_s", 3.0, 30.0, dst.phase1_deadline_s);
    rd_dbl("phase1_wide_deadline_s", 5.0, 40.0, dst.phase1_wide_deadline_s);
    rd_dbl("phase1_wide_blind_s", 1.0, 15.0, dst.phase1_wide_blind_s);
    rd_dbl("phase2_deadline_s", 2.0, 20.0, dst.phase2_deadline_s);
    rd_dbl("phase2_wide_deadline_s", 2.0, 25.0, dst.phase2_wide_deadline_s);
    rd_dbl("step_mag", 0.45, 1.0, dst.step_mag);
    rd_dbl("inland_grass_abort", 0.05, 0.85, dst.inland_grass_abort);
    rd_dbl("inland_snow_abort", 0.05, 0.85, dst.inland_snow_abort);
    rd_dbl("inland_sand_floor", 0.0, 0.40, dst.inland_sand_floor);
    rd_dbl("inland_low_sand_grass_abort", 0.02, 0.70, dst.inland_low_sand_grass_abort);
    rd_dbl("inland_low_sand_snow_abort", 0.02, 0.70, dst.inland_low_sand_snow_abort);

    rd_bool("pure_yaw_steer_enabled", dst.pure_yaw_steer_enabled);
    rd_dbl("pure_yaw_hug_walk_deg", 0.0, 45.0, dst.pure_yaw_hug_walk_deg);
    rd_dbl("pure_yaw_aw_turn_thresh", 0.08, 0.65, dst.pure_yaw_aw_turn_thresh);
    rd_dbl("pure_yaw_target_offset_px", 0.0, 90.0, dst.pure_yaw_target_offset_px);
    rd_dbl("pure_yaw_target_ocean_ratio", 0.15, 0.55, dst.pure_yaw_target_ocean_ratio);
    rd_dbl("pure_yaw_k_bearing", 0.1, 4.0, dst.pure_yaw_k_bearing);
    rd_dbl("pure_yaw_k_dist", 0.05, 2.0, dst.pure_yaw_k_dist);
    rd_dbl("pure_yaw_k_ocean", 0.0, 300.0, dst.pure_yaw_k_ocean);
    rd_dbl("pure_yaw_max_dx", 8.0, 110.0, dst.pure_yaw_max_dx);
    rd_dbl("pure_yaw_max_inland_dx", 0.0, 80.0, dst.pure_yaw_max_inland_dx);
    rd_dbl("uturn_min_turn_px", 300.0, 1400.0, dst.uturn_min_turn_px);
    rd_dbl("uturn_fallback_yaw_px", 450.0, 1800.0, dst.uturn_fallback_yaw_px);
    rd_int("phase1_clear_total_max_px", 1000, 40000, dst.phase1_clear_total_max_px);
    rd_int("phase1_clear_side_max_px", 500, 20000, dst.phase1_clear_side_max_px);
    rd_dbl("v037_first_jump_frac", 0.50, 0.96, dst.v037_first_jump_frac);
    rd_dbl("v037_min_solid_conf", 0.40, 0.85, dst.v037_min_solid_conf);
    rd_dbl("v037_occluded_max_dist_720", 18.0, 140.0, dst.v037_occluded_max_dist_720);
    rd_bool("v037_require_real_fish_obs", dst.v037_require_real_fish_obs);
    rd_dbl("v037_release_max_drift_720", 4.0, 36.0, dst.v037_release_max_drift_720);
    rd_dbl("v037_nudge_settle_s", 0.04, 0.30, dst.v037_nudge_settle_s);
    rd_dbl("v037_release_max_dist_720", 12.0, 60.0, dst.v037_release_max_dist_720);
    rd_dbl("v037_micro_sweep_step_720", 6.0, 30.0, dst.v037_micro_sweep_step_720);
}

bool load_pier_tuning_file(const std::string& path, PierBypassTuningConfig& dst) {
    if (path.empty()) return false;
    std::ifstream ifs(path, std::ios::in | std::ios::binary);
    if (!ifs.is_open()) return false;
    std::ostringstream oss;
    oss << ifs.rdbuf();
    const std::string text = oss.str();
    if (text.empty()) return false;
    auto parsed = parse_json(text);
    if (!parsed.ok() || !parsed.value.is_object()) return false;
    if (const auto* nested = parsed.value.find("pier_tuning"); nested && nested->is_object()) {
        apply_pier_tuning_json_obj(*nested, dst);
    } else {
        apply_pier_tuning_json_obj(parsed.value, dst);
    }
    return true;
}

} // namespace

PierBypassTuningConfig resolve_effective_pier_tuning(const PierBypassTuningConfig& cfg,
                                                     std::string* out_source) {
    PierBypassTuningConfig eff = cfg;
    std::string src = "default";
    // 优先级：默认值 < 外部热更新 JSON 文件（/data/local/tmp/petit_pier_tuning.json 或自定义路径）< 单次任务 inline pier_tuning。
    std::string candidate_file = cfg.tuning_file;
    if (candidate_file.empty()) {
#if defined(__ANDROID__) && defined(PETIT_DEBUG_LOG)
        candidate_file = "/data/local/tmp/petit_pier_tuning.json";
#endif
    }
    if (!candidate_file.empty()) {
        PierBypassTuningConfig file_base{};
        if (load_pier_tuning_file(candidate_file, file_base)) {
            file_base.tuning_file = candidate_file;
            file_base.has_inline_override = cfg.has_inline_override;
            file_base.inline_override_json = cfg.inline_override_json;
            eff = file_base;
            src = "file:" + candidate_file;
            if (cfg.has_inline_override && !cfg.inline_override_json.empty()) {
                auto parsed = parse_json(cfg.inline_override_json);
                if (parsed.ok() && parsed.value.is_object()) {
                    apply_pier_tuning_json_obj(parsed.value, eff);
                    src += "+inline";
                }
            }
        } else if (cfg.has_inline_override) {
            src = "inline";
        }
    } else if (cfg.has_inline_override) {
        src = "inline";
    }
    if (out_source != nullptr) *out_source = src;
    return eff;
}

PatrolFishingConfig PatrolFishingConfig::from_json(std::string_view json_text, double default_offset) {
    PatrolFishingConfig cfg{};
    cfg.offset_px_720 = default_offset;
    if (json_text.empty()) return cfg;
    auto parsed = parse_json(json_text);
    if (!parsed.ok() || !parsed.value.is_object()) return cfg;
    const auto& obj = parsed.value;
    if (const auto* v = obj.find("max_catches"); v && v->is_number()) {
        cfg.max_catches = std::clamp(v->as_int(20), 0, 200);
    }
    if (const auto* v = obj.find("patrol_minutes"); v && v->is_number()) {
        cfg.patrol_minutes = std::clamp(v->as_double(15.0), 0.1, 180.0);
    }
    if (const auto* v = obj.find("patrol_mode"); v && v->is_string() && !v->as_string().empty()) {
        cfg.patrol_mode = v->as_string();
    }
    if (const auto* v = obj.find("shore_mode"); v && v->is_string() && !v->as_string().empty()) {
        cfg.shore_mode = (v->as_string() == "legacy_1d") ? "legacy_1d" : "contour_2d";
    }
    if (const auto* v = obj.find("contour_offset_px"); v && v->is_number()) {
        cfg.contour_offset_px_720 = std::clamp(v->as_double(55.0), 45.0, 220.0);
    }
    if (const auto* v = obj.find("target_quality"); v && v->is_string() && !v->as_string().empty()) {
        cfg.target_quality = v->as_string();
    }
    if (const auto* v = obj.find("cast_strategy"); v && v->is_string() && !v->as_string().empty()) {
        CastStrategy parsed_strategy = cfg.cast_strategy;
        if (try_parse_cast_strategy(v->as_string(), parsed_strategy, /*allow_normalize=*/true)) {
            cfg.cast_strategy = parsed_strategy;
        }
    }
    if (const auto* v = obj.find("avoid_competition"); v && v->is_bool()) cfg.avoid_competition = v->as_bool();
    if (const auto* v = obj.find("auto_eat"); v && v->is_bool()) cfg.auto_eat = v->as_bool();
    if (const auto* v = obj.find("auto_resupply_food"); v && v->is_bool()) {
        cfg.auto_resupply_food = v->as_bool();
    }
    if (const auto* v = obj.find("resupply_recipe"); v && v->is_string() && !v->as_string().empty()) {
        cfg.resupply_recipe = v->as_string();
    }
    if (const auto* v = obj.find("resupply_shop_loops"); v && v->is_number()) {
        cfg.resupply_shop_loops = std::clamp(v->as_int(10), 1, 50);
    }
    if (const auto* v = obj.find("resupply_max_quality"); v && v->is_string() && !v->as_string().empty()) {
        cfg.resupply_max_quality = v->as_string();
    }
    if (const auto* v = obj.find("max_resupplies"); v && v->is_number()) {
        cfg.max_resupplies = std::clamp(v->as_int(3), 1, 10);
    }
    if (const auto* v = obj.find("auto_claim_footprints"); v && v->is_bool()) cfg.auto_claim_footprints = v->as_bool();
    parse_footprints_schedule_json(obj, cfg.footprints_schedule);
    if (const auto* v = obj.find("custom_stop"); v && v->is_bool()) cfg.custom_stop = v->as_bool();
    auto parse_non_neg_double = [](const JsonValue* v) -> double {
        if (!v) return 0.0;
        if (v->is_number()) return std::max(0.0, v->as_double(0.0));
        if (v->is_string() && !v->as_string().empty()) {
            try { return std::max(0.0, std::stod(v->as_string())); } catch (...) { return 0.0; }
        }
        return 0.0;
    };
    if (const auto* v = obj.find("custom_target_catches")) {
        cfg.custom_target_catches = std::clamp(static_cast<int>(std::lround(parse_non_neg_double(v))), 0, 999);
    }
    if (const auto* v = obj.find("custom_max_duration_minutes")) {
        cfg.custom_max_duration_minutes = std::clamp(parse_non_neg_double(v), 0.0, 1440.0);
    }
    if (const auto* v = obj.find("no_catch_stop_minutes")) {
        cfg.no_catch_stop_minutes = std::clamp(static_cast<int>(std::lround(parse_non_neg_double(v))), 0, 999);
    }
    if (const auto* v = obj.find("ocr_catch_name"); v && v->is_bool()) cfg.ocr_catch_name = v->as_bool();
    if (const auto* v = obj.find("auto_radiant_screenshot"); v && v->is_bool()) {
        cfg.radiant_screenshot.enabled = v->as_bool();
    }
    if (const auto* v = obj.find("radiant_screenshot_dir"); v && v->is_string()) {
        cfg.radiant_screenshot.dir = v->as_string();
    }
    if (const auto* v = obj.find("radiant_screenshot_mask_uid"); v && v->is_bool()) {
        cfg.radiant_screenshot.mask_uid = v->as_bool();
    }
    if (const auto* v = obj.find("gentle_redline"); v && v->is_bool()) cfg.gentle_redline = v->as_bool();
    if (const auto* v = obj.find("use_knock_audio"); v && v->is_bool()) cfg.use_knock_audio = v->as_bool();
    if (const auto* v = obj.find("bite_timeout_s"); v && v->is_number()) {
        cfg.bite_timeout_s = std::clamp(v->as_double(20.0), 8.0, 40.0);
    }
    if (const auto* v = obj.find("reel_timeout_s"); v && v->is_number()) {
        cfg.reel_timeout_s = std::clamp(v->as_double(60.0), 15.0, 120.0);
    }
    if (const auto* v = obj.find("use_onnx"); v && v->is_bool()) cfg.use_onnx = v->as_bool();
    if (const auto* v = obj.find("patrol_only"); v && v->is_bool()) cfg.patrol_only = v->as_bool();
    if (const auto* v = obj.find("use_map"); v && v->is_bool()) cfg.use_map = v->as_bool();
    if (const auto* v = obj.find("continuous_sprint"); v && v->is_bool()) {
        cfg.continuous_sprint = v->as_bool();
        cfg.sprint_mode = cfg.continuous_sprint ? PatrolSprintMode::Always : PatrolSprintMode::Off;
    }
    if (const auto* v = obj.find("sprint_mode"); v && v->is_string() && !v->as_string().empty()) {
        PatrolSprintMode parsed_sprint = cfg.sprint_mode;
        if (try_parse_patrol_sprint_mode(v->as_string(), parsed_sprint)) {
            cfg.sprint_mode = parsed_sprint;
            cfg.sprint_mode_explicit = true;
            cfg.continuous_sprint = (parsed_sprint != PatrolSprintMode::Off);
        }
    }
    if (const auto* v = obj.find("use_cached_map"); v && v->is_bool()) cfg.use_cached_map = v->as_bool();
    if (const auto* v = obj.find("island_id"); v && v->is_string()) cfg.island_id = v->as_string();
    if (const auto* v = obj.find("auto_nav_to_coast"); v && v->is_bool()) cfg.auto_nav_to_coast = v->as_bool();
    if (const auto* v = obj.find("enable_visit_unstuck"); v && v->is_bool()) cfg.enable_visit_unstuck = v->as_bool();
    if (const auto* v = obj.find("visit_star_code"); v && v->is_string()) cfg.visit_star_code = v->as_string();
    if (const auto* v = obj.find("auto_jump"); v && v->is_bool()) cfg.auto_jump = v->as_bool();
    if (const auto* v = obj.find("pier_tuning_file"); v && v->is_string()) {
        cfg.pier_tuning.tuning_file = v->as_string();
    }
    if (const auto* v = obj.find("pier_tuning"); v && v->is_object()) {
        apply_pier_tuning_json_obj(*v, cfg.pier_tuning);
        cfg.pier_tuning.has_inline_override = true;
        cfg.pier_tuning.inline_override_json = v->dump();
    }
    return cfg;
}

PatrolConfigValidationResult parse_and_validate_patrol_fishing_config(std::string_view json_text,
                                                                      double default_offset,
                                                                      std::string_view action_name) {
    PatrolConfigValidationResult res{};
    res.config.offset_px_720 = default_offset;

    auto reject = [&](std::string code, std::string reason) -> PatrolConfigValidationResult {
        res.ok = false;
        res.reject_code = std::move(code);
        res.reject_reason = std::move(reason);
        res.canonical_actual_values_json = format_patrol_semantic_values_json(res.config, action_name);
        res.semantic_hash = sha256_hex_lower(res.canonical_actual_values_json);
        return res;
    };

    if (is_whitespace_only(json_text)) {
        res.canonical_actual_values_json = format_patrol_semantic_values_json(res.config, action_name);
        res.semantic_hash = sha256_hex_lower(res.canonical_actual_values_json);
        return res;
    }

    auto parsed = parse_json(json_text);
    if (!parsed.ok() || !parsed.value.is_object()) {
        return reject("CONFIG_INVALID_JSON",
                      parsed.ok() ? "custom_action_param 必须为 JSON 对象" : ("JSON 解析失败: " + parsed.error));
    }
    const JsonValue& obj = parsed.value;

    // 先解析 _petit_stamp，确保即便后续字段校验拒收也能把 sessionId/taskInstanceId/sequence 回传给 Kotlin。
    if (const JsonValue* stamp_v = obj.find("_petit_stamp"); stamp_v != nullptr) {
        if (!stamp_v->is_object()) {
            return reject("CONFIG_TYPE_MISMATCH", "_petit_stamp 必须为 JSON 对象");
        }
        res.stamp.present = true;
        if (const auto sv = read_stamp_int_field(*stamp_v, "schemaVersion", "schema_version"); sv.has_value()) {
            res.stamp.schema_version = *sv;
        }
        res.stamp.session_id = read_stamp_str_field(*stamp_v, "sessionId", "session_id");
        res.stamp.task_instance_id = read_stamp_str_field(*stamp_v, "taskInstanceId", "task_instance_id");
        res.stamp.task_name = read_stamp_str_field(*stamp_v, "taskName", "task_name");
        res.stamp.entry_node = read_stamp_str_field(*stamp_v, "entryNode", "entry_node");
        res.stamp.action = read_stamp_str_field(*stamp_v, "action", "action");
        if (const auto seq = read_stamp_int_field(*stamp_v, "sequence", "sequence"); seq.has_value()) {
            res.stamp.sequence = *seq;
        }
        res.stamp.config_hash = read_stamp_str_field(*stamp_v, "configHash", "config_hash");
        res.stamp.semantic_hash = read_stamp_str_field(*stamp_v, "semanticHash", "semantic_hash");
        const JsonValue* req_po = stamp_v->find("requirePatrolOnly");
        if (!req_po) req_po = stamp_v->find("require_patrol_only");
        if (req_po != nullptr) {
            if (!req_po->is_bool()) {
                return reject("CONFIG_TYPE_MISMATCH", "_petit_stamp.requirePatrolOnly 必须为布尔值");
            }
            res.stamp.require_patrol_only = req_po->as_bool();
        }
    }

    auto read_strict_bool = [&](std::string_view key, bool& dst) -> bool {
        const JsonValue* v = obj.find(key);
        if (!v) return true;
        if (!v->is_bool()) {
            res.reject_code = "CONFIG_TYPE_MISMATCH";
            res.reject_reason = "字段 " + std::string(key) + " 必须为布尔类型";
            return false;
        }
        dst = v->as_bool();
        return true;
    };

    auto read_strict_int = [&](std::string_view key, int min_v, int max_v, int& dst) -> bool {
        const JsonValue* v = obj.find(key);
        if (!v) return true;
        if (!v->is_number()) {
            res.reject_code = "CONFIG_TYPE_MISMATCH";
            res.reject_reason = "字段 " + std::string(key) + " 必须为整数";
            return false;
        }
        const double d = v->as_double(0.0);
        if (!std::isfinite(d) || std::abs(d - std::round(d)) > 1e-9) {
            res.reject_code = "CONFIG_TYPE_MISMATCH";
            res.reject_reason = "字段 " + std::string(key) + " 必须为有限整数";
            return false;
        }
        const long long iv = std::llround(d);
        if (iv < min_v || iv > max_v) {
            res.reject_code = "CONFIG_OUT_OF_RANGE";
            res.reject_reason = "字段 " + std::string(key) + "=" + std::to_string(iv) +
                                " 超出允许范围 [" + std::to_string(min_v) + ", " + std::to_string(max_v) + "]";
            return false;
        }
        dst = static_cast<int>(iv);
        return true;
    };

    auto read_strict_double = [&](std::string_view key, double min_v, double max_v, double& dst) -> bool {
        const JsonValue* v = obj.find(key);
        if (!v) return true;
        if (!v->is_number()) {
            res.reject_code = "CONFIG_TYPE_MISMATCH";
            res.reject_reason = "字段 " + std::string(key) + " 必须为数值";
            return false;
        }
        const double d = v->as_double(0.0);
        if (!std::isfinite(d)) {
            res.reject_code = "CONFIG_TYPE_MISMATCH";
            res.reject_reason = "字段 " + std::string(key) + " 必须为有限数值";
            return false;
        }
        if (d < min_v || d > max_v) {
            res.reject_code = "CONFIG_OUT_OF_RANGE";
            res.reject_reason = "字段 " + std::string(key) + " 超出允许范围";
            return false;
        }
        dst = d;
        return true;
    };

    if (!read_strict_int("max_catches", 0, 200, res.config.max_catches) ||
        !read_strict_double("patrol_minutes", 0.1, 180.0, res.config.patrol_minutes) ||
        !read_strict_int("custom_target_catches", 0, 999, res.config.custom_target_catches) ||
        !read_strict_double("custom_max_duration_minutes", 0.0, 1440.0, res.config.custom_max_duration_minutes) ||
        !read_strict_int("no_catch_stop_minutes", 0, 999, res.config.no_catch_stop_minutes) ||
        !read_strict_double("bite_timeout_s", 8.0, 40.0, res.config.bite_timeout_s) ||
        !read_strict_double("reel_timeout_s", 15.0, 120.0, res.config.reel_timeout_s) ||
        !read_strict_double("contour_offset_px", 45.0, 220.0, res.config.contour_offset_px_720) ||
        !read_strict_bool("avoid_competition", res.config.avoid_competition) ||
        !read_strict_bool("auto_eat", res.config.auto_eat) ||
        !read_strict_bool("auto_claim_footprints", res.config.auto_claim_footprints) ||
        !read_strict_bool("custom_stop", res.config.custom_stop) ||
        !read_strict_bool("ocr_catch_name", res.config.ocr_catch_name) ||
        !read_strict_bool("auto_radiant_screenshot", res.config.radiant_screenshot.enabled) ||
        !read_strict_bool("radiant_screenshot_mask_uid", res.config.radiant_screenshot.mask_uid) ||
        !read_strict_bool("gentle_redline", res.config.gentle_redline) ||
        !read_strict_bool("use_knock_audio", res.config.use_knock_audio) ||
        !read_strict_bool("use_onnx", res.config.use_onnx) ||
        !read_strict_bool("patrol_only", res.config.patrol_only) ||
        !read_strict_bool("use_map", res.config.use_map) ||
        !read_strict_bool("continuous_sprint", res.config.continuous_sprint) ||
        !read_strict_bool("use_cached_map", res.config.use_cached_map) ||
        !read_strict_bool("auto_nav_to_coast", res.config.auto_nav_to_coast) ||
        !read_strict_bool("enable_visit_unstuck", res.config.enable_visit_unstuck) ||
        !read_strict_bool("auto_jump", res.config.auto_jump)) {
        return reject(res.reject_code, res.reject_reason);
    }
    parse_footprints_schedule_json(obj, res.config.footprints_schedule);

    res.config.sprint_mode = res.config.continuous_sprint ? PatrolSprintMode::Always : PatrolSprintMode::Off;
    if (const JsonValue* v = obj.find("sprint_mode"); v != nullptr) {
        if (!v->is_string()) {
            return reject("CONFIG_TYPE_MISMATCH", "字段 sprint_mode 必须为字符串");
        }
        PatrolSprintMode parsed_sprint = PatrolSprintMode::Always;
        if (!try_parse_patrol_sprint_mode(v->as_string(), parsed_sprint)) {
            return reject("CONFIG_INVALID_ENUM", "未知 sprint_mode=" + v->as_string());
        }
        res.config.sprint_mode = parsed_sprint;
        res.config.sprint_mode_explicit = true;
        res.config.continuous_sprint = (parsed_sprint != PatrolSprintMode::Off);
    }

    if (const JsonValue* v = obj.find("patrol_mode"); v != nullptr) {
        if (!v->is_string()) {
            return reject("CONFIG_TYPE_MISMATCH", "字段 patrol_mode 必须为字符串");
        }
        const std::string& m = v->as_string();
        if (m == "loop" || m == "one_way") {
            res.config.patrol_mode = m;
        } else {
            return reject("CONFIG_INVALID_ENUM", "未知 patrol_mode=" + m);
        }
    }

    if (const JsonValue* v = obj.find("shore_mode"); v != nullptr) {
        if (!v->is_string()) {
            return reject("CONFIG_TYPE_MISMATCH", "字段 shore_mode 必须为字符串");
        }
        const std::string& raw = v->as_string();
        if (raw == "contour_2d" || raw == "legacy_1d") {
            res.config.shore_mode = raw;
        } else {
            return reject("CONFIG_INVALID_ENUM", "未知 shore_mode=" + raw);
        }
    }

    if (const JsonValue* v = obj.find("target_quality"); v != nullptr) {
        if (!v->is_string()) {
            return reject("CONFIG_TYPE_MISMATCH", "字段 target_quality 必须为字符串");
        }
        const std::string& q = v->as_string();
        if (q != "all" && q != "gold_priority" && q != "small" && q != "medium" && q != "large" && q != "golden") {
            return reject("CONFIG_INVALID_ENUM", "未知 target_quality=" + q);
        }
        res.config.target_quality = q;
    }

    if (const JsonValue* v = obj.find("cast_strategy"); v != nullptr) {
        if (!v->is_string()) {
            return reject("CONFIG_TYPE_MISMATCH", "字段 cast_strategy 必须为字符串");
        }
        CastStrategy parsed_strategy = CastStrategy::V034Classic;
        if (!try_parse_cast_strategy(v->as_string(), parsed_strategy, /*allow_normalize=*/false)) {
            return reject("CONFIG_INVALID_ENUM", "未知 cast_strategy=" + v->as_string());
        }
        res.config.cast_strategy = parsed_strategy;
    }
    if (const JsonValue* v = obj.find("motion_lead"); v != nullptr) {
        if (!v->is_bool()) return reject("CONFIG_TYPE_MISMATCH", "字段 motion_lead 必须为布尔值");
        res.config.motion_lead = v->as_bool();
    }
    if (const JsonValue* v = obj.find("auto_calibrate_reticle"); v != nullptr) {
        if (!v->is_bool()) return reject("CONFIG_TYPE_MISMATCH", "字段 auto_calibrate_reticle 必须为布尔值");
        res.config.auto_calibrate_reticle = v->as_bool();
    }
    if (const JsonValue* v = obj.find("reticle_motion_lead"); v != nullptr) {
        if (!v->is_bool()) return reject("CONFIG_TYPE_MISMATCH", "字段 reticle_motion_lead 必须为布尔值");
        res.config.reticle_motion_lead = v->as_bool();
    }

    if (const JsonValue* v = obj.find("island_id"); v != nullptr) {
        if (!v->is_string()) return reject("CONFIG_TYPE_MISMATCH", "字段 island_id 必须为字符串");
        res.config.island_id = v->as_string();
    }
    if (const JsonValue* v = obj.find("visit_star_code"); v != nullptr) {
        if (!v->is_string()) return reject("CONFIG_TYPE_MISMATCH", "字段 visit_star_code 必须为字符串");
        res.config.visit_star_code = v->as_string();
    }
    if (const JsonValue* v = obj.find("radiant_screenshot_dir"); v != nullptr) {
        if (!v->is_string()) return reject("CONFIG_TYPE_MISMATCH", "字段 radiant_screenshot_dir 必须为字符串");
        res.config.radiant_screenshot.dir = v->as_string();
    }
    if (const JsonValue* v = obj.find("pier_tuning_file"); v != nullptr) {
        if (!v->is_string()) return reject("CONFIG_TYPE_MISMATCH", "字段 pier_tuning_file 必须为字符串");
        res.config.pier_tuning.tuning_file = v->as_string();
    }
    if (const JsonValue* v = obj.find("pier_tuning"); v != nullptr) {
        if (!v->is_object()) return reject("CONFIG_TYPE_MISMATCH", "字段 pier_tuning 必须为 JSON 对象");
        apply_pier_tuning_json_obj(*v, res.config.pier_tuning);
        res.config.pier_tuning.has_inline_override = true;
        res.config.pier_tuning.inline_override_json = v->dump();
    }

    res.canonical_actual_values_json = format_patrol_semantic_values_json(res.config, action_name);
    res.semantic_hash = sha256_hex_lower(res.canonical_actual_values_json);

    if (res.stamp.require_patrol_only.value_or(false) && !res.config.patrol_only) {
        return reject("CONFIG_PATROL_ONLY_VIOLATION",
                      "当前任务要求纯巡逻模式（patrol_only=true），拒绝在首次触控前运行 patrol_only=false");
    }
    if (!res.stamp.semantic_hash.empty() && res.stamp.semantic_hash != res.semantic_hash) {
        return reject("CONFIG_SEMANTIC_HASH_MISMATCH",
                      "C++ 实际解析语义哈希与下发期望不一致: expected=" + res.stamp.semantic_hash +
                          ", actual=" + res.semantic_hash);
    }
    return res;
}

std::optional<std::string> format_patrol_config_ack_v2_line(const PatrolConfigValidationResult& validation,
                                                            std::string_view action_name,
                                                            const PatrolConfigRuntimeMeta* runtime_meta) {
    if (!validation.stamp.present || validation.stamp.session_id.empty()) {
        return std::nullopt;
    }
    const std::string eff_action = !validation.stamp.action.empty()
                                       ? validation.stamp.action
                                       : (action_name.empty() ? std::string("PetitCoastalFishing")
                                                              : std::string(action_name));
    const std::string task_name = !validation.stamp.task_name.empty() ? validation.stamp.task_name : eff_action;

    JsonValue ack = JsonValue::object();
    ack.set("schemaVersion", 2);
    ack.set("sessionId", validation.stamp.session_id);
    ack.set("taskInstanceId", validation.stamp.task_instance_id);
    ack.set("taskName", task_name);
    ack.set("action", eff_action);
    ack.set("sequence", validation.stamp.sequence);
    ack.set("appliedConfigHash", validation.stamp.config_hash);
    ack.set("semanticHash", validation.semantic_hash);
    ack.set("ortAllowSpinningDisabled", petit::ort_allow_spinning_disabled());
    ack.set("accepted", validation.ok);
    ack.set("rejectCode", validation.reject_code);
    ack.set("rejectReason", validation.reject_reason);
    ack.set("actualValues", build_patrol_semantic_values_obj(validation.config, eff_action));

    std::string summary = eff_action + ":patrol_only=" + (validation.config.patrol_only ? "true" : "false") +
                          ",use_map=" + (validation.config.use_map ? "true" : "false") +
                          ",continuous_sprint=" + (validation.config.effective_continuous_sprint() ? "true" : "false") +
                          ",sprint_mode=" + patrol_sprint_mode_name(validation.config.effective_sprint_mode()) +
                          ",patrol_mode=" + validation.config.patrol_mode +
                          ",patrol_s=" + std::to_string(validation.config.effective_patrol_seconds()) +
                          ",use_onnx=" + (validation.config.use_onnx ? "true" : "false");
    if (runtime_meta != nullptr) {
        JsonValue rt = JsonValue::object();
        rt.set("coastal_seg_ready", runtime_meta->coastal_seg_ready);
        rt.set("contour_offset_px_720", runtime_meta->contour_offset_px_720);
        rt.set("touch_backend", runtime_meta->touch_backend);
        ack.set("runtimeMeta", std::move(rt));
        summary += ",coastal_seg_ready=" + std::string(runtime_meta->coastal_seg_ready ? "true" : "false") +
                   ",backend=" + runtime_meta->touch_backend;
    }
    ack.set("appliedSummary", summary);
    return std::string("@@PETIT:CONFIG_ACK@@ ") + ack.dump();
}

bool emit_patrol_config_ack_v2(const TaskContext& ctx,
                               const PatrolConfigValidationResult& validation,
                               std::string_view action_name,
                               const PatrolConfigRuntimeMeta* runtime_meta) {
    const auto line = format_patrol_config_ack_v2_line(validation, action_name, runtime_meta);
    if (!line.has_value()) {
        return false;
    }
    ctx.emit_log(*line);
    return true;
}

} // namespace petit
