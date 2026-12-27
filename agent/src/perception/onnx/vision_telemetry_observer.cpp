#include "petit/perception/onnx/vision_telemetry_observer.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>

#include "petit/common/runtime/op_tracer.hpp"
#include "petit/common/runtime/runtime_env.hpp"
#include "petit/common/text/ascii_str.hpp"
#include "petit/json_lite.hpp"
#include "petit/perception/onnx/ep_policy.hpp"

namespace petit::perception::onnx {
namespace {

class TrySlotGuard {
public:
    explicit TrySlotGuard(std::atomic_flag& flag) noexcept
        : flag_(flag), acquired_(!flag.test_and_set(std::memory_order_acquire)) {}
    ~TrySlotGuard() noexcept {
        if (acquired_) {
            flag_.clear(std::memory_order_release);
        }
    }

    TrySlotGuard(const TrySlotGuard&) = delete;
    TrySlotGuard& operator=(const TrySlotGuard&) = delete;

    [[nodiscard]] bool acquired() const noexcept { return acquired_; }

private:
    std::atomic_flag& flag_;
    bool acquired_ = false;
};

double clamp_unit(double v) noexcept {
    if (!std::isfinite(v)) return 0.0;
    return std::clamp(v, 0.0, 1.0);
}

double round3(double v) noexcept {
    if (!std::isfinite(v)) return 0.0;
    return std::round(v * 1000.0) / 1000.0;
}

constexpr std::size_t kMaxTelemetryTagLen = 64u;

std::string sanitize_tag_segment(std::string_view raw) {
    std::string out;
    out.reserve(raw.size());
    for (unsigned char ch : raw) {
        if (std::isalnum(ch) || ch == '_' || ch == '-' || ch == '.') {
            out.push_back(static_cast<char>(ch));
        } else if (ch == ' ' || ch == '/' || ch == '\\' || ch == ':') {
            out.push_back('_');
        }
    }
    return out;
}

bool window_elapsed(bool has_prev, double prev_s, double now_s, double window_s) noexcept {
    if (!has_prev || window_s <= 0.0) {
        return true;
    }
    const double delta = now_s - prev_s;
    // 时钟回拨（delta < 0）时不永久锁死冷却窗，按新基线放行。
    return delta < 0.0 || delta >= window_s;
}

} // namespace

const char* vision_sample_reason_to_string(VisionSampleReason reason) noexcept {
    switch (reason) {
    case VisionSampleReason::Hard: return "hard";
    case VisionSampleReason::Uniform: return "uniform";
    case VisionSampleReason::RouteLost: return "route_lost";
    }
    return "hard";
}

const char* vision_telemetry_category(ModelId id) noexcept {
    switch (id) {
    case ModelId::ReticleCls: return "cast";
    case ModelId::CoastalSeg: return "coastal_seg";
    case ModelId::FishDet: return "fish";
    case ModelId::InlandSeg: return "inland_seg";
    case ModelId::BeachSeg: return "coastal_seg";
    case ModelId::BeachcombingDet: return "beachcombing";
    case ModelId::BeachcombingDetCrop: return "beachcombing";
    case ModelId::ChopTileSeg: return "woodcut";
    case ModelId::ChopViewgenSeg: return "woodcut";
    case ModelId::BackpackItem: return "backpack";
    case ModelId::HudIconTiny: return "hud";
    }
    return "stuck";
}

bool is_priority_telemetry_model(ModelId id) noexcept {
    switch (id) {
    case ModelId::BeachcombingDet:
    case ModelId::BeachcombingDetCrop:
    case ModelId::ChopTileSeg:
    case ModelId::ChopViewgenSeg:
        return true;
    default:
        return false;
    }
}

std::string format_vision_telemetry_tag(ModelId id, VisionSampleReason reason) {
    return std::string("model:") + model_id_to_string(id) + "|reason:" + vision_sample_reason_to_string(reason);
}

std::string format_vision_telemetry_tag(ModelId id,
                                        VisionSampleReason reason,
                                        std::string_view variant,
                                        std::string_view model_stem) {
    if (variant != "mobile_exp") {
        return format_vision_telemetry_tag(id, reason);
    }
    std::string effective_stem = sanitize_tag_segment(model_stem);
    if (effective_stem.empty()) {
        effective_stem = sanitize_tag_segment(model_id_to_string(id));
    }
    if (effective_stem.empty()) {
        effective_stem = "unknown";
    }
    constexpr std::string_view kPrefix = "model:";
    const std::string suffix = std::string("|var:mobile_exp|reason:") + vision_sample_reason_to_string(reason);
    const std::size_t max_stem_len =
        (kMaxTelemetryTagLen > kPrefix.size() + suffix.size())
            ? (kMaxTelemetryTagLen - kPrefix.size() - suffix.size())
            : 0u;
    if (effective_stem.size() > max_stem_len) {
        effective_stem.resize(max_stem_len);
    }
    return std::string(kPrefix) + effective_stem + suffix;
}

bool read_vision_telemetry_capture_from_env() noexcept {
    const auto raw = common::get_runtime_env("PETIT_VISION_TELEMETRY_CAPTURE");
    if (!raw.has_value() || raw->empty()) {
        return false;
    }
    const std::string norm = common::to_lower_ascii(common::compact_ascii_ws(*raw));
    return norm == "1" || norm == "true" || norm == "on" || norm == "yes";
}

void VisionTelemetryObserver::set_config(const VisionTelemetryConfig& cfg) noexcept {
    std::lock_guard<std::mutex> lock(meta_mu_);
    cfg_ = cfg;
}

VisionTelemetryConfig VisionTelemetryObserver::config() const noexcept {
    std::lock_guard<std::mutex> lock(meta_mu_);
    return cfg_;
}

void VisionTelemetryObserver::set_clock(ClockFn fn, void* ctx) noexcept {
    std::lock_guard<std::mutex> lock(meta_mu_);
    clock_fn_ = fn;
    clock_ctx_ = ctx;
    has_custom_clock_.store(fn != nullptr, std::memory_order_release);
}

void VisionTelemetryObserver::set_emitter(common::ProtocolEmitter emitter) {
    std::lock_guard<std::mutex> lock(meta_mu_);
    custom_emitter_ = std::move(emitter);
}

void VisionTelemetryObserver::clear_emitter() {
    std::lock_guard<std::mutex> lock(meta_mu_);
    custom_emitter_ = common::ProtocolEmitter{};
}

void VisionTelemetryObserver::reset_state() noexcept {
    for (auto& slot : slots_) {
        while (slot.busy.test_and_set(std::memory_order_acquire)) {
        }
        slot.has_first_seen = false;
        slot.first_seen_s = 0.0;
        slot.has_last_hard = false;
        slot.last_hard_s = 0.0;
        slot.has_last_uniform = false;
        slot.last_uniform_s = 0.0;
        slot.has_last_any = false;
        slot.last_any_s = 0.0;
        slot.fg_samples = 0;
        slot.fg_ema = 0.0;
        slot.det_samples = 0;
        slot.det_count_ema = 0.0;
        slot.det_prev_count = 0;
        slot.cls_labels.fill(0);
        slot.cls_ts.fill(0.0);
        slot.cls_count = 0;
        slot.stats = VisionModelTelemetryStats{};
        slot.busy.clear(std::memory_order_release);
    }
}

double VisionTelemetryObserver::current_now_s() const noexcept {
    if (!has_custom_clock_.load(std::memory_order_acquire)) {
        return ModelRegistry::steady_now_s();
    }
    ClockFn fn = nullptr;
    void* ctx = nullptr;
    {
        std::lock_guard<std::mutex> lock(meta_mu_);
        fn = clock_fn_;
        ctx = clock_ctx_;
    }
    return (fn != nullptr) ? fn(ctx) : ModelRegistry::steady_now_s();
}

SegUncertaintyStats VisionTelemetryObserver::compute_segmentation_uncertainty(const float* logits,
                                                                              int num_classes,
                                                                              int grid_w,
                                                                              int grid_h,
                                                                              int stride,
                                                                              double low_conf_pixel_thr) noexcept {
    SegUncertaintyStats out{};
    if (logits == nullptr || num_classes < 2 || num_classes > 16 || grid_w <= 0 || grid_h <= 0) {
        return out;
    }
    const int step = std::max(1, stride);
    const std::size_t plane = static_cast<std::size_t>(grid_w) * static_cast<std::size_t>(grid_h);
    const double inv_log_c = 1.0 / std::log(static_cast<double>(num_classes));
    const double px_thr = clamp_unit(low_conf_pixel_thr);

    double entropy_sum = 0.0;
    int low_conf_cnt = 0;
    int sampled = 0;

    std::array<double, 16> probs{};
    const int y0 = std::min(step / 2, grid_h - 1);
    const int x0 = std::min(step / 2, grid_w - 1);
    for (int y = y0; y < grid_h; y += step) {
        const std::size_t row_off = static_cast<std::size_t>(y) * static_cast<std::size_t>(grid_w);
        for (int x = x0; x < grid_w; x += step) {
            const std::size_t idx = row_off + static_cast<std::size_t>(x);
            double max_l = -1e30;
            bool finite = true;
            for (int c = 0; c < num_classes; ++c) {
                const float v = logits[static_cast<std::size_t>(c) * plane + idx];
                if (!std::isfinite(v)) {
                    finite = false;
                    break;
                }
                const double dv = static_cast<double>(v);
                probs[static_cast<std::size_t>(c)] = dv;
                if (dv > max_l) max_l = dv;
            }
            if (!finite) continue;

            double exp_sum = 0.0;
            for (int c = 0; c < num_classes; ++c) {
                const double e = std::exp(probs[static_cast<std::size_t>(c)] - max_l);
                probs[static_cast<std::size_t>(c)] = e;
                exp_sum += e;
            }
            if (exp_sum <= 1e-12 || !std::isfinite(exp_sum)) continue;

            double max_p = 0.0;
            double ent = 0.0;
            const double inv_sum = 1.0 / exp_sum;
            for (int c = 0; c < num_classes; ++c) {
                const double p = probs[static_cast<std::size_t>(c)] * inv_sum;
                if (p > max_p) max_p = p;
                if (p > 1e-7) {
                    ent -= p * std::log(p);
                }
            }
            entropy_sum += std::clamp(ent * inv_log_c, 0.0, 1.0);
            if (max_p < px_thr) {
                ++low_conf_cnt;
            }
            ++sampled;
        }
    }

    if (sampled > 0) {
        out.mean_norm_entropy = entropy_sum / static_cast<double>(sampled);
        out.low_conf_ratio = static_cast<double>(low_conf_cnt) / static_cast<double>(sampled);
        out.sampled_pixels = sampled;
    }
    return out;
}

DetectionObservation VisionTelemetryObserver::summarize_detection_scores(std::span<const double> scores,
                                                                         double elapsed_ms,
                                                                         double borderline_low,
                                                                         double borderline_high) noexcept {
    DetectionObservation obs{};
    obs.box_count = static_cast<int>(scores.size());
    obs.elapsed_ms = (std::isfinite(elapsed_ms) && elapsed_ms >= 0.0) ? elapsed_ms : 0.0;
    const double lo = std::min(borderline_low, borderline_high);
    const double hi = std::max(borderline_low, borderline_high);
    bool has_borderline = false;
    for (double s : scores) {
        if (!std::isfinite(s)) continue;
        if (s > obs.max_conf) obs.max_conf = s;
        if (s >= lo && s <= hi) {
            ++obs.borderline_count;
            if (!has_borderline || s < obs.min_borderline_conf) {
                obs.min_borderline_conf = s;
                has_borderline = true;
            }
        }
    }
    return obs;
}

VisionTelemetryObserver::PendingEmission VisionTelemetryObserver::decide_emission_locked(
    ModelId id,
    ModelSlotState& slot,
    double now_s,
    const char* hard_trigger) noexcept {
    PendingEmission decision{};
    if (!slot.has_first_seen || now_s < slot.first_seen_s) {
        slot.has_first_seen = true;
        slot.first_seen_s = now_s;
    }

    const bool priority_model = cfg_.enable_priority_window && is_priority_telemetry_model(id);
    const double eff_hard_cooldown_s =
        priority_model ? std::min(cfg_.hard_cooldown_s, cfg_.priority_hard_cooldown_s) : cfg_.hard_cooldown_s;
    const double eff_uniform_interval_s =
        priority_model
            ? (slot.has_last_uniform
                   ? std::min(cfg_.uniform_interval_s, cfg_.priority_uniform_interval_s)
                   : std::min(cfg_.uniform_interval_s, cfg_.priority_first_uniform_delay_s))
            : cfg_.uniform_interval_s;

    const bool gap_ok = window_elapsed(slot.has_last_any, slot.last_any_s, now_s, cfg_.min_emit_gap_s);
    if (hard_trigger != nullptr && hard_trigger[0] != '\0') {
        const bool hard_ok =
            gap_ok && window_elapsed(slot.has_last_hard, slot.last_hard_s, now_s, eff_hard_cooldown_s);
        if (hard_ok) {
            slot.has_last_hard = true;
            slot.last_hard_s = now_s;
            slot.has_last_any = true;
            slot.last_any_s = now_s;
            ++slot.stats.hard_emitted_count;
            decision.should_emit = true;
            decision.reason = VisionSampleReason::Hard;
            decision.trigger = hard_trigger;
        } else {
            ++slot.stats.throttled_count;
        }
        return decision;
    }

    // 低频均匀保底抽样：按活跃 ModelId 独立节流，确保训练分布包含正常正负样本，避免仅采难例造成分布漂移。
    const double uniform_base_s = slot.has_last_uniform ? slot.last_uniform_s : slot.first_seen_s;
    const bool uniform_ok = gap_ok && window_elapsed(true, uniform_base_s, now_s, eff_uniform_interval_s);
    if (uniform_ok) {
        slot.has_last_uniform = true;
        slot.last_uniform_s = now_s;
        slot.has_last_any = true;
        slot.last_any_s = now_s;
        ++slot.stats.uniform_emitted_count;
        decision.should_emit = true;
        decision.reason = VisionSampleReason::Uniform;
        decision.trigger = "uniform_sample";
    }
    return decision;
}

void VisionTelemetryObserver::emit_shot_payload(ModelId id,
                                                VisionSampleReason reason,
                                                const char* trigger,
                                                const JsonValue& extra_meta,
                                                const ShotMetaOverrides& overrides) const {
    common::ProtocolEmitter emitter;
    {
        std::lock_guard<std::mutex> lock(meta_mu_);
        if (custom_emitter_.valid()) {
            emitter = custom_emitter_;
        }
    }
    if (!emitter.valid()) {
        emitter = ModelDiagnostics::instance().emitter_copy();
    }
    if (!emitter.valid()) {
        return;
    }

    const std::string_view variant_sv =
        (overrides.variant != nullptr && overrides.variant[0] != '\0')
            ? std::string_view(overrides.variant)
            : std::string_view("classic");
    const std::string_view stem_sv =
        (overrides.model_stem != nullptr && overrides.model_stem[0] != '\0')
            ? std::string_view(overrides.model_stem)
            : std::string_view{};

    const FrameContextSnapshot frame_ctx = ScopedFramePerception::current_frame_context();
    const char* category = vision_telemetry_category(id);
    const std::string tag = format_vision_telemetry_tag(id, reason, variant_sv, stem_sv);
    const std::string stage = (trigger != nullptr && trigger[0] != '\0') ? std::string(trigger) : std::string(category);

    JsonValue meta = extra_meta.is_object() ? extra_meta : JsonValue::object();
    meta.set("model", std::string(model_id_to_string(id)));
    meta.set("variant", std::string(variant_sv));
    if (!stem_sv.empty()) {
        meta.set("model_stem", std::string(stem_sv));
    }
    if (overrides.active_ep.has_value()) {
        meta.set("ep", std::string(active_ep_to_string(*overrides.active_ep)));
    }
    if (overrides.crop_rect.has_value() && !overrides.crop_rect->empty()) {
        meta.set("crop_x", overrides.crop_rect->x);
        meta.set("crop_y", overrides.crop_rect->y);
        meta.set("crop_w", overrides.crop_rect->w);
        meta.set("crop_h", overrides.crop_rect->h);
    }
    meta.set("reason", std::string(vision_sample_reason_to_string(reason)));
    meta.set("trigger", stage);
    meta.set("frame_bound", frame_ctx.bound && !frame_ctx.frame.empty());
    if (frame_ctx.bound && !frame_ctx.frame.empty()) {
        meta.set("frame_w", frame_ctx.frame.width());
        meta.set("frame_h", frame_ctx.frame.height());
    }

    JsonValue payload = JsonValue::object();
    payload.set("event", std::string(category));
    payload.set("stage", stage);
    payload.set("tag", tag);
    payload.set("meta", common::sanitize_telemetry_json(meta));
    common::attach_trace_context_fields(payload);
    emitter.emit_shot(payload.dump());
}

bool VisionTelemetryObserver::observe_segmentation(ModelId id, const SegObservation& obs) {
    if (!is_enabled()) {
        return false;
    }
    const std::size_t idx = model_id_index(id);
    if (idx >= kActiveModelCount) {
        return false;
    }

    const double now_s = current_now_s();
    if (!std::isfinite(now_s)) {
        return false;
    }

    const double fg = clamp_unit(obs.foreground_ratio);
    const double ent = clamp_unit(obs.mean_norm_entropy);
    const double low_conf = clamp_unit(obs.low_conf_ratio);

    PendingEmission pending{};
    double baseline_ema_before = 0.0;
    {
        ModelSlotState& slot = slots_[idx];
        TrySlotGuard guard(slot.busy);
        if (!guard.acquired()) {
            return false;
        }
        ++slot.stats.observed_count;
        baseline_ema_before = slot.fg_ema;

        const char* hard_trigger = nullptr;
        if (ent >= cfg_.seg_entropy_hard_thr || low_conf >= cfg_.seg_low_conf_ratio_hard_thr) {
            hard_trigger = "seg_uncertainty";
        } else if (slot.fg_samples >= cfg_.seg_baseline_warmup_frames &&
                   slot.fg_ema >= cfg_.seg_min_baseline_fg_ratio &&
                   fg <= slot.fg_ema * cfg_.seg_fg_drop_factor &&
                   (slot.fg_ema - fg) >= cfg_.seg_fg_drop_abs_min) {
            hard_trigger = "seg_fg_drop";
        }

        if (slot.fg_samples == 0u) {
            slot.fg_ema = fg;
        } else {
            const double alpha = std::clamp(cfg_.seg_baseline_ema_alpha, 0.01, 1.0);
            slot.fg_ema = (1.0 - alpha) * slot.fg_ema + alpha * fg;
        }
        ++slot.fg_samples;

        pending = decide_emission_locked(id, slot, now_s, hard_trigger);
    }

    if (!pending.should_emit) {
        return false;
    }

    JsonValue meta = JsonValue::object();
    meta.set("fg_ratio", round3(fg));
    meta.set("fg_ema", round3(baseline_ema_before));
    meta.set("entropy", round3(ent));
    meta.set("low_conf_ratio", round3(low_conf));
    if (std::isfinite(obs.elapsed_ms) && obs.elapsed_ms > 0.0) {
        meta.set("ms", round3(obs.elapsed_ms));
    }
    const ShotMetaOverrides overrides{obs.variant, obs.model_stem, obs.active_ep, std::nullopt};
    emit_shot_payload(id, pending.reason, pending.trigger, meta, overrides);
    return true;
}

bool VisionTelemetryObserver::observe_detection(ModelId id, const DetectionObservation& obs) {
    if (!is_enabled()) {
        return false;
    }
    const std::size_t idx = model_id_index(id);
    if (idx >= kActiveModelCount) {
        return false;
    }

    const double now_s = current_now_s();
    if (!std::isfinite(now_s)) {
        return false;
    }

    const int box_count = std::max(0, obs.box_count);
    const int borderline_count = std::max(0, obs.borderline_count);

    PendingEmission pending{};
    double count_ema_before = 0.0;
    {
        ModelSlotState& slot = slots_[idx];
        TrySlotGuard guard(slot.busy);
        if (!guard.acquired()) {
            return false;
        }
        ++slot.stats.observed_count;
        count_ema_before = slot.det_count_ema;

        const char* hard_trigger = nullptr;
        if (borderline_count > 0) {
            hard_trigger = "det_borderline";
        } else {
            const bool density_spike =
                box_count >= cfg_.det_high_density_abs_min &&
                slot.det_samples >= cfg_.det_baseline_warmup_frames &&
                static_cast<double>(box_count) >=
                    std::max(slot.det_count_ema * cfg_.det_density_spike_factor,
                             slot.det_count_ema + cfg_.det_density_spike_delta);
            const bool rapid_jitter =
                slot.det_samples >= 1u &&
                std::max(box_count, slot.det_prev_count) >= cfg_.det_high_density_abs_min &&
                std::abs(box_count - slot.det_prev_count) >= cfg_.det_jitter_delta_min;
            if (density_spike || rapid_jitter) {
                hard_trigger = "det_density_jitter";
            }
        }

        if (slot.det_samples == 0u) {
            slot.det_count_ema = static_cast<double>(box_count);
        } else {
            const double alpha = std::clamp(cfg_.det_baseline_ema_alpha, 0.01, 1.0);
            slot.det_count_ema = (1.0 - alpha) * slot.det_count_ema + alpha * static_cast<double>(box_count);
        }
        slot.det_prev_count = box_count;
        ++slot.det_samples;

        pending = decide_emission_locked(id, slot, now_s, hard_trigger);
    }

    if (!pending.should_emit) {
        return false;
    }

    JsonValue meta = JsonValue::object();
    meta.set("box_count", box_count);
    meta.set("borderline_count", borderline_count);
    meta.set("count_ema", round3(count_ema_before));
    meta.set("max_conf", round3(clamp_unit(obs.max_conf)));
    if (borderline_count > 0) {
        meta.set("min_borderline_conf", round3(clamp_unit(obs.min_borderline_conf)));
    }
    if (std::isfinite(obs.elapsed_ms) && obs.elapsed_ms > 0.0) {
        meta.set("ms", round3(obs.elapsed_ms));
    }
    const ShotMetaOverrides overrides{obs.variant, obs.model_stem, obs.active_ep, obs.crop_rect};
    emit_shot_payload(id, pending.reason, pending.trigger, meta, overrides);
    return true;
}

bool VisionTelemetryObserver::observe_classification(ModelId id, const ClassificationObservation& obs) {
    if (!is_enabled()) {
        return false;
    }
    const std::size_t idx = model_id_index(id);
    if (idx >= kActiveModelCount) {
        return false;
    }

    const double now_s = current_now_s();
    if (!std::isfinite(now_s)) {
        return false;
    }

    const double conf = clamp_unit(obs.confidence);
    PendingEmission pending{};
    {
        ModelSlotState& slot = slots_[idx];
        TrySlotGuard guard(slot.busy);
        if (!guard.acquired()) {
            return false;
        }
        ++slot.stats.observed_count;

        // 仅在启用震荡检测时维护 4 帧滑窗（reticle_cls 适用；多格独立扫描的背包/花朵栏置 false 杜绝假震荡）。
        if (obs.check_oscillation) {
            if (slot.cls_count > 0u && now_s < slot.cls_ts[slot.cls_count - 1u]) {
                slot.cls_count = 0u;
            }
            if (slot.cls_count < slot.cls_labels.size()) {
                slot.cls_labels[slot.cls_count] = obs.label;
                slot.cls_ts[slot.cls_count] = now_s;
                ++slot.cls_count;
            } else {
                for (std::size_t i = 1u; i < slot.cls_labels.size(); ++i) {
                    slot.cls_labels[i - 1u] = slot.cls_labels[i];
                    slot.cls_ts[i - 1u] = slot.cls_ts[i];
                }
                slot.cls_labels[3] = obs.label;
                slot.cls_ts[3] = now_s;
            }
        }

        const bool has_override =
            (obs.hard_trigger_override != nullptr && obs.hard_trigger_override[0] != '\0');
        const char* hard_trigger = nullptr;
        if (obs.force_hard) {
            hard_trigger = has_override ? obs.hard_trigger_override : "cls_low_conf";
        } else if (conf < cfg_.cls_low_conf_thr) {
            hard_trigger = has_override ? obs.hard_trigger_override : "cls_low_conf";
        } else if (obs.check_oscillation && slot.cls_count >= 3u) {
            const std::size_t n = slot.cls_count;
            const bool ping_pong_3 =
                (slot.cls_ts[n - 1u] - slot.cls_ts[n - 3u]) <= cfg_.cls_oscillation_window_s &&
                slot.cls_labels[n - 3u] != slot.cls_labels[n - 2u] &&
                slot.cls_labels[n - 2u] != slot.cls_labels[n - 1u] &&
                slot.cls_labels[n - 3u] == slot.cls_labels[n - 1u];
            const bool triple_flip_4 =
                n >= 4u &&
                (slot.cls_ts[3] - slot.cls_ts[0]) <= cfg_.cls_oscillation_window_s &&
                slot.cls_labels[0] != slot.cls_labels[1] &&
                slot.cls_labels[1] != slot.cls_labels[2] &&
                slot.cls_labels[2] != slot.cls_labels[3];
            if (ping_pong_3 || triple_flip_4) {
                hard_trigger = "cls_oscillation";
            }
        }

        pending = decide_emission_locked(id, slot, now_s, hard_trigger);
    }

    if (!pending.should_emit) {
        return false;
    }

    JsonValue meta = JsonValue::object();
    meta.set("label", obs.label);
    meta.set("conf", round3(conf));
    if (std::isfinite(obs.margin) && obs.margin >= 0.0) {
        meta.set("margin", round3(obs.margin));
    }
    if (obs.sub_source != nullptr && obs.sub_source[0] != '\0') {
        meta.set("sub_source", std::string(obs.sub_source));
    }
    if (std::isfinite(obs.elapsed_ms) && obs.elapsed_ms > 0.0) {
        meta.set("ms", round3(obs.elapsed_ms));
    }
    const ShotMetaOverrides overrides{obs.variant, obs.model_stem, obs.active_ep, std::nullopt};
    emit_shot_payload(id, pending.reason, pending.trigger, meta, overrides);
    return true;
}

VisionModelTelemetryStats VisionTelemetryObserver::stats(ModelId id) const noexcept {
    const std::size_t idx = model_id_index(id);
    if (idx >= kActiveModelCount) {
        return {};
    }
    ModelSlotState& slot = slots_[idx];
    while (slot.busy.test_and_set(std::memory_order_acquire)) {
    }
    const VisionModelTelemetryStats snap = slot.stats;
    slot.busy.clear(std::memory_order_release);
    return snap;
}

} // namespace petit::perception::onnx
