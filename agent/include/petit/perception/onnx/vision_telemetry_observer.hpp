#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "petit/common/runtime/telemetry.hpp"
#include "petit/perception/onnx/model_registry.hpp"
#include "petit/types.hpp"

namespace petit::perception::onnx {

// 统一视觉遥测采图触发原因（对应 structured tag `model:<model_id>|reason:<hard|uniform|route_lost>`）。
enum class VisionSampleReason : std::uint8_t {
    Hard = 0,
    Uniform = 1,
    RouteLost = 2,
};

[[nodiscard]] const char* vision_sample_reason_to_string(VisionSampleReason reason) noexcept;

// 将全部 10 个现役逻辑模型映射至客户端/服务端对齐的遥测图像分类白名单。
[[nodiscard]] const char* vision_telemetry_category(ModelId id) noexcept;

// 判定指定模型是否属于稀缺重训优先类（赶海检测与砍树分割，启用更紧凑的冷却与首帧均匀保底窗）。
[[nodiscard]] bool is_priority_telemetry_model(ModelId id) noexcept;

// 构造纯安全 ASCII 的脱敏结构化标签：`model:<model_id>|reason:<hard|uniform|route_lost>`（<= 64 字符）。
[[nodiscard]] std::string format_vision_telemetry_tag(ModelId id, VisionSampleReason reason);

// 带变体与产物 stem 的结构化标签重载（<= 64 字符）：
// - variant == "mobile_exp" 时产出 `model:<effective_stem>|var:mobile_exp|reason:<reason>`；
// - 其他变体（classic / builtin_tiny / 空）保持 `model:<model_id>|reason:<reason>` 向后兼容。
[[nodiscard]] std::string format_vision_telemetry_tag(ModelId id,
                                                      VisionSampleReason reason,
                                                      std::string_view variant,
                                                      std::string_view model_stem = {});

// 读取进程环境变量 PETIT_VISION_TELEMETRY_CAPTURE：严格默认关闭，仅显式 "1"/"true"/"on"/"yes" 开启。
[[nodiscard]] bool read_vision_telemetry_capture_from_env() noexcept;

struct VisionTelemetryConfig {
    // 按 ModelId 独立维护的冷却与低频均匀抽样窗口（默认均匀保底 75s，落于 60~90s 区间）
    double hard_cooldown_s = 20.0;
    double uniform_interval_s = 75.0;
    double min_emit_gap_s = 3.0;

    // 稀缺重训类优先观测窗（beachcombing_det / beachcombing_det_crop / chop_tile_seg / chop_viewgen_seg）：
    // 常规钓鱼/巡路模型保持默认 20s/75s；优先类缩短冷却与首次均匀等待，解决短跑 0 均匀帧问题。
    bool enable_priority_window = true;
    double priority_hard_cooldown_s = 10.0;
    double priority_uniform_interval_s = 30.0;
    double priority_first_uniform_delay_s = 8.0;

    // 分割类模型（coastal_seg / beach_seg / inland_seg_v7 / chop_tile_seg / chop_viewgen_seg）难例阈值
    double seg_entropy_hard_thr = 0.45;
    double seg_low_conf_ratio_hard_thr = 0.22;
    double seg_low_conf_pixel_thr = 0.65;
    std::uint32_t seg_baseline_warmup_frames = 5u;
    double seg_baseline_ema_alpha = 0.15;
    double seg_min_baseline_fg_ratio = 0.02;
    double seg_fg_drop_factor = 0.35;
    double seg_fg_drop_abs_min = 0.015;

    // 检测类模型（fish_det / beachcombing_det / beachcombing_det_crop）难例阈值
    double det_borderline_low = 0.20;
    double det_borderline_high = 0.45;
    std::uint32_t det_baseline_warmup_frames = 3u;
    double det_baseline_ema_alpha = 0.20;
    int det_high_density_abs_min = 6;
    double det_density_spike_factor = 2.5;
    double det_density_spike_delta = 4.0;
    int det_jitter_delta_min = 5;

    // 分类模型（reticle_cls）难例阈值
    double cls_low_conf_thr = 0.65;
    double cls_oscillation_window_s = 1.5;
};

struct SegUncertaintyStats {
    double mean_norm_entropy = 0.0;
    double low_conf_ratio = 0.0;
    int sampled_pixels = 0;
};

struct SegObservation {
    double foreground_ratio = 0.0;
    double mean_norm_entropy = 0.0;
    double low_conf_ratio = 0.0;
    double elapsed_ms = 0.0;
    const char* variant = nullptr;
    const char* model_stem = nullptr;
    std::optional<ActiveExecutionProvider> active_ep = std::nullopt;
};

struct DetectionObservation {
    int box_count = 0;
    int borderline_count = 0;
    double min_borderline_conf = 0.0;
    double max_conf = 0.0;
    double elapsed_ms = 0.0;
    std::optional<Rect> crop_rect = std::nullopt;
    const char* variant = nullptr;
    const char* model_stem = nullptr;
    std::optional<ActiveExecutionProvider> active_ep = std::nullopt;
};

struct ClassificationObservation {
    int label = 0;
    double confidence = 0.0;
    double elapsed_ms = 0.0;
    // true 时启用 4 帧连续跳变/乒乓震荡检测（如 reticle_cls）；多格独立扫描（背包/花朵栏）应置 false 杜绝假震荡。
    bool check_oscillation = true;
    bool force_hard = false;
    const char* hard_trigger_override = nullptr;
    double margin = -1.0;
    const char* sub_source = nullptr;
    const char* variant = nullptr;
    const char* model_stem = nullptr;
    std::optional<ActiveExecutionProvider> active_ep = std::nullopt;
};

struct VisionModelTelemetryStats {
    std::uint64_t observed_count = 0;
    std::uint64_t hard_emitted_count = 0;
    std::uint64_t uniform_emitted_count = 0;
    std::uint64_t throttled_count = 0;
};

// 后端无关的全模型统一视觉遥测观测层（挂接于 ModelRegistry，统一接管 ORT / BuiltinTiny / 未来 NCNN 全 10 模型）：
// - 默认严格关闭；关闭态仅执行一次 relaxed atomic 读取即返回，零计算、零锁、零日志；
// - 开启态热路径采用按 ModelId 隔离的 try-acquire atomic_flag，绝不自旋或阻塞推理线程；
// - 仅在命中难例或低频均匀抽样窗口时，在释放槽位标志后通过 @@PETIT:SHOT@@ 发出脱敏采图事件。
class VisionTelemetryObserver {
public:
    using ClockFn = ModelRegistry::ClockFn;

    VisionTelemetryObserver() = default;
    ~VisionTelemetryObserver() = default;

    VisionTelemetryObserver(const VisionTelemetryObserver&) = delete;
    VisionTelemetryObserver& operator=(const VisionTelemetryObserver&) = delete;

    void set_enabled(bool enabled) noexcept {
        enabled_.store(enabled, std::memory_order_release);
    }
    [[nodiscard]] bool is_enabled() const noexcept {
        return enabled_.load(std::memory_order_acquire);
    }
    bool sync_enabled_from_env() noexcept {
        const bool on = read_vision_telemetry_capture_from_env();
        set_enabled(on);
        return on;
    }

    // 应在开启采图前或无并发推理时配置；与 set_enabled(true) 构成 release-acquire 同步边。
    void set_config(const VisionTelemetryConfig& cfg) noexcept;
    [[nodiscard]] VisionTelemetryConfig config() const noexcept;

    void set_clock(ClockFn fn, void* ctx = nullptr) noexcept;
    void set_emitter(common::ProtocolEmitter emitter);
    void clear_emitter();
    void reset_state() noexcept;

    // 稀疏网格计算分割 logits 的归一化香农熵与低置信像素占比（零堆分配，仅在遥测开启时按需调用）。
    [[nodiscard]] static SegUncertaintyStats compute_segmentation_uncertainty(
        const float* logits,
        int num_classes,
        int grid_w,
        int grid_h,
        int stride = 12,
        double low_conf_pixel_thr = 0.65) noexcept;

    [[nodiscard]] static DetectionObservation summarize_detection_scores(
        std::span<const double> scores,
        double elapsed_ms = 0.0,
        double borderline_low = 0.20,
        double borderline_high = 0.45) noexcept;

    // 观测三类模型推理结果；命中触发条件且通过冷却限流发出 @@PETIT:SHOT@@ 时返回 true。
    bool observe_segmentation(ModelId id, const SegObservation& obs);
    bool observe_detection(ModelId id, const DetectionObservation& obs);
    bool observe_classification(ModelId id, const ClassificationObservation& obs);

    [[nodiscard]] VisionModelTelemetryStats stats(ModelId id) const noexcept;

private:
    struct alignas(64) ModelSlotState {
        std::atomic_flag busy = ATOMIC_FLAG_INIT;

        bool has_first_seen = false;
        double first_seen_s = 0.0;
        bool has_last_hard = false;
        double last_hard_s = 0.0;
        bool has_last_uniform = false;
        double last_uniform_s = 0.0;
        bool has_last_any = false;
        double last_any_s = 0.0;

        // 分割前景基线状态
        std::uint32_t fg_samples = 0;
        double fg_ema = 0.0;

        // 检测框密度基线状态
        std::uint32_t det_samples = 0;
        double det_count_ema = 0.0;
        int det_prev_count = 0;

        // 分类连续帧震荡滑窗（固定 4 槽，零堆分配）
        std::array<int, 4> cls_labels{};
        std::array<double, 4> cls_ts{};
        std::size_t cls_count = 0;

        VisionModelTelemetryStats stats{};
    };

    struct PendingEmission {
        bool should_emit = false;
        VisionSampleReason reason = VisionSampleReason::Hard;
        const char* trigger = "";
    };

    struct ShotMetaOverrides {
        const char* variant = nullptr;
        const char* model_stem = nullptr;
        std::optional<ActiveExecutionProvider> active_ep = std::nullopt;
        std::optional<Rect> crop_rect = std::nullopt;
    };

    [[nodiscard]] double current_now_s() const noexcept;
    [[nodiscard]] PendingEmission decide_emission_locked(ModelId id,
                                                         ModelSlotState& slot,
                                                         double now_s,
                                                         const char* hard_trigger) noexcept;
    void emit_shot_payload(ModelId id,
                           VisionSampleReason reason,
                           const char* trigger,
                           const JsonValue& extra_meta,
                           const ShotMetaOverrides& overrides) const;

    std::atomic<bool> enabled_{false};
    std::atomic<bool> has_custom_clock_{false};
    mutable std::mutex meta_mu_;
    VisionTelemetryConfig cfg_{};
    ClockFn clock_fn_ = nullptr;
    void* clock_ctx_ = nullptr;
    common::ProtocolEmitter custom_emitter_{};
    mutable std::array<ModelSlotState, kActiveModelCount> slots_{};
};

} // namespace petit::perception::onnx
