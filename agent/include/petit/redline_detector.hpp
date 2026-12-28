#pragma once

#include <array>
#include <cstddef>
#include <optional>

#include "petit/coord_mapper.hpp"
#include "petit/illuminant.hpp"
#include "petit/image.hpp"
#include "petit/reel_background.hpp"
#include "petit/touch_guard.hpp"
#include "petit/types.hpp"

namespace petit {

// 鱼线张力视觉分级（对照 better-petit-planet FishingTensionDetector）。
enum class LineTensionLevel {
    None,          // 未检出有效鱼线（水花/强反光遮挡或无证据）
    WhiteSafe,     // 检出安全白/淡绿鱼线（有效线体证据）
    YellowCaution, // 检出中张力黄/琥珀警告鱼线
    RedDanger,     // 检出高张力红线（含滞回晋升/维持或严格红线）
};

// 对已通过几何验证的细鱼线中位 RGB 执行单帧分类与帧间色相滞回：
// 1) 原始分类（对照 FishingTensionDetector.cs:278-280）：RedDanger > YellowCaution > WhiteSafe；
// 2) 帧间滞回（对照 FishingTensionDetector.cs:74-77）：
//    - 前一帧为 YellowCaution 且 R-G >= 85 -> 提前晋升为 RedDanger（捕获橙红过渡帧）；
//    - 前一帧为 RedDanger 且 (R-G >= 85 或 (R-G >= 40 && G-B < 0)) -> 维持 RedDanger（防边缘帧抖动丢红）。
LineTensionLevel classify_line_tension_raw(double median_r, double median_g, double median_b) noexcept;
LineTensionLevel apply_tension_hysteresis(LineTensionLevel raw_level,
                                          double r_minus_g,
                                          double g_minus_b,
                                          LineTensionLevel prev_level) noexcept;

bool red_lines_compatible(const Segment& a, const Segment& b,
                          double max_angle_deg = 18.0,
                          double max_perp_px = 24.0);

// 单轮收竿鱼线动态窗口锁定器：连续 2 帧观测到几何兼容线段后锁定围绕活跃线段的紧凑
// 动态追踪窗 (±96*s, ±64*s)，命中后随鱼线移动平滑更新；同时记录上一帧验证张力态以支撑帧间滞回，
// 漏检回退或新一轮 reset() 时一并清零，严禁跨轮残留状态。
class RoundLineLock {
public:
    static constexpr double kPadX720 = 96.0;
    static constexpr double kPadY720 = 64.0;

    explicit RoundLineLock(Rect bounds,
                           double scale = 1.0,
                           double pad_x_720 = kPadX720,
                           double pad_y_720 = kPadY720);

    void set_bounds(Rect bounds, double scale = 1.0);
    void reset();
    std::optional<Rect> observe(const std::optional<Segment>& line);
    void set_last_level(LineTensionLevel level) noexcept { last_level_ = level; }
    std::optional<Rect> region() const { return region_; }
    std::optional<Segment> last_line() const { return anchor_; }
    LineTensionLevel last_level() const noexcept { return last_level_; }
    int samples() const { return samples_; }
    int pad_x() const;
    int pad_y() const;

private:
    std::optional<Rect> build_window_for_box(const Rect& box) const;

    Rect bounds_{};
    double scale_ = 1.0;
    double pad_x_720_ = kPadX720;
    double pad_y_720_ = kPadY720;
    std::optional<Rect> region_;
    std::optional<Segment> anchor_;
    std::optional<Rect> union_box_;
    LineTensionLevel last_level_ = LineTensionLevel::None;
    int samples_ = 0;
};

struct RedLineHit {
    Segment segment;
    double length = 0.0;
    double median_thickness = 0.0;
    double flank_ratio = 0.0;
    int active_bins = 0;
    bool strong_sunset_mode = false;
    bool from_lock_region = false;
};

struct TensionLineHit {
    LineTensionLevel level = LineTensionLevel::None;
    LineTensionLevel raw_level = LineTensionLevel::None;
    Segment segment{};
    double length = 0.0;
    double median_thickness = 0.0;
    double flank_ratio = 0.0;
    int active_bins = 0;
    double median_r = 0.0;
    double median_g = 0.0;
    double median_b = 0.0;
    double r_minus_g = 0.0;
    double g_minus_b = 0.0;
    bool strong_sunset_mode = false;
    bool from_lock_region = false;
    bool promoted_by_hysteresis = false;
    bool from_strict_red = false;

    bool has_line_evidence() const noexcept { return level != LineTensionLevel::None; }
    bool is_red_danger() const noexcept { return level == LineTensionLevel::RedDanger; }

    RedLineHit to_red_hit() const noexcept {
        RedLineHit out{};
        out.segment = segment;
        out.length = length;
        out.median_thickness = median_thickness;
        out.flank_ratio = flank_ratio;
        out.active_bins = active_bins;
        out.strong_sunset_mode = strong_sunset_mode;
        out.from_lock_region = from_lock_region;
        return out;
    }
};

class RedLineDetector {
public:
    // 多级张力鱼线统一检测（亮红通道脊线跟踪 + 帧间色相滞回 + 严格红线安全网兜底）。
    // prev_level 默认 LineTensionLevel::None，保持无状态调用方语义完全向后兼容。
    static TensionLineHit detect_tension_in_roi(
        const ImageView& frame,
        const Rect& roi,
        const IlluminantEstimate& illum,
        double scale = 1.0,
        bool from_lock = false,
        const AlignedReelBackground* aligned_bg = nullptr,
        LineTensionLevel prev_level = LineTensionLevel::None);

    // 若 prev_level_override 为 nullopt 且传入 lock，则沿用 lock->last_level() 作为上一帧张力态；
    // 锁定区未检出 RedDanger 时仍以全 ROI 严格红线兜底，防止静态白/黄背景锁死掩盖真实红线。
    static TensionLineHit detect_tension(
        const ImageView& frame,
        const CoordMapper& mapper,
        const IlluminantEstimate& illum,
        RoundLineLock* lock = nullptr,
        ReelBackgroundModel* bg_model = nullptr,
        std::optional<LineTensionLevel> prev_level_override = std::nullopt);

    static std::optional<RedLineHit> detect_in_roi(
        const ImageView& frame,
        const Rect& roi,
        const IlluminantEstimate& illum,
        double scale = 1.0,
        bool from_lock = false,
        const AlignedReelBackground* aligned_bg = nullptr,
        LineTensionLevel prev_level = LineTensionLevel::None);

    // 若 lock 已锁定则优先在锁定区检测；漏检时当帧自动回退 full ROI 并重置 lock。
    // 可选传入 bg_model 以执行相机对齐静态红度背景差分（低置信或无基线时自动 fail-open）。
    static std::optional<RedLineHit> detect(
        const ImageView& frame,
        const CoordMapper& mapper,
        const IlluminantEstimate& illum,
        RoundLineLock* lock = nullptr,
        ReelBackgroundModel* bg_model = nullptr,
        std::optional<LineTensionLevel> prev_level_override = std::nullopt);
};

// 纯 CPU 轻量鱼线靠近进展追踪器：通过 720p 归一化线长的滑窗缩短速率区分「鱼正被拉近」与「鱼停滞/外拽」。
// 遇到失线或单帧异常跳变时立即清空历史并保守返回 is_stalled=true。
class ReelLineProgressTracker {
public:
    static constexpr double kWindowS = 0.35;
    static constexpr double kMinSpanS = 0.10;
    static constexpr double kMaxStepJump720 = 90.0;
    static constexpr double kMinLineLen720 = 75.0;

    explicit ReelLineProgressTracker(double min_approach_vel_720 = 12.0) noexcept;

    void reset() noexcept;
    bool observe(double now_s, const TensionLineHit& hit, double scale = 1.0) noexcept;

    bool is_stalled() const noexcept { return is_stalled_; }
    bool has_motion_evidence() const noexcept { return has_motion_evidence_; }
    double approach_vel_720() const noexcept { return approach_vel_720_; }

private:
    struct Sample {
        double ts_s = 0.0;
        double length_720 = 0.0;
    };
    static constexpr std::size_t kMaxSamples = 16;

    double min_approach_vel_720_ = 12.0;
    std::array<Sample, kMaxSamples> samples_{};
    std::size_t count_ = 0;
    bool has_motion_evidence_ = false;
    bool is_stalled_ = true;
    double approach_vel_720_ = 0.0;
};

// 轮次自适应张力控线参数（由 fishing_tuning_profile 统一解析并钳制）：
// 默认采用纯红线驱动持续拉线（白/黄线与非红态浪花失线全程满拉，仅真红线进入频率松断）；
// 可通过 fishing.json:reel 显式开启 yellow_preempt_enabled / non_red_missing_line_release 回切旧激进预泄压。
struct ReelTensionConfig {
    double round1_red_min_grace_s = 0.060;
    double round1_red_max_grace_s = 0.220;
    double late_red_min_grace_s = 0.020;
    double late_red_max_grace_s = 0.065;
    double yellow_preempt_s = 0.280;
    double missing_line_release_s = 0.080;
    double approach_min_vel_720 = 12.0;
    double late_pulse_tap_scale = 0.85;
    double yellow_clear_confirm_s = 0.240; // 非预泄压模式下持续纯黄线无红达 0.24s 自动退出红线恢复态，根治巨鱼黄线 45s 死锁
    bool yellow_preempt_enabled = false;
    bool non_red_missing_line_release = false;
};

// 对齐电脑端 MaaPetit 实机物理引擎的高占空比红线脉冲控线参数：
// - 全 23 种鱼安全态（白/黄/橙）100% 持续满拉；
// - 真红线连续按住 0.80s 才断线，任意 >=45ms 松指立刻将断线计时器归零；
// - 抓帧监控期间保持按住，累计按住达 red_hold_s (160ms) 或初入红线已连按 >=80ms 时执行一次干脆 45ms 泄压并立刻复按（~78% 真实时间占空比）。
struct MaaPetitRedFlushConfig {
    double red_hold_s = 0.160;
    double red_release_s = 0.045;
    double entry_min_hold_s = 0.080;
    int clear_confirm_white_frames = 1;
    int clear_confirm_other_frames = 2;
    double event_debounce_s = 0.35;
    double hard_max_hold_s = 0.45;
};

enum class MaaPetitFlushAction {
    HoldContinuous, // 保持按住（安全态或红线期未达 flush 阈值）
    FlushAndRehold, // 干脆松手 red_release_s 清零 0.80s 断线计时器后立刻复按
};

class MaaPetitRedFlushController {
public:
    explicit MaaPetitRedFlushController(const BackendCapability& cap,
                                        MaaPetitRedFlushConfig cfg = {}) noexcept;

    void reset() noexcept;
    void note_hold_started(double now_s) noexcept;
    void note_released() noexcept;

    [[nodiscard]] MaaPetitFlushAction step(const TensionLineHit& hit,
                                           double now_s,
                                           double frame_overhead_s) noexcept;

    [[nodiscard]] bool red_active() const noexcept { return red_active_; }
    [[nodiscard]] int red_event_count() const noexcept { return red_event_count_; }
    [[nodiscard]] int round_count() const noexcept { return round_count_; }
    [[nodiscard]] double red_hold_s() const noexcept { return cfg_.red_hold_s; }
    [[nodiscard]] double red_release_s() const noexcept { return cfg_.red_release_s; }
    [[nodiscard]] double current_held_s(double now_s) const noexcept;

private:
    MaaPetitRedFlushConfig cfg_{};
    bool red_active_ = false;
    int clear_streak_ = 0;
    int red_event_count_ = 0;
    int round_count_ = 1;
    double last_event_s_ = -1e9;
    std::optional<double> hold_started_s_;
};

struct TensionStepInput {
    LineTensionLevel level = LineTensionLevel::None;
    double now_s = 0.0;
    bool is_fish_stalled = true;
    bool has_line_evidence = false;
};

// 红线脉冲控线状态机：保证每次抓帧期间全程保持松键，避免抓帧延迟导致拉断鱼线；
// 融合 _redLatched 早红防抖锁（连续 >=2 帧有证据安全态才解锁）与第 2+ 轮 YellowPreempt 预泄压。
enum class PulseAction {
    HoldContinuous, // 无危险张力（或已连续确认安全）：保持连续按住拉线
    RedGraceHold,   // 初见红线且仍在当轮宽限窗内：允许短时前冲后立即松手切入恢复冷却
    ReleaseAndWait, // 红线/预泄压/防抖锁或失线保护中且未到下一次点按时刻：保持松开
    PulseTapNow,    // 到达点按窗口：按住 pulse_duration_s 后立即松开，再进入 release_duration_s 冷却
};

class RedLinePulser {
public:
    static constexpr int kClearConfirmFrames = 2;
    static constexpr double kEventDebounceS = 0.35;

    explicit RedLinePulser(const BackendCapability& cap,
                           int clear_confirm_frames = kClearConfirmFrames,
                           double event_debounce_s = kEventDebounceS,
                           ReelTensionConfig tension_cfg = {});

    void reset();

    // 兼容既有单维红线布尔接口。
    PulseAction update(bool has_red_line, double now_s);

    // 多级张力推进接口（对照 IFishingTensionAlgorithm.cs:31-133 & YellowPreemptAlgorithm.cs:11-94）。
    PulseAction update_tension(const TensionStepInput& input);

    // 调用方在单帧内完成 RedGraceHold 前冲并抬指后通知状态机切入红线脉冲恢复冷却。
    void finish_red_grace(double finish_now_s);

    // 确认红线脉冲点按完成后由调用方记录下一次允许点按的时间戳。
    void mark_pulse_finished(double finish_now_s);

    double effective_red_grace_s(bool is_fish_stalled) const noexcept;
    double remaining_red_grace_s(double now_s, bool is_fish_stalled) const noexcept;

    bool in_red_mode() const { return in_red_mode_; }
    bool red_latched() const { return red_latched_; }
    bool yellow_preempt_active() const { return yellow_preempt_active_; }
    bool should_be_released_for_capture() const { return in_red_mode_ || red_latched_; }
    int clear_streak() const { return clear_streak_; }
    int safe_streak() const { return safe_streak_; }
    int round_count() const { return round_count_; }
    int red_event_count() const { return red_event_count_; }
    int yellow_preempt_count() const { return yellow_preempt_count_; }
    double next_tap_at() const { return next_tap_at_; }
    double pulse_duration_s() const;
    double release_duration_s() const { return cap_.red_release_s; }

private:
    void enter_red_recovery(double now_s, bool count_red_event);

    BackendCapability cap_{};
    int clear_confirm_frames_ = kClearConfirmFrames;
    double event_debounce_s_ = kEventDebounceS;
    ReelTensionConfig tension_cfg_{};
    bool in_red_mode_ = false;
    bool red_latched_ = false;
    bool yellow_preempt_active_ = false;
    bool saw_line_evidence_ = false;
    bool missed_prev_ = false;
    LineTensionLevel last_evidence_level_ = LineTensionLevel::None;
    int clear_streak_ = 0;
    int safe_streak_ = 0;
    int round_count_ = 1;
    std::optional<double> red_since_s_;
    std::optional<double> yellow_since_s_;
    std::optional<double> recovery_yellow_since_s_;
    std::optional<double> last_evidence_s_;
    std::optional<double> lost_since_s_;
    double lost_next_tap_at_ = 0.0;
    double next_tap_at_ = 0.0;
    double last_event_s_ = -1e9;
    int red_event_count_ = 0;
    int yellow_preempt_count_ = 0;
    double hold_heartbeat_at_ = 0.0;
};

namespace detail {

// 供离线单测验证行主序 Van Herk / Gil-Werman 1D 形态学与原算法逐像素等价。
void morph_1d_rows_i16(const std::int16_t* src, std::int16_t* dst, int w, int h, int k, bool is_max);
void morph_1d_cols_i16(const std::int16_t* src, std::int16_t* dst, int w, int h, int k, bool is_max);

} // namespace detail

} // namespace petit
