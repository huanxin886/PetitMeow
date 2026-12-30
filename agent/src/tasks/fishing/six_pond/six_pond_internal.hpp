#pragma once

#include <array>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

#include "petit/coastal_ai.hpp"
#include "petit/pond.hpp"
#include "petit/six_pond.hpp"
#include "petit/virtual_joystick.hpp"

namespace petit::six_pond::internal {

// 内部共享：按需解析 3 个六池所需 ONNX 模型（inland_seg_v7 / fish_det / reticle_cls），
// 即使 ModelRegistry::required_models_for_action 尚未登记也能真按需懒加载。
struct SixPondAiModels {
    const InlandSegmenterAI* inland_seg = nullptr;
    const FishDetectorOnnx* fish_det = nullptr;
    const ReticleClassifierAI* reticle_cls = nullptr;
};

SixPondAiModels resolve_ai_models(TaskContext& ctx, bool use_onnx);

// 内部共享：按帧率与可中断计时安全休眠；命中 ctx.should_stop() 或截止时间立即返回 false。
bool sleep_checked(TaskContext& ctx, double seconds, double deadline_s = 1e18);

// 内部共享：单次抓帧并校验非空与 16:9 比例；out_raw_frame 可选接收原始分辨率帧（供 HUD/OCR/ONNX 复用）。
struct CapturedSixFrame {
    bool ok = false;
    bool stopped = false;
    bool aspect_invalid = false;
    Image raw;      // 原始分辨率 BGR24
    Image norm_720; // 1280x720 归一化视图（raw 已是 1280x720 时同尺寸拷贝/复用）
    std::string error;
};

CapturedSixFrame capture_six_frame(TaskContext& ctx, bool require_aspect_16_9 = true);

// 内部共享：未检测到手持鱼竿时自动展开工具栏切竿并按上限复核重试（供钓鱼开局与校准共用）。
bool ensure_six_pond_rod_equipped(TaskContext& ctx,
                                  std::string_view context_label,
                                  double deadline_s = 1e18,
                                  int max_attempts = 2,
                                  bool* out_stopped = nullptr);

// 内部共享：在安全路径下将帧右下角 UID 涂黑后保存为脱敏 BMP（仅 six_debug 且 debug_root 非空时生效）。
void save_masked_debug_bmp(TaskContext& ctx,
                           const ImageView& frame_bgr,
                           std::string_view subdir,
                           std::string_view filename);

// 内部共享：安全检查两帧是否存在明显像素变化（用于双帧新鲜度判定，防同帧缓存重读）。
bool frames_visually_distinct(const ImageView& a, const ImageView& b) noexcept;

// 内部共享：到岸快照缓存（对齐上游 Landing）。
struct LandingSnapshot {
    int leg = 0;
    double timestamp_s = 0.0;
    Image frame_720;
    Image water_mask_small;
    double yaw_deg = 0.0;
    std::optional<PavementCorner> corner;
    int mark_720 = 0;

    bool usable(int current_leg, double now_s, const SixPondStation& station, bool stopped) const noexcept;
};

// 内部共享：纯移动端触控巡回执行器（零键盘依赖，严禁向 Display #0 发触控）。
// 由 SixPondFishing 和 SixPondCalibrate 共同复用，保证压顶视角、水平转镜、到岸验证、
// 侧移纠偏与 a1->a2 跨站移动共享同一套经过验证的移动端触控原语。
class SixPondNavigator {
public:
    SixPondNavigator(TaskContext& ctx,
                     VirtualJoystick& stick,
                     const SixPondAiModels& ai,
                     bool use_onnx,
                     bool enable_sprint,
                     bool six_debug,
                     double deadline_s = 1e18);

    double ppd() const noexcept { return ppd_; }
    void set_ppd(double ppd, bool calibrated = false) noexcept;
    std::optional<double> calibrated_ppd() const noexcept { return calibrated_ppd_; }
    // 当未加载离线校准档且在线转向累计 >=4 次有效采样时返回中位数 ppd（单次消费供自动落盘）。
    std::optional<double> take_converged_online_ppd();

    void apply_device_profile(const SixPondDeviceProfile& profile);
    std::pair<double, double> device_scales_for_pool(int pool_number) const noexcept;

    // 压至顶部全俯视角（复用本仓 PitchController::for_task，零键盘依赖）。
    bool pitch_to_top_down(bool initial = false);

    // 离散水平转镜（基于 VirtualJoystick::drag_camera 恒速无甩屏通道，dx_720 > 0 表示向右转）。
    bool burst_yaw(double dx_720, bool resume_move = false);

    // 闭环转镜指定角度（deg > 0 为顺时针右转；deg = 0 为回正到最近 90° 网格轴）。
    // 使用正交网格角 + 极坐标互相关在线估计灵敏度，响应 ctx.should_stop() 立即松指中止。
    Result<Image> turn_degrees(double deg, bool resume_move = false);

    // 连续捕获并读取当前正交网格角（最多 9 次尝试）。
    struct YawReadResult {
        bool ok = false;
        bool stopped = false;
        Image raw;
        Image norm_720;
        double yaw_deg = 0.0;
        std::string error;
    };
    YawReadResult read_heading();

    // 使用当前 inland_seg_v7（或回退纯 CV）分割水面，返回 320x180 水域掩膜与像素数。
    detail::PondSceneSegment segment_water(const ImageView& frame_raw) const;

    // 验证给定帧是否已稳定对准 station（优先白线角点 + 岸边 Canny 边缘，次选水面掩膜覆盖率）。
    bool verify_station(const SixPondStation& station,
                        int current_leg,
                        const ImageView& raw_frame,
                        const ImageView& norm_720,
                        LandingSnapshot* out_landing = nullptr,
                        bool log_wait = false,
                        std::optional<double> precomputed_yaw = std::nullopt);

    // 双池站位横向偏移估计与纯触控微调（替代上游 A/D 键短按，改为 VirtualJoystick::step_move 侧移）。
    std::optional<int> estimate_recovery_offset(const SixPondStation& station,
                                                const ImageView& raw_frame,
                                                const ImageView& norm_720,
                                                bool trusted_leg,
                                                std::optional<double> precomputed_yaw = std::nullopt) const;
    bool realign_double_station(const SixPondStation& station,
                                int current_leg,
                                const ImageView& raw_frame,
                                const ImageView& norm_720,
                                bool trusted_leg,
                                LandingSnapshot* out_landing = nullptr);

    // 站稳确认：turn(0) + 多帧核验 + 失败松杆重定位恢复。
    Result<LandingSnapshot> stand_at_station(const SixPondStation& station,
                                             int current_leg,
                                             bool trusted_leg);

    // 移动端推杆持续前进与疾跑维护（完全取代 PC W + Shift 持续按键）。
    bool keep_moving_forward(const ImageView* frame_for_sprint = nullptr);
    void stop_moving(TouchReleaseReason reason = TouchReleaseReason::NormalHold) noexcept;

    enum class TransitHookOutcome {
        Ignored,
        Resumed,
        AbortLeg,
    };

    // 执行单段右转 90° 并前进至 dest 站，直到连续 2 帧确认到岸（支持途中纠偏与回调挂钩如长边提前进食）。
    using TransitHookFn = std::function<TransitHookOutcome(const ImageView& raw_frame,
                                                           const ImageView& norm_720,
                                                           double elapsed_s,
                                                           double yaw_deg,
                                                           double& io_start_s,
                                                           std::string& out_fatal_err)>;
    struct AdvanceOutcome {
        bool ok = false;
        bool stopped = false;
        bool fatal = false;
        bool used_moving_turn = false;
        double elapsed_s = 0.0;
        int yaw_trims = 0;
        int bad_yaw_recoveries = 0;
        LandingSnapshot landing{};
        std::string error;
    };
    AdvanceOutcome advance_to_station(const SixPondStation& from_station,
                                      const SixPondStation& dest_station,
                                      int current_leg,
                                      const TransitHookFn& transit_hook = {},
                                      double pre_turn_deg = 90.0,
                                      double open_loop_pre_yaw_deg = 0.0,
                                      bool turbo_moving_turn = false);

    // 在单站原地确认双帧稳定空闲 HUD（用于校准起步和换位后验收）。
    Result<int> confirm_current_station_index(const std::vector<int>& candidate_indices);

    // 失位后沿道路前进到墙角（用于 SixPondRecovery::walk_to_corner）。
    struct WalkCornerResult {
        bool found = false;
        bool stopped = false;
        int advance_step = 0; // 0 = 当前站，1 = 下一站
        Image raw_frame;
        Image norm_720;
        LandingSnapshot landing{};
    };
    WalkCornerResult walk_to_corner_for_recovery(const SixPondStation& cur_station,
                                                 const SixPondStation& next_station,
                                                 int current_leg);

    bool six_debug() const noexcept { return six_debug_; }
    void log_debug(std::string_view msg) const;

private:
    TaskContext& ctx_;
    VirtualJoystick& stick_;
    SixPondAiModels ai_;
    bool use_onnx_ = true;
    bool enable_sprint_ = true;
    bool six_debug_ = false;
    double deadline_s_ = 1e18;

    double ppd_ = kDefaultMobilePpd;
    std::optional<double> calibrated_ppd_;
    int scale_samples_ = 2;
    std::vector<double> online_ppd_samples_;
    bool online_ppd_persisted_ = false;
    std::array<std::pair<double, double>, 3> device_scales_{{{1.0, 1.0}, {1.0, 1.0}, {1.0, 1.0}}};
};

} // namespace petit::six_pond::internal
