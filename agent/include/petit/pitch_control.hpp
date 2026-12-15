#pragma once

#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "petit/image.hpp"
#include "petit/tasks.hpp"

namespace petit {

class VirtualJoystick;

// 镜头俯仰驱动方向：Down 压向顶部全俯视 (u=0.0)，Up 抬向天空仰视 (u=1.0)。
enum class PitchDirection {
    Down,
    Up,
};

// 背景光流采样区域：Full 全背景去 HUD/角色列；Lower 仅采下半区地面带 y∈[0.52,0.86] 免疫树冠近景反号视差。
enum class PitchZone {
    Full,
    Lower,
};

// 跨设备无参照俯仰角控制器参数（融合视觉静止双限幅 + 固定步幅行程归一化）。
struct PitchControlConfig {
    double nominal_fov_y_deg = 50.0;      // 用于将 720p 垂直光流折算为近似俯仰角 (°)
    double target_step_flow_px = 34.0;    // 标定自适应步幅的目标单步垂直光流 (720p px)
    double step_dy = 120.0;               // 默认单步垂直拖镜位移 (720p px)
    double min_step_dy = 16.0;            // 自适应最小步幅 (720p px)
    double max_step_dy = 130.0;           // 单段最大垂直拖镜幅度（不超过 VirtualJoystick::kMaxCameraSegDy720）
    double min_fine_dy = 6.0;             // 末步小数插值最小有效垂直拖拽 (720p px)
    double step_settle_s = 0.045;         // 每步拖镜后的画面稳定等待 (s)
    double stop_flow_px = 2.0;            // 判定到达机械限位/静止的 720p 垂直光流阈值
    double motion_detect_px = 2.5;        // 判定产生有效俯仰运动的最小垂直光流 (720p px)
    int stop_confirm_steps = 2;           // 连续低光流/静止步数达到该值即确认触及机械限位
    int max_limit_steps = 28;             // 单次顶限位最大步数上限（防死循环）
    double max_elapsed_s = 5.0;           // 单次操作单调时间上限（s，防死循环）
    double min_flow_confidence = 0.25;    // 低于此置信度视为光流不可信并触发安全回退
    double min_bg_texture_std = 8.0;      // 背景灰度标准差低于此值判定为纯色/天空低纹理
    double min_bg_vert_grad = 2.0;        // 背景垂直梯度低于此值判定缺垂直纹理（如纯竖条纹）
    // 移动端真机实测铁律极性：+1 表示 +dy 压向全俯视 (u=0.0)、-dy 抬向天空 (u=1.0)；-1 用于反相设备/单测。
    int down_drag_sign = +1;
    bool auto_detect_polarity = false;    // 移动端默认锁定已验证极性；标定或跨设备测试可按需开启下视野极性自检
    double invert_y_min_neg_flow_px = 35.0;
    double min_full_steps = 1.5;          // 有效双限位标定所需最小步数
    double boom_collision_min_steps = 3.0;
    double boom_collision_min_deg = 10.0;
};

// 帧间垂直背景位移测量结果（统一归一化到 720p 像素空间）。
// 符号约定：dy_720 > 0 表示背景向下移动（镜头向上抬向 u=1.0）；dy_720 < 0 表示背景向上移动（镜头向下压向 u=0.0）。
struct PitchFlowSample {
    double dy_720 = 0.0;
    double dx_720 = 0.0;
    double confidence = 0.0; // [0.0, 1.0]
    std::string method = "none"; // "patch_ncc" | "low_texture" | "none"
    int inliers = 0;
    int total_patches = 0;
    double mad_720 = 0.0;
    double pixel_mad = 0.0;
    double bg_std = 0.0;
    double bg_vert_grad = 0.0;

    bool usable(double min_conf = 0.25) const noexcept {
        return confidence >= min_conf && method != "none" && method != "low_texture";
    }
};

// 双限位全行程扫描中记录的单步遥测。
struct PitchSweepSample {
    int step_index = 0;
    double drag_dy = 0.0;
    double dy_720 = 0.0;
    double lower_dy_720 = 0.0;
    double cum_flow_px = 0.0;
    double cum_angle_deg = 0.0;
    double cum_steps = 0.0;
    double confidence = 0.0;
    double lower_confidence = 0.0;
    std::string method;
    bool at_limit = false;
};

// 单会话双限位俯仰标定产物。
struct PitchCalibration {
    bool valid = false;
    int down_drag_sign = +1;
    double step_dy = 120.0;
    double full_steps = 0.0;
    double full_flow_px = 0.0;
    double full_angle_deg = 0.0;
    double lower_net_flow_px = 0.0;
    double flow_per_step_px = 0.0;
    std::vector<double> profile_u;
    std::vector<double> profile_flow;
    std::vector<double> profile_steps;
    int bottom_drive_steps = 0;
    int top_sweep_steps = 0;
    bool boom_collision_suspected = false;
    std::vector<PitchSweepSample> sweep_samples;

    double target_steps_for_u(double u) const noexcept;
    double target_flow_for_u(double u) const noexcept;
};

// 单次驱动至机械限位的执行结果。
struct PitchDriveResult {
    bool reached_limit = false;
    bool timed_out = false;
    bool stopped = false;
    bool fell_back_untextured = false;
    int steps = 0;
    int valid_flow_steps = 0;
    double total_abs_drag_px = 0.0;
    double total_abs_flow_px = 0.0;
    double peak_abs_flow_px = 0.0;
    double elapsed_s = 0.0;
    Image final_frame;
    std::string reason;
};

// set_pitch 定位至目标归一化俯仰角 u ∈ [0.0, 1.0] 的执行结果。
struct PitchMoveResult {
    bool succeeded = false;
    double target_u = 0.0;
    double achieved_u = 0.0;
    double target_flow_px = 0.0;
    double achieved_flow_px = 0.0;
    bool reanchored = false;
    int steps_used = 0;
    double total_abs_drag_px = 0.0;
    int flow_fallback_steps = 0;
    bool hit_limit_early = false;
    double elapsed_s = 0.0;
    std::string reason;
};

// 可注入 I/O 回调，便于纯离线虚拟相机单测与真机 TaskContext+VirtualJoystick 无缝绑定。
struct PitchControlIO {
    std::function<bool(double dy_720)> send_dy;
    std::function<std::optional<Image>()> capture;
    std::function<void(double seconds)> sleep_s;
    std::function<double()> now_s;
    std::function<bool()> is_stopped;
};

// 将 720p 垂直光流近似换算为俯仰角变化 (°)。
double pitch_flow_px_to_angle_deg(double dy_720, double fov_y_deg = 50.0) noexcept;

// 生成屏蔽四周 HUD、触控区与中央角色列的二值背景掩膜（非 0 表示参与光流估计）。
Image build_pitch_background_mask(int width, int height, PitchZone zone = PitchZone::Full);

// 评估单帧去 HUD 背景区域的灰度标准差与垂直梯度均值（用于提前判定纯色/天空/无纵纹理回退）。
void inspect_pitch_background_texture(const ImageView& frame,
                                      double& out_bg_std,
                                      double& out_vert_grad,
                                      PitchZone zone = PitchZone::Full);

// 纯 C++20 无参照帧间垂直背景位移估计（零 OpenCV 依赖：自动屏蔽 HUD/角色列与低纹理块，
// 采用多块 ZNCC 粗精匹配 + 亚像素抛物线拟合 + 前后向一致性校验 + 中位数/MAD 鲁棒内点聚合）。
PitchFlowSample measure_vertical_pitch_shift(const ImageView& prev_frame,
                                             const ImageView& curr_frame,
                                             int expected_dir = 0,
                                             PitchZone zone = PitchZone::Full);

// 跨设备无参照第三人称俯仰角控制器。
class PitchController {
public:
    PitchController(PitchControlIO io, PitchControlConfig config = {});

    // 绑定到移动端 TaskContext + VirtualJoystick（严格沿用真机验证的 +dy 压向俯视极性）。
    static PitchController for_task(TaskContext& ctx,
                                    VirtualJoystick& stick,
                                    PitchControlConfig config = {});

    const PitchControlConfig& config() const noexcept { return config_; }
    const std::optional<PitchCalibration>& calibration() const noexcept { return calibration_; }
    std::optional<double> current_u() const noexcept { return current_u_; }

    // 沿指定方向驱动至机械限位（Down=全俯视 u=0.0, Up=全仰视 u=1.0），带饱和确认 + 步数与单调时长双上限。
    PitchDriveResult drive_to_limit(PitchDirection direction,
                                    const ImageView* initial_frame = nullptr,
                                    std::optional<int> down_drag_sign_override = std::nullopt,
                                    std::optional<double> step_dy_override = std::nullopt);

    // 执行完整双限位标定（u=0.0 <-> u=1.0），自动适配高/低灵敏度与树冠近景视差。
    std::optional<PitchCalibration> calibrate();

    // 移动至目标归一化俯仰角 target_u ∈ [0.0, 1.0]（reanchor=true 先压底归零消除累计漂移）。
    PitchMoveResult set_pitch(double target_u, bool reanchor = true);

private:
    bool stopped() const noexcept;
    double clock_now() const noexcept;
    void sleep_bounded(double seconds, double deadline_s) const;
    bool is_still(const PitchFlowSample& sample) const noexcept;
    double choose_step_dy(double probe_dy, double probe_abs_flow) const noexcept;

    PitchDriveResult drive_until_still(double signed_drag_dy,
                                       const Image& start_frame,
                                       double deadline_s);

    struct SweepRunResult {
        std::vector<PitchSweepSample> samples;
        double cum_flow_px = 0.0;
        double cum_angle_deg = 0.0;
        double lower_net_flow_px = 0.0;
        int lower_pos_steps = 0;
        int lower_neg_steps = 0;
        std::vector<double> active_flows;
        Image end_frame;
        bool ok = false;
    };

    SweepRunResult run_sweep(double signed_drag_dy, const Image& start_frame, double deadline_s);

    PitchControlIO io_;
    PitchControlConfig config_;
    std::optional<PitchCalibration> calibration_;
    std::optional<double> current_u_;
    std::optional<double> current_step_pos_;
};

} // namespace petit
