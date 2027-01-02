#pragma once

#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "petit/coastal_ai.hpp"
#include "petit/fishing_funnel.hpp"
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

// 内部共享：单次抓帧并校验非空与 16:9 比例；raw 供 HUD/OCR/ONNX 复用，norm_720 统一至 1280x720。
struct CapturedSixFrame {
    bool ok = false;
    bool stopped = false;
    bool aspect_invalid = false;
    Image raw;      // 原始分辨率 BGR24
    Image norm_720; // 1280x720 归一化视图
    std::string error;
};

CapturedSixFrame capture_six_frame(TaskContext& ctx, bool require_aspect_16_9 = true);

// 内部共享：未检测到手持鱼竿时自动展开工具栏切竿并按上限复核重试。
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

// 内部共享：到岸快照缓存（纯水体拓扑与航向，零白线角点依赖）。
struct LandingSnapshot {
    int leg = 0;
    double timestamp_s = 0.0;
    Image frame_720;
    Image water_mask_small;
    Image white_line_mask;
    double yaw_deg = 0.0;
    int mark_720 = 0;
};

// 内部共享：免校准纯移动端触控巡回执行器（零键盘依赖，严禁向 Display #0 发触控，零磁盘标定读写）。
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
    bool ppd_converged() const noexcept { return ppd_samples_ >= 1; }
    // 仅供单测注入或会话内内存更新 ppd（永不写盘）。
    void set_ppd(double ppd, bool mark_converged = false) noexcept;

    // 压至顶部全俯视角（复用本仓 PitchController::for_task，零键盘依赖）。
    bool pitch_to_top_down(bool initial = false);

    // 离散水平转镜（基于 VirtualJoystick::drag_camera 恒速无甩屏通道，dx_720 > 0 表示向右转）。
    bool burst_yaw(double dx_720, bool resume_move = false);

    // 闭环转镜指定角度（deg > 0 为顺时针右转；deg = 0 为回正到最近 90° 网格轴）。
    // 使用水岸掩膜法向 + 自归一化极坐标互相关在线收敛内存态 ppd，响应 ctx.should_stop() 立即松指中止。
    Result<Image> turn_degrees(double deg, bool resume_move = false);

    // 连续捕获并读取当前全天候零色值航向（最多 6 次尝试）。
    struct YawReadResult {
        bool ok = false;
        bool stopped = false;
        Image raw;
        Image norm_720;
        Image water_small;
        Image white_line_mask;
        DirectedWaterHeading heading{};
        double yaw_deg = 0.0;
        std::string error;
    };
    YawReadResult read_heading();

    // 直接调用 segment_inland_water_scene 分割水面（同帧保留 white_line_mask + soil_mask），
    // 并旁路 filter_decorative_tiled_water_mask，彻底杜绝雪地反光水面被瓷砖色值过滤器误挖成 wpx=0。
    detail::PondSceneSegment segment_water(const ImageView& frame_raw) const;

    // 全天候零固定色值航向读取：优先 inland_seg_v7 water_mask + white_line_mask，缺失时回退自适应分位数灰度梯度。
    DirectedWaterHeading estimate_directed_heading(const ImageView& raw_frame,
                                                   const ImageView& norm_720,
                                                   detail::PondSceneSegment* io_scene = nullptr) const;
    std::optional<double> estimate_heading(const ImageView& raw_frame,
                                           const ImageView& norm_720,
                                           Image* out_water_small = nullptr) const;

    // 纯水体掩膜拓扑与正交航向核验当前是否已稳定对准 station（全天气/昼夜/雪地/全皮肤一致）。
    bool verify_station(const SixPondStation& station,
                        int current_leg,
                        const ImageView& raw_frame,
                        const ImageView& norm_720,
                        LandingSnapshot* out_landing = nullptr,
                        bool log_wait = false,
                        std::optional<double> precomputed_yaw = std::nullopt,
                        bool allow_station_relaxed = false,
                        const ImageView& precomputed_water_small = {},
                        const ImageView& precomputed_white_line = {},
                        double double_near_front_min = 0.60);

    // 站稳确认：按需 turn(0) + 双帧核验。
    Result<LandingSnapshot> stand_at_station(const SixPondStation& station,
                                             int current_leg,
                                             bool trusted_leg);

    // 移动端推杆持续前进与疾跑维护（支持横向水沿伺服微偏角 stick_angle_rad，默认 -pi/2 正前）。
    bool keep_moving_forward(const ImageView* frame_for_sprint = nullptr,
                             double stick_angle_rad = -1.5707963267948966);
    void stop_moving(TouchReleaseReason reason = TouchReleaseReason::NormalHold) noexcept;

    enum class TransitHookOutcome {
        Ignored,
        Resumed,
        AbortLeg,
    };

    using TransitHookFn = std::function<TransitHookOutcome(const ImageView& raw_frame,
                                                           const ImageView& norm_720,
                                                           double elapsed_s,
                                                           double yaw_deg,
                                                           double& io_start_s,
                                                           std::string& out_fatal_err)>;
    struct ArrivalProbeResult {
        bool empty_confirmed = false;
        bool can_roll_passthrough = false;
    };

    using ArrivalProbeFn = std::function<ArrivalProbeResult(const ImageView& raw_frame,
                                                            const ImageView& norm_720,
                                                            const detail::PondSceneSegment& seg,
                                                            const SixPondStation& dest_station,
                                                            double yaw_deg,
                                                            int hit_index)>;

    struct AdvanceOutcome {
        bool ok = false;
        bool stopped = false;
        bool fatal = false;
        bool used_moving_turn = false;
        bool rolling_empty_passthrough = false;
        double elapsed_s = 0.0;
        int yaw_trims = 0;
        int bad_yaw_recoveries = 0;
        int fast_unsticks = 0;
        LandingSnapshot landing{};
        Image arrival_raw;
        Image arrival_norm_720;
        detail::PondSceneSegment arrival_scene{};
        std::string error;
    };
    AdvanceOutcome advance_to_station(const SixPondStation& from_station,
                                      const SixPondStation& dest_station,
                                      int current_leg,
                                      const TransitHookFn& transit_hook = {},
                                      double pre_turn_deg = 90.0,
                                      double open_loop_pre_yaw_deg = 0.0,
                                      bool turbo_moving_turn = false,
                                      bool outward_turn_bias = false,
                                      const ArrivalProbeFn& arrival_probe = {},
                                      bool rolling_entry = false);

    // 免校准「台上看水即起」：从六池台面任意可见水位置自动回正俯视与水岸法向，锁定双池(0)/单池(1)起点并就位。
    struct InitialWaterAcquireResult {
        bool ok = false;
        bool stopped = false;
        int station_index = 0;
        LandingSnapshot landing{};
        std::string error;
    };
    InitialWaterAcquireResult acquire_initial_station_from_water();

    // 雪地/全天候零白线依赖极速水岸复位（目标耗时 <= 2.0s）。
    struct WalkCornerResult {
        bool found = false;
        bool stopped = false;
        int advance_step = 0; // 0 = 当前站，1 = 下一站，2/3 = 跨站重锁同拓扑站
        Image raw_frame;
        Image norm_720;
        LandingSnapshot landing{};
    };
    WalkCornerResult fast_reacquire_station_on_snow(const SixPondStation& cur_station,
                                                    const SixPondStation& next_station,
                                                    int current_leg);

    bool six_debug() const noexcept { return six_debug_; }
    void log_debug(std::string_view msg) const;

private:
    void record_online_ppd_sample(double measured_ppd) noexcept;

    TaskContext& ctx_;
    VirtualJoystick& stick_;
    SixPondAiModels ai_;
    bool use_onnx_ = true;
    bool enable_sprint_ = true;
    bool six_debug_ = false;
    double deadline_s_ = 1e18;

    // 纯会话内存态在线 ppd（冷启动 ppd_samples_ = 0，彻底消灭历史脏盘污染）。
    double ppd_ = kDefaultMobilePpd;
    int ppd_samples_ = 0;
    std::vector<double> online_ppd_samples_;
    bool top_down_pitched_ = false;
    double last_sprint_tap_s_ = -1e9;
    int sprint_taps_this_leg_ = 0;
    int sprint_off_streak_ = 0;
};

// ============================================================================
// 六池 4.0 专属特调极速抛竿（方案 A 绝对隔离 + 策略 2 混合两段甩杆 + 门控 X 双帧实线）
// 仅在 SixPond_TurboCastV4=on && six_pond_aim_judgements > 0 时调用，零修改共享 aim/ 与其他钓鱼任务。
// ============================================================================
struct SixPondTurboCastParams {
    TaskContext* ctx = nullptr;
    const SixPondFishingConfig* cfg = nullptr;
    const SixPondAiModels* ai = nullptr;
    FishingFunnel* funnel = nullptr;
    SixPondFlickGainStore* flick_gains = nullptr;
    std::uint64_t* frame_seq = nullptr;

    std::string_view pond_id;
    Point target_xy{};
    double timeout_s = 1.65;
    ImageView cancel_mask_small{};
    const SixPondWaterSdf* active_sdf = nullptr;
    std::function<std::vector<FishShadow>(const ImageView&)> live_fish_detect_fn;
    LocalFishDetectFn local_fish_detect_fn;
    std::function<bool(const ImageView&, Point)> authorize_release;
    // 可选单测注入准星检测回调（生产路径留空，直接走 ctx->vision->bobber.detect）。
    std::function<BobberHit(const ImageView&, std::optional<Point>)> bobber_detect_fn;
    Point feet_pt{};
    SixPondFlickScene scene = SixPondFlickScene::Single;
    bool near_elevated_south_wall = false;
    int max_judgements = 2;
};

[[nodiscard]] AimCastOutcome run_six_pond_turbo_cast_v4(const SixPondTurboCastParams& params);

} // namespace petit::six_pond::internal
