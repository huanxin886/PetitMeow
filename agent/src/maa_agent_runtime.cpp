#include "petit/maa_agent_runtime.hpp"
#include "petit/async_catch_settler.hpp"

#include <array>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

#if defined(__linux__) || defined(__ANDROID__)
#include <unistd.h>
#endif

#include "petit/account_uid_reader.hpp"
#include "petit/bite_detector.hpp"
#include "petit/coastal/coastal_micro_runner.hpp"
#include "petit/common/runtime/log.hpp"
#include "petit/common/runtime/log_context.hpp"
#include "petit/common/runtime/op_tracer.hpp"
#include "petit/common/runtime/runtime_env.hpp"
#include "petit/common/runtime/task_descriptor.hpp"
#include "petit/common/runtime/task_profile.hpp"
#include "petit/common/text/ascii_str.hpp"
#include "petit/common/text/number_parse.hpp"
#include "petit/cpu_affinity.hpp"
#include "petit/dialogue_detector.hpp"
#include "petit/exploration_vision.hpp"
#include "petit/fishing_audio.hpp"
#include "petit/food_vision.hpp"
#include "petit/json_lite.hpp"
#include "petit/maa_agent_adapters.hpp"
#include "petit/model_benchmark.hpp"
#include "petit/model_metrics.hpp"
#include "petit/ort_session.hpp"
#include "petit/perception/lexicon/ui_lexicon.hpp"
#include "petit/perception/onnx/ep_policy.hpp"
#include "petit/perception/onnx/model_registry.hpp"
#include "petit/perception/onnx/ops.hpp"
#include "petit/perception/onnx/vision_telemetry_observer.hpp"
#include "petit/probe_runner.hpp"
#include "petit/rhythm_audio.hpp"
#include "petit/services/overlay_guard.hpp"
#include "petit/task_metric_stream.hpp"
#include "petit/user_log.hpp"

namespace petit::agent_rt {

namespace {

std::atomic<bool> g_signal_stop{false};

// 音频采集按需启停通知（仅在钓鱼/辅助/节拍等确需音频的 Action 执行期间拉起宿主 AudioRecord）
std::mutex g_audio_demand_mu;
PetitAgentAudioDemandCallback g_audio_demand_cb = nullptr;
void* g_audio_demand_user_data = nullptr;
int g_audio_demand_refs = 0;

bool action_needs_audio_capture(std::string_view action_name, std::string_view param_sv) {
    const bool is_fishing =
        action_name == "PetitFixedFishing" ||
        action_name == "PetitCoastalFishing" ||
        action_name == "PetitRiverFishing" ||
        action_name == "PetitInlandLakeFishing" ||
        action_name == "PetitSixPondFishing" ||
        action_name == "PetitBazaarBridgeFishing" ||
        action_name == "PetitAutoReel";
    const bool is_rhythm =
        action_name == "PetitAutoRhythm" ||
        action_name == "PetitRhythmChallenge";
    const bool is_assist = (action_name == "PetitExplorationAssist");
    if (!is_fishing && !is_rhythm && !is_assist) {
        return false;
    }
    if (param_sv.empty()) {
        return true;
    }
    const auto parsed = petit::parse_json(param_sv);
    if (!parsed.ok() || !parsed.value.is_object()) {
        return true;
    }
    const auto& obj = parsed.value;
    auto read_bool = [&](std::string_view key, bool default_val) -> bool {
        if (const auto* v = obj.find(key); v && v->is_bool()) {
            return v->as_bool();
        }
        return default_val;
    };
    if (is_fishing) {
        return read_bool("use_knock_audio", true);
    }
    if (is_rhythm) {
        return read_bool("enable_rhythm_audio", true);
    }
    // PetitExplorationAssist: enable_auto_reel / enable_rhythm 在 ExplorationAssistConfig 中默认均为 true
    const bool auto_reel_on = read_bool("enable_auto_reel", true);
    const bool auto_reel_audio =
        obj.find("auto_reel_use_knock_audio")
            ? read_bool("auto_reel_use_knock_audio", true)
            : read_bool("use_knock_audio", true);
    const bool rhythm_on = read_bool("enable_rhythm", true);
    const bool rhythm_audio = read_bool("enable_rhythm_audio", true);
    return (auto_reel_on && auto_reel_audio) || (rhythm_on && rhythm_audio);
}

class ActionAudioDemandScope {
public:
    ActionAudioDemandScope(std::string_view action_name, std::string_view param_sv)
        : demanded_(action_needs_audio_capture(action_name, param_sv)) {
        if (!demanded_) return;
        PetitAgentAudioDemandCallback cb = nullptr;
        void* ud = nullptr;
        {
            std::lock_guard<std::mutex> lk(g_audio_demand_mu);
            if (++g_audio_demand_refs == 1) {
                cb = g_audio_demand_cb;
                ud = g_audio_demand_user_data;
            }
        }
        if (cb != nullptr) {
            cb(1, ud);
        }
    }

    ~ActionAudioDemandScope() {
        bool should_disarm = false;
        PetitAgentAudioDemandCallback cb = nullptr;
        void* ud = nullptr;
        {
            std::lock_guard<std::mutex> lk(g_audio_demand_mu);
            if (demanded_) {
                if (g_audio_demand_refs > 0 && --g_audio_demand_refs == 0) {
                    should_disarm = true;
                    cb = g_audio_demand_cb;
                    ud = g_audio_demand_user_data;
                }
            } else if (g_audio_demand_refs == 0) {
                should_disarm = true;
            }
        }
        if (should_disarm) {
            // 仅在无其他活跃音频需求动作时兜底解除碰钩门控，防止跨动作残留 armed 空跑 FFT，也不误卸并发动作。
            petit::global_knock_audio_gate().disarm();
        }
        if (cb != nullptr) {
            cb(0, ud);
        }
    }

    ActionAudioDemandScope(const ActionAudioDemandScope&) = delete;
    ActionAudioDemandScope& operator=(const ActionAudioDemandScope&) = delete;

private:
    bool demanded_ = false;
};

double steady_now_s() noexcept {
    return std::chrono::duration<double>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

constexpr bool is_ascii_space(char ch) noexcept {
    return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n';
}

constexpr std::uint64_t saturating_sub_u64(std::uint64_t end_val, std::uint64_t start_val) noexcept {
    return (end_val >= start_val) ? (end_val - start_val) : 0u;
}

double round4(double v) noexcept {
    return std::isfinite(v) ? (std::round(v * 10000.0) / 10000.0) : 0.0;
}

int cached_real_cpu_cores() noexcept {
    static const int kCores = petit::probe_real_cpu_cores();
    return kCores;
}

// 构造动作边界零开销诊断汇总 JSON：
// 顶层严格仅保留字符串字段（event/schema/task/action/trace_id/span_id）与嵌套子对象（cpu/memory/ocr/backpack/vision_telemetry），
// 严禁在顶层放任何数值或布尔字段，避免 Kotlin LiveRunMetrics.kt 将其误收入业务计数器。
petit::JsonValue build_action_diag_summary_json(
    const std::string& task_name,
    const std::string& action_name,
    const std::optional<std::uint64_t>& rss_start_kib,
    const std::optional<std::uint64_t>& rss_end_kib,
    const std::optional<OcrProviderStats>& ocr_stats,
    const petit::BackpackRecognizerStats& backpack_start,
    const petit::BackpackRecognizerStats& backpack_end,
    const std::array<petit::perception::onnx::VisionModelTelemetryStats,
                     petit::perception::onnx::kActiveModelCount>& vision_start,
    const petit::perception::onnx::VisionTelemetryObserver& vision_observer) {
    petit::JsonValue obj = petit::JsonValue::object();
    obj.set("event", "action_diag_summary");
    obj.set("schema", "action_diag_v1");
    obj.set("task", task_name);
    obj.set("action", action_name);
    petit::common::attach_trace_context_fields(obj);

    const petit::CpuClusterPlan& cpu_plan = petit::cached_device_cpu_cluster_plan();
    petit::JsonValue cpu_obj = petit::JsonValue::object();
    cpu_obj.set("strategy", petit::cpu_cluster_strategy_name(cpu_plan.strategy));
    cpu_obj.set("cores", static_cast<std::int64_t>(cached_real_cpu_cores()));
    cpu_obj.set("big_cores", static_cast<std::int64_t>(cpu_plan.preferred_cpus.size()));
    obj.set("cpu", std::move(cpu_obj));

    if (rss_start_kib.has_value() || rss_end_kib.has_value()) {
        petit::JsonValue mem_obj = petit::JsonValue::object();
        if (rss_start_kib.has_value()) {
            mem_obj.set("rss_start_kib", static_cast<std::int64_t>(*rss_start_kib));
        }
        if (rss_end_kib.has_value()) {
            mem_obj.set("rss_end_kib", static_cast<std::int64_t>(*rss_end_kib));
        }
        if (rss_start_kib.has_value() && rss_end_kib.has_value()) {
            const std::int64_t delta_kib = (*rss_end_kib >= *rss_start_kib)
                                               ? static_cast<std::int64_t>(*rss_end_kib - *rss_start_kib)
                                               : -static_cast<std::int64_t>(*rss_start_kib - *rss_end_kib);
            mem_obj.set("rss_delta_kib", delta_kib);
        }
        obj.set("memory", std::move(mem_obj));
    }

    if (ocr_stats.has_value() && ocr_stats->calls > 0u) {
        petit::JsonValue ocr_obj = petit::JsonValue::object();
        ocr_obj.set("calls", static_cast<std::int64_t>(ocr_stats->calls));
        ocr_obj.set("l1_hits", static_cast<std::int64_t>(ocr_stats->l1_hits));
        ocr_obj.set("l2_hits", static_cast<std::int64_t>(ocr_stats->l2_hits));
        ocr_obj.set("blank_skips", static_cast<std::int64_t>(ocr_stats->blank_skips));
        ocr_obj.set("l3_calls", static_cast<std::int64_t>(ocr_stats->l3_calls));
        ocr_obj.set("non_empty", static_cast<std::int64_t>(ocr_stats->non_empty));
        ocr_obj.set("failures", static_cast<std::int64_t>(ocr_stats->failures));
        obj.set("ocr", std::move(ocr_obj));
    }

    const std::uint64_t bp_empty = saturating_sub_u64(backpack_end.empty_count, backpack_start.empty_count);
    const std::uint64_t bp_high = saturating_sub_u64(backpack_end.high_count, backpack_start.high_count);
    const std::uint64_t bp_uncertain =
        saturating_sub_u64(backpack_end.uncertain_count, backpack_start.uncertain_count);
    const std::uint64_t bp_failures = saturating_sub_u64(backpack_end.failure_count, backpack_start.failure_count);
    const std::uint64_t bp_trips =
        saturating_sub_u64(backpack_end.circuit_open_trips, backpack_start.circuit_open_trips);
    const std::uint64_t bp_margin_samples =
        saturating_sub_u64(backpack_end.margin_samples, backpack_start.margin_samples);
    const double bp_margin_sum = (backpack_end.margin_sum >= backpack_start.margin_sum)
                                     ? (backpack_end.margin_sum - backpack_start.margin_sum)
                                     : 0.0;
    if (bp_empty > 0u || bp_high > 0u || bp_uncertain > 0u || bp_failures > 0u || bp_trips > 0u ||
        bp_margin_samples > 0u) {
        petit::JsonValue bp_obj = petit::JsonValue::object();
        bp_obj.set("empty", static_cast<std::int64_t>(bp_empty));
        bp_obj.set("high", static_cast<std::int64_t>(bp_high));
        bp_obj.set("uncertain", static_cast<std::int64_t>(bp_uncertain));
        bp_obj.set("failures", static_cast<std::int64_t>(bp_failures));
        bp_obj.set("circuit_open_trips", static_cast<std::int64_t>(bp_trips));
        const double mean_margin = (bp_margin_samples > 0u)
                                       ? round4(bp_margin_sum / static_cast<double>(bp_margin_samples))
                                       : 0.0;
        bp_obj.set("mean_margin", mean_margin);
        bp_obj.set("circuit_open", backpack_end.circuit_open);
        obj.set("backpack", std::move(bp_obj));
    }

    petit::JsonValue vt_obj = petit::JsonValue::object();
    for (std::size_t i = 0; i < petit::perception::onnx::kActiveModelCount; ++i) {
        const auto id = static_cast<petit::perception::onnx::ModelId>(i);
        const auto end_s = vision_observer.stats(id);
        const auto& start_s = vision_start[i];
        const std::uint64_t d_obs = saturating_sub_u64(end_s.observed_count, start_s.observed_count);
        const std::uint64_t d_hard = saturating_sub_u64(end_s.hard_emitted_count, start_s.hard_emitted_count);
        const std::uint64_t d_uni = saturating_sub_u64(end_s.uniform_emitted_count, start_s.uniform_emitted_count);
        const std::uint64_t d_thr = saturating_sub_u64(end_s.throttled_count, start_s.throttled_count);
        if (d_obs == 0u && d_hard == 0u && d_uni == 0u && d_thr == 0u) {
            continue;
        }
        petit::JsonValue m_obj = petit::JsonValue::object();
        m_obj.set("observed", static_cast<std::int64_t>(d_obs));
        m_obj.set("hard_emitted", static_cast<std::int64_t>(d_hard));
        m_obj.set("uniform_emitted", static_cast<std::int64_t>(d_uni));
        m_obj.set("throttled", static_cast<std::int64_t>(d_thr));
        vt_obj.set(petit::perception::onnx::model_id_to_string(id), std::move(m_obj));
    }
    if (!vt_obj.as_object().empty()) {
        obj.set("vision_telemetry", std::move(vt_obj));
    }

    return obj;
}

void persist_and_emit_task_result(const std::filesystem::path& result_dir,
                                  const AgentLogSink& log_sink,
                                  const std::optional<petit::ActiveTaskContext>& active,
                                  std::string_view json_payload) {
    if (active.has_value()) {
        (void)petit::write_task_result_atomic(result_dir, *active, std::string(json_payload));
    }
    const petit::common::ProtocolEmitter emitter(
        [&log_sink](std::string_view line) { log_sink.emit_line(line, false); });
    emitter.emit_task_result(json_payload);
}

void handle_termination_signal(int /*sig*/) {
    g_signal_stop.store(true, std::memory_order_relaxed);
}

std::string get_env_str(const char* key, const char* fallback = "") {
    if (key == nullptr || key[0] == '\0') {
        return std::string(fallback ? fallback : "");
    }
    return petit::common::get_runtime_env_or(key, fallback ? fallback : "");
}

void apply_managed_env_vars(const std::map<std::string, std::string>& env_map) {
    // 进程内模式严禁调用不线程安全的 POSIX setenv/unsetenv 修改宿主全局 environ（会与 ART/Bionic 并发 getenv 竞态）；
    // 统一写入 L0 线程安全托管快照，由全仓 25 处读端通过 petit::common::get_runtime_env 读取。
    petit::common::set_managed_runtime_env(env_map);
}

void apply_maa_inference_ep_once_for_resource(const AgentRuntime& rt, MaaResource* res) {
    if (!rt.api) {
        return;
    }
    const auto& api = *rt.api;
    const auto ep = rt.inference_ep;
    // V-01: 默认配置下本端 ORT 走纯 CPU，若跳过设置让 MaaFramework 保持 Auto(0)，
    // Android 端 PP-OCRv6 会误选慢 3-11x 的 NNAPI；因此在此统一显式锁定 CPU(1)。
    const auto plan = petit::resolve_maa_ep_dispatch_plan(ep, petit::ort_auto_uses_cpu_only());
    if (!res) {
        if (!plan.skip_auto) {
            rt.log_diag("提示: 无法获取 MaaResource，跳过 InferenceEp=" +
                        std::string(petit::inference_ep_to_string(plan.effective_ep)) + " 设置");
        }
        return;
    }
    std::lock_guard<std::mutex> lk(rt.ep_apply_mutex);
    const auto outcome = petit::apply_inference_ep_option_state(
        rt.ep_applied,
        rt.last_applied_ep_val,
        plan.maa_ep_value,
        plan.skip_auto,
        [&](std::int32_t val) {
            if (!api.ResourceSetOption) {
                return false;
            }
            MaaInferenceExecutionProvider opt_val = val;
            return api.ResourceSetOption(
                       res,
                       MaaResOption_InferenceExecutionProvider,
                       &opt_val,
                       static_cast<MaaOptionValueSize>(sizeof(opt_val))) != 0;
        });
    if (outcome == petit::EpApplyOutcome::Failed) {
        rt.log_diag("提示: MaaResourceSetOption(InferenceExecutionProvider=" +
                    std::string(petit::inference_ep_to_string(plan.effective_ep)) +
                    ", val=" + std::to_string(plan.maa_ep_value) +
                    ") 返回 false（资源可能已加载或当前构建不支持该 EP），保持现有后端");
    } else if (outcome == petit::EpApplyOutcome::Applied) {
        rt.log_diag("已应用 InferenceExecutionProvider=" +
                    std::string(petit::inference_ep_to_string(plan.effective_ep)) +
                    " (requested=" + std::string(petit::inference_ep_to_string(ep)) +
                    ", val=" + std::to_string(plan.maa_ep_value) + ")");
    }
}

void apply_maa_inference_ep_once(const AgentRuntime& rt, MaaContext* ctx, MaaTasker* tasker) {
    if (!rt.api) {
        return;
    }
    const auto& api = *rt.api;
    MaaTasker* effective_tasker = tasker ? tasker : (ctx ? api.ContextGetTasker(ctx) : nullptr);
    MaaResource* res = effective_tasker ? api.TaskerGetResource(effective_tasker) : nullptr;
    apply_maa_inference_ep_once_for_resource(rt, res);
}

struct ActionSession {
    const MaaApiTable& api;
    MaaTasker* tasker = nullptr;
    MaaController* ctrl = nullptr;
    SystemClock clock;
    MaaTouchBackend touch_backend;
    petit::TouchGuard touch_guard;
    MaaTextInputProvider text_input;
    MaaAppLauncher app_launcher;
    MaaFrameSource frame_source;
    MaaOcrProvider ocr;
    petit::CoordMapper mapper;
    petit::BiteDetector bite;
    petit::FoodVision food;
    petit::DialogueDetector dialogue;
    petit::TemplateHudProbe hud_probe;
    petit::VisionBundle vision;
    petit::ViewportGeometrySettler viewport_settler;
    const AgentRuntime* runtime_ref = nullptr;
    petit::TaskContext task_ctx;
    // 声明在 ocr 与 task_ctx 之后：析构时按逆序先 drain() 并 join 后台线程，再释放 MaaOcrProvider 与 MaaContext。
    std::unique_ptr<petit::AsyncCatchSettler> async_catch_settler;

    ActionSession(MaaContext* ctx, const AgentRuntime& rt, bool load_v2_vision)
        : api(*rt.api),
          tasker(api.ContextGetTasker(ctx)),
          ctrl(tasker ? api.TaskerGetController(tasker) : nullptr),
          clock(&rt),
          touch_backend(api, ctrl, rt.capability.ui_tap_hold_ms),
          touch_guard(touch_backend, rt.capability, &clock),
          text_input(api, ctrl),
          app_launcher(api, ctrl),
          frame_source(api, ctrl),
          ocr(api, ctx, tasker),
          mapper(1280, 720, rt.safe_insets),
          runtime_ref(&rt) {
        apply_maa_inference_ep_once(rt, ctx, tasker);
        frame_source.set_log_callback([rt_ptr = &rt](std::string_view msg) {
            rt_ptr->log_diag(msg);
        });
        viewport_settler.base_safe_insets = rt.safe_insets;
        viewport_settler.ref_short_side = rt.safe_insets_ref_short_side;
        auto first = frame_source.capture();
        if (first.ok()) {
            (void)viewport_settler.observe_frame(first.value.view(), mapper);
        } else if (ctrl) {
            int32_t rw = 0, rh = 0;
            if (api.ControllerGetResolution(ctrl, &rw, &rh) && rw > 0 && rh > 0) {
                const auto scaled_insets = petit::CoordMapper::scale_safe_insets(
                    rt.safe_insets, rw, rh, rt.safe_insets_ref_short_side);
                mapper.update_frame_geometry(rw, rh, scaled_insets);
            }
        }
        if (auto pr = mapper.load_profiles(rt.resolver); !pr.ok()) {
            rt.log_stderr("警告: 加载校准 profile 失败: " + pr.error);
        }
        {
            const auto eff = mapper.safe_insets();
            const auto sr = mapper.safe_rect();
            const auto ep = mapper.bottom_anchored_point("eat_button");
            rt.log_diag("视口映射: frame=" + std::to_string(mapper.frame_width()) + "x" +
                        std::to_string(mapper.frame_height()) +
                        " eff_insets=" + std::to_string(eff.left) + "," + std::to_string(eff.top) + "," +
                        std::to_string(eff.right) + "," + std::to_string(eff.bottom) +
                        " settled=" + std::to_string(viewport_settler.settled ? 1 : 0) +
                        " safe_rect=" + std::to_string(sr.x) + "," + std::to_string(sr.y) + "," +
                        std::to_string(sr.w) + "x" + std::to_string(sr.h) +
                        " eat_button=(" + std::to_string(ep.x) + "," + std::to_string(ep.y) + ")");
        }
        (void)bite.load_from_resolver(rt.resolver, mapper.scale());
        if (!viewport_settler.settled) {
            frame_source.set_frame_observer([this](const petit::ImageView& fv) {
                if (viewport_settler.settled || runtime_ref == nullptr) return;
                bool size_changed = false;
                bool scale_changed = false;
                const bool changed = viewport_settler.observe_frame(fv, mapper, &size_changed, &scale_changed);
                if (changed) {
                    if (size_changed) {
                        if (auto pr = mapper.load_profiles(runtime_ref->resolver); !pr.ok()) {
                            runtime_ref->log_stderr("警告: 延迟刷新校准 profile 失败: " + pr.error);
                        }
                    }
                    if (scale_changed || size_changed) {
                        (void)bite.load_from_resolver(runtime_ref->resolver, mapper.scale());
                    }
                    const auto eff = mapper.safe_insets();
                    const auto sr = mapper.safe_rect();
                    runtime_ref->log_diag("视口延迟稳定刷新: frame=" + std::to_string(mapper.frame_width()) + "x" +
                                          std::to_string(mapper.frame_height()) +
                                          " eff_insets=" + std::to_string(eff.left) + "," + std::to_string(eff.top) + "," +
                                          std::to_string(eff.right) + "," + std::to_string(eff.bottom) +
                                          " safe_rect=" + std::to_string(sr.x) + "," + std::to_string(sr.y) + "," +
                                          std::to_string(sr.w) + "x" + std::to_string(sr.h));
                }
                if (viewport_settler.settled) {
                    frame_source.set_frame_observer({});
                }
            });
        }
        (void)food.load_from_resolver(rt.resolver);
        (void)dialogue.load_from_resolver(rt.resolver);
        (void)hud_probe.load_from_resolver(rt.resolver);
        if (load_v2_vision) {
            std::vector<std::string> warns;
            vision.load_from_resolver(rt.resolver, &warns);
            for (const auto& w : warns) {
                rt.log_diag("提示(模板可选): " + w);
            }
        }
        vision.bobber.set_reticle_classifier(&rt.coastal_ai.reticle);

        task_ctx.frames = &frame_source;
        task_ctx.touch = &touch_guard;
        task_ctx.ocr = &ocr;
        task_ctx.clock = &clock;
        task_ctx.mapper = &mapper;
        task_ctx.bite = &bite;
        task_ctx.food = &food;
        task_ctx.dialogue = &dialogue;
        task_ctx.hud_probe = hud_probe.has_rod_template() ? &hud_probe : nullptr;
        task_ctx.text_input = &text_input;
        task_ctx.app_launcher = &app_launcher;
        task_ctx.resolver = &rt.resolver;
        task_ctx.vision = &vision;
        task_ctx.coastal_ai = &rt.coastal_ai;
        task_ctx.knock_gate = &petit::global_knock_audio_gate();
        task_ctx.request_task_stop = [this]() {
            if (tasker != nullptr) {
                (void)api.TaskerPostStop(tasker);
            }
        };
        task_ctx.is_stopping = [this]() {
            return (runtime_ref != nullptr && runtime_ref->is_stop_requested()) ||
                   (tasker != nullptr && api.TaskerStopping(tasker) != 0);
        };
        task_ctx.is_stopping_fresh = task_ctx.is_stopping;
        frame_source.set_stop_checker(task_ctx.is_stopping_fresh);
        task_ctx.log = [rt_ptr = &rt](std::string_view msg) {
            rt_ptr->log_from_ctx(msg);
        };
        if (load_v2_vision) {
            async_catch_settler = std::make_unique<petit::AsyncCatchSettler>(
                &ocr, task_ctx.log, rt.result_dir);
            task_ctx.async_catch_settler = async_catch_settler.get();
        }
        if (!rt.result_dir.empty()) {
            std::string active_exec_id;
            if (const auto owner = petit::read_active_task_context(rt.result_dir); owner.has_value()) {
                active_exec_id = owner->execution_id;
                petit::bind_task_metrics(task_ctx, *owner);
            }
            const auto result_dir = rt.result_dir;
            task_ctx.stop_attribution = [result_dir, active_exec_id]() {
                return petit::read_stop_signal(result_dir, active_exec_id);
            };
        }
    }
};

struct InProcSession {
    MaaResource* resource = nullptr;
    MaaApiTable api{};
    AgentRuntime runtime{};
    std::vector<const char*> registered_names;
    std::vector<const char*> registered_recos;
};

} // namespace

void AgentLogSink::emit_line(std::string_view line, bool from_stderr) const {
    static std::mutex g_log_sink_mu;
    std::lock_guard<std::mutex> lk(g_log_sink_mu);
    if (callback != nullptr) {
        std::string owned(line);
        callback(owned.c_str(), from_stderr ? 1 : 0, user_data);
        return;
    }
    FILE* stream = from_stderr ? stderr : stdout;
    std::fwrite(line.data(), 1, line.size(), stream);
    std::fputc('\n', stream);
    std::fflush(stream);
}

bool is_global_signal_stop() {
    return g_signal_stop.load(std::memory_order_relaxed);
}

void set_global_signal_stop(bool value) {
    g_signal_stop.store(value, std::memory_order_relaxed);
}

std::string_view safe_sv(const char* s) {
    return s ? std::string_view(s) : std::string_view{};
}

std::optional<std::uint64_t> parse_proc_statm_rss_kib(std::string_view statm_text,
                                                      std::uint64_t page_size_bytes) noexcept {
    if (page_size_bytes == 0u || statm_text.empty()) {
        return std::nullopt;
    }

    std::size_t pos = 0u;
    const std::size_t len = statm_text.size();
    constexpr std::uint64_t kMaxU64 = std::numeric_limits<std::uint64_t>::max();

    auto parse_u64_token = [&]() -> std::optional<std::uint64_t> {
        while (pos < len && is_ascii_space(statm_text[pos])) {
            ++pos;
        }
        if (pos >= len) {
            return std::nullopt;
        }
        const std::size_t start = pos;
        std::uint64_t val = 0u;
        while (pos < len && !is_ascii_space(statm_text[pos])) {
            const char ch = statm_text[pos];
            if (ch < '0' || ch > '9') {
                return std::nullopt;
            }
            const auto digit = static_cast<std::uint64_t>(ch - '0');
            if (val > (kMaxU64 - digit) / 10u) {
                return std::nullopt;
            }
            val = val * 10u + digit;
            ++pos;
        }
        if (pos == start) {
            return std::nullopt;
        }
        return val;
    };

    // 第 1 字段：size（虚拟内存总页数），先验证合法性再读第 2 字段 resident。
    if (!parse_u64_token().has_value()) {
        return std::nullopt;
    }
    const auto resident_pages_opt = parse_u64_token();
    if (!resident_pages_opt.has_value()) {
        return std::nullopt;
    }

    const std::uint64_t resident_pages = *resident_pages_opt;
    const std::uint64_t full_k = resident_pages / 1024u;
    const std::uint64_t rem = resident_pages % 1024u;
    if (full_k > kMaxU64 / page_size_bytes) {
        return std::nullopt;
    }
    const std::uint64_t high = full_k * page_size_bytes;

    std::uint64_t low = 0u;
    if (rem > 0u) {
        if (page_size_bytes <= kMaxU64 / rem) {
            low = (rem * page_size_bytes) / 1024u;
        } else {
            const std::uint64_t pq = page_size_bytes / 1024u;
            const std::uint64_t pr = page_size_bytes % 1024u;
            if (pq > kMaxU64 / rem) {
                return std::nullopt;
            }
            const std::uint64_t low_hi = rem * pq;
            const std::uint64_t low_lo = (rem * pr) / 1024u;
            if (low_hi > kMaxU64 - low_lo) {
                return std::nullopt;
            }
            low = low_hi + low_lo;
        }
    }
    if (high > kMaxU64 - low) {
        return std::nullopt;
    }
    return high + low;
}

std::optional<std::uint64_t> read_process_rss_kib() noexcept {
#if defined(__linux__) || defined(__ANDROID__)
    const long page_sz = ::sysconf(_SC_PAGESIZE);
    if (page_sz <= 0) {
        return std::nullopt;
    }
    std::FILE* fp = std::fopen("/proc/self/statm", "rb");
    if (fp == nullptr) {
        return std::nullopt;
    }
    char buf[256] = {};
    const std::size_t n = std::fread(buf, 1u, sizeof(buf) - 1u, fp);
    std::fclose(fp);
    if (n == 0u) {
        return std::nullopt;
    }
    return parse_proc_statm_rss_kib(std::string_view(buf, n), static_cast<std::uint64_t>(page_sz));
#else
    return std::nullopt;
#endif
}

bool AgentRuntime::is_stop_requested() const {
    return stop_requested.load(std::memory_order_relaxed) || is_global_signal_stop();
}

void AgentRuntime::log_stderr(std::string_view msg) const {
    std::string line = "[petit-agent] ";
    line.append(msg.data(), msg.size());
    log_sink.emit_line(line, true);
}

void AgentRuntime::log_diag(std::string_view msg) const {
    std::string line = "[petit-agent] ";
    line.append(msg.data(), msg.size());
    log_sink.emit_line(line, false);
}

void AgentRuntime::log_user(const char* level, std::string_view msg) const {
    const petit::common::ProtocolEmitter emitter(
        [this](std::string_view line) { log_sink.emit_line(line, false); });
    emitter.emit_level_log(level != nullptr ? std::string_view(level) : std::string_view("INFO"), msg);
}

void AgentRuntime::log_from_ctx(std::string_view msg) const {
    if (petit::common::is_protocol_line(msg)) {
        log_sink.emit_line(msg, false);
        return;
    }
    if (petit::common::is_level_log_line(msg)) {
        // 保留既有 @@PETIT:<LEVEL>@@ 前缀，仅对正文执行单行净化与敏感词脱敏。
        const std::size_t sep = msg.find("@@ ");
        if (sep != std::string_view::npos) {
            const std::string_view prefix = msg.substr(0, sep + 3u);
            const std::string_view body = msg.substr(sep + 3u);
            const std::string clean_body =
                petit::common::sanitize_sensitive_text(petit::common::sanitize_single_line(body));
            if (clean_body.empty()) {
                return;
            }
            log_sink.emit_line(petit::common::ProtocolEmitter::format_prefixed(prefix, clean_body), false);
            return;
        }
    }
    const auto line = petit::classify_user_log(msg);
    log_user(line.level, line.text);
}

void AgentRuntime::emit_structured_task_result(
    const StartGameResult& r,
    std::string_view action_name,
    const std::optional<ActiveTaskContext>* active_snapshot) const {
    const auto active = (active_snapshot != nullptr)
                            ? *active_snapshot
                            : petit::read_active_task_context(result_dir);
    const petit::ActiveTaskContext eff_ctx = active.has_value() ? *active : petit::ActiveTaskContext{};
    const std::string base_payload = petit::format_start_game_result_json(r, eff_ctx, action_name);
    const std::string json_payload = petit::common::enrich_task_result_json_with_descriptor(
        base_payload, action_name, eff_ctx.task_name);
    persist_and_emit_task_result(result_dir, log_sink, active, json_payload);
}

void AgentRuntime::emit_generic_task_result(
    const petit::common::TaskResultPayload& payload,
    const std::optional<ActiveTaskContext>* active_snapshot) const {
    petit::common::TaskResultPayload enriched = payload;
    const auto active = (active_snapshot != nullptr)
                            ? *active_snapshot
                            : petit::read_active_task_context(result_dir);
    if (active.has_value()) {
        if (enriched.execution_id.empty()) enriched.execution_id = active->execution_id;
        if (enriched.task_instance_id.empty()) enriched.task_instance_id = active->task_instance_id;
        if (enriched.task_attempt == 0) enriched.task_attempt = active->task_attempt;
        if (enriched.display_generation == 0) enriched.display_generation = active->display_generation;
    }
    // 单次解析 TaskDescriptor，直接填充 domain/maturity 并一次 dump，消除重复查表与 JSON parse/dump 往返。
    const petit::common::TaskDescriptor* desc =
        petit::common::find_task_descriptor_for_action(enriched.action);
    if (desc == nullptr && active.has_value() && !active->task_name.empty()) {
        desc = petit::common::find_task_descriptor(active->task_name);
    }
    if (desc != nullptr) {
        enriched.domain.assign(desc->domain.data(), desc->domain.size());
        enriched.maturity = desc->maturity;
    } else {
        enriched.maturity = petit::common::TaskMaturity::Experimental;
    }
    const std::string json_payload = petit::common::format_task_result_json(enriched);
    persist_and_emit_task_result(result_dir, log_sink, active, json_payload);
}

void AgentRuntime::init_from_config(const std::filesystem::path& working_dir, std::string_view env_json) {
    // 每次会话初始化清空进程共享的 10 分钟断网滑窗配额，避免上一轮断网熔断污染新会话。
    petit::services::shared_session_network_quota().reset();
    std::map<std::string, std::string> env_map;
    bool has_env_object = false;
    if (!env_json.empty()) {
        auto parsed = petit::parse_json(env_json);
        if (parsed.ok() && parsed.value.is_object()) {
            has_env_object = true;
            for (const auto& [k, v] : parsed.value.as_object()) {
                if (v.is_string()) {
                    env_map[k] = v.as_string();
                } else if (v.is_number() || v.is_bool()) {
                    env_map[k] = v.dump();
                }
            }
        } else {
            log_stderr("警告: env_json 解析失败，将回退进程环境变量");
        }
    }
    if (has_env_object) {
        apply_managed_env_vars(env_map);
    }
    (void)petit::common::sync_runtime_log_level_from_env();
    petit::common::OperationTracer::refresh_enabled_from_env();

    auto read_cfg = [&](const char* key, const char* fallback) -> std::string {
        if (auto it = env_map.find(key); it != env_map.end()) {
            return it->second;
        }
        return get_env_str(key, fallback);
    };

    std::filesystem::path base_pi = working_dir;
    if (base_pi.empty()) {
        std::error_code ec;
        const auto cwd = std::filesystem::current_path(ec);
        base_pi = ec ? std::filesystem::path(".") : cwd;
    }
    const auto pi_res_json = read_cfg("PI_RESOURCE", "");
    std::filesystem::path ov_root;
    const auto ov_env = read_cfg("PETIT_OVERRIDES_DIR", "");
    if (!ov_env.empty()) {
        ov_root = std::filesystem::path(ov_env);
    }
    if (has_env_object) {
        resolver = petit::ResourceResolver::from_pi_resource_json(base_pi, pi_res_json, std::move(ov_root));
        const auto hf_env = read_cfg("PETIT_HOTFIX_DIR", "");
        const auto hf_hd_env = read_cfg("PETIT_HOTFIX_1080P_DIR", "");
        const auto mhf_env = read_cfg("PETIT_MODEL_HOTFIX_DIR", "");
        if (!hf_env.empty() || !hf_hd_env.empty() || !mhf_env.empty()) {
            resolver.attach_hotfix_layers(base_pi, hf_env, hf_hd_env, mhf_env);
        }
    } else {
        resolver = petit::ResourceResolver::from_environment(base_pi);
    }

    // 加载 L2 守卫/词表热更配置（task_profiles/l2_guards.json），支持自由覆写与缺省安全回退。
    {
        const auto l2_profile = petit::common::TaskProfile::load(&resolver, "task_profiles/l2_guards.json");
        auto& lexicon = petit::perception::UiLexicon::instance();
        lexicon.reset_overrides();
        if (const auto lex_ov = l2_profile.root().section("ui_lexicon_overrides");
            lex_ov.valid() && lex_ov.raw() != nullptr && !lex_ov.raw()->as_object().empty()) {
            const auto ov_res = lexicon.load_overrides_json(lex_ov.raw()->dump(), /*replace_categories=*/true);
            if (!ov_res.ok()) {
                log_stderr("警告: 加载 l2_guards.json ui_lexicon_overrides 失败: " + ov_res.error);
            }
        }
        petit::ClaimVision::configure_from_profile(l2_profile);
    }

    const auto result_dir_env = read_cfg("PETIT_RESULT_DIR", "");
    result_dir = result_dir_env.empty() ? std::filesystem::path{} : std::filesystem::path(result_dir_env);

    const auto mode_str = read_cfg("PETIT_BACKEND_MODE", "shizuku");
    capability = petit::capability_for_backend(petit::parse_backend_mode(mode_str));
    display_mode = read_cfg("PETIT_DISPLAY_MODE", "virtual");
    inference_ep = petit::parse_inference_ep(read_cfg("PETIT_INFERENCE_EP", "auto"));

    const auto insets_str = read_cfg("PETIT_SAFE_INSETS", "0,0,0,0");
    auto parsed_insets = petit::CoordMapper::parse_safe_insets(insets_str);
    if (parsed_insets.ok()) {
        safe_insets = parsed_insets.value;
    } else {
        log_stderr("警告: " + parsed_insets.error + "，已回退 0,0,0,0");
        safe_insets = {};
    }
    safe_insets_ref_short_side = 0;
    const auto ref_short_str = read_cfg("PETIT_SAFE_INSETS_REF_SHORT_SIDE", "");
    if (!ref_short_str.empty()) {
        if (const auto parsed_ref = petit::common::parse_int(ref_short_str); parsed_ref.has_value()) {
            if (*parsed_ref > 0) {
                safe_insets_ref_short_side = *parsed_ref;
            }
        } else {
            log_stderr("警告: PETIT_SAFE_INSETS_REF_SHORT_SIDE 非法: " + ref_short_str);
        }
    }

    // 绑定统一模型诊断发射器（MODEL_EP_FALLBACK / MODEL_EP_CIRCUIT_OPEN / 5s 限流错误走 @@PETIT:METRIC@@）。
    petit::perception::onnx::ModelDiagnostics::instance().set_emitter(
        petit::common::ProtocolEmitter([sink = log_sink](std::string_view line) {
            if (!line.empty()) {
                sink.emit_line(line, false);
            }
        }));
    // 绑定 L0 全局诊断日志器，将底层与离线探针辅助诊断统一汇入运行时日志汇（保持敏感词脱敏一致）。
    petit::common::Logger::instance().set_sink(
        [sink = log_sink](petit::common::LogLevel /*level*/,
                          std::string_view tag,
                          std::string_view msg,
                          bool to_stderr) {
            const std::string clean_msg = petit::common::sanitize_sensitive_text(msg);
            if (clean_msg.empty()) {
                return;
            }
            const std::string_view eff_tag = tag.empty() ? std::string_view("petit-agent") : tag;
            std::string line;
            line.reserve(eff_tag.size() + clean_msg.size() + 4u);
            line.push_back('[');
            line.append(eff_tag);
            line.append("] ");
            line.append(clean_msg);
            sink.emit_line(line, to_stderr);
        });

    auto ai_load_opts = petit::CoastalAiLoadOptions::from_env();
    ai_load_opts.inference_ep = inference_ep;
    ai_load_opts.experimental_mobile_models =
        petit::parse_experimental_mobile_models_flag(read_cfg("PETIT_EXPERIMENTAL_MOBILE_MODELS", "0"));
    ai_load_opts.load_beachcombing_detectors = false;
    // 启动期按需懒加载：零常驻线程池占用，进入具体 Action 时由 ModelRegistry 按需加载并按空闲 TTL 释放。
    ai_load_opts.lazy_load = true;
    coastal_ai.configure_lazy(resolver, ai_load_opts);

    // 复用唯一 OrtRuntime::instance()，消除原启动期重复 probe_onnxruntime_library dlopen 开销。
    const auto& ort_rt = petit::OrtRuntime::instance();
    const std::string ort_tag = ort_rt.available()
        ? (ort_rt.version_string() + "/api" + std::to_string(ort_rt.api_version()))
        : ("degraded:" + ort_rt.last_error());

    const std::string res_bundle_tag = resolver.overlay_resource_roots().empty()
        ? std::string("720p_default")
        : ("overlay:" + resolver.overlay_resource_roots().back().filename().string());

    log_diag("启动参数 v0.2 backend=" + std::string(petit::backend_mode_to_string(capability.mode)) +
             " display=" + display_mode +
             " res=" + res_bundle_tag +
             " insets=" + insets_str +
             " insets_ref_short=" + std::to_string(safe_insets_ref_short_side) +
             " ep=" + std::string(petit::inference_ep_to_string(inference_ep)) +
             " mobile_exp=" + std::string(ai_load_opts.experimental_mobile_models ? "1" : "0") +
             " fish_det=lazy" +
             " ort=" + ort_tag);
    log_diag("ModelRegistry 懒加载已就绪: ort=" + ort_tag + " " + coastal_ai.load_report().format_diag_summary());
}

void AgentRuntime::init_from_env() {
    std::error_code ec;
    const auto cwd = std::filesystem::current_path(ec);
    init_from_config(ec ? std::filesystem::path(".") : cwd, {});
}

MaaBool run_guarded_action(MaaContext* context,
                           const char* custom_action_param,
                           void* trans_arg,
                           const char* name,
                           bool load_v2_vision,
                           const std::function<bool(TaskContext&, std::string_view)>& fn,
                           bool emit_generic_ack,
                           bool is_leaf_action) {
    const auto* rt = static_cast<const AgentRuntime*>(trans_arg);
    if (!context || !rt || !rt->api) return 0;
    const std::string action_name = (name != nullptr && name[0] != '\0') ? std::string(name) : std::string("unknown");
    (void)petit::common::sync_runtime_log_level_from_env();
    // 动作入口一次性冻结 active_task.json 快照，防止退出重读时串写后继任务结果文件。
    const std::optional<petit::ActiveTaskContext> entry_active = petit::read_active_task_context(rt->result_dir);
    const std::string env_run_id = petit::common::trim_ascii(get_env_str("PETIT_RUN_ID"));
    const std::string ctx_execution_id =
        (entry_active.has_value() && !entry_active->execution_id.empty()) ? entry_active->execution_id : env_run_id;
    const std::string ctx_task_name =
        (entry_active.has_value() && !entry_active->task_name.empty()) ? entry_active->task_name : action_name;
    const std::string ctx_task_instance_id = entry_active.has_value() ? entry_active->task_instance_id : std::string{};
    const int ctx_task_attempt = entry_active.has_value() ? entry_active->task_attempt : 0;
    const std::string ctx_trace_id =
        petit::common::sanitize_hex_id(get_env_str("PETIT_TRACE_ID"), petit::common::kMaxTraceIdLen);
    const std::string ctx_span_id =
        petit::common::sanitize_hex_id(get_env_str("PETIT_SPAN_ID"), petit::common::kMaxSpanIdLen);
    const petit::common::ScopedLogContext log_ctx_guard(
        ctx_execution_id, ctx_task_name, ctx_task_instance_id, ctx_task_attempt,
        /*round_index=*/-1, /*op_stage=*/{}, ctx_trace_id, ctx_span_id);
    const auto started_at = std::chrono::steady_clock::now();
    auto elapsed_ms_now = [&]() -> std::int64_t {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now() - started_at)
            .count();
    };
    auto emit_result = [&](bool ok,
                           std::string outcome,
                           petit::ErrorCode err_code,
                           std::string err_override,
                           std::string stage,
                           std::string detail,
                           bool stop_req,
                           bool is_fallback) {
        // 声明式 Pipeline 薄叶子动作严禁向外层任务发射 TASK_RESULT，避免抢占或污染整任务终态。
        if (is_leaf_action) {
            return;
        }
        petit::common::TaskResultPayload res{};
        res.action = action_name;
        res.ok = ok;
        res.outcome = std::move(outcome);
        res.error_code = err_code;
        res.error_code_override = std::move(err_override);
        res.stage = std::move(stage);
        res.detail = std::move(detail);
        res.elapsed_ms = elapsed_ms_now();
        res.stop_requested = stop_req;
        res.is_fallback = is_fallback;
        rt->emit_generic_task_result(res, &entry_active);
    };
    std::atomic<bool> inner_task_result_emitted{false};
    auto op_tracer = std::make_unique<petit::common::OperationTracer>(
        ctx_task_name, action_name, std::string{}, petit::common::ProtocolEmitter{});
    const petit::common::ScopedOpTracerBinding op_tracer_binding(op_tracer.get());
    petit::ModelMetricsScope model_metrics_scope(ctx_task_name, action_name);

    // 动作入口一次性采样跨动作常驻组件基线与进程 RSS（零后台线程、零轮询）。
    petit::BackpackRecognizerStats backpack_start = rt->coastal_ai.backpack_item_ai.stats();
    std::array<petit::perception::onnx::VisionModelTelemetryStats,
               petit::perception::onnx::kActiveModelCount>
        vision_telemetry_start{};
    {
        const auto& obs = rt->coastal_ai.registry().telemetry_observer();
        for (std::size_t i = 0; i < petit::perception::onnx::kActiveModelCount; ++i) {
            vision_telemetry_start[i] = obs.stats(static_cast<petit::perception::onnx::ModelId>(i));
        }
    }
    const std::optional<std::uint64_t> rss_start_kib = read_process_rss_kib();
    std::optional<OcrProviderStats> captured_ocr_stats;
    const MaaOcrProvider* live_ocr_ptr = nullptr;
    std::optional<petit::BackpackRecognizerStats> captured_backpack_end;
    std::function<void(std::string_view)> diag_metric_sink;
    bool action_diag_flushed = false;

    auto flush_all_metrics = [&]() {
        // 薄叶子动作耗时由 MaaFramework Node.Action.* 节点级回调统计，禁止刷出 task_timing 截断原生遥测。
        if (is_leaf_action) {
            return;
        }
        (void)op_tracer->flush_task_timing();
        model_metrics_scope.flush();
        if (!action_diag_flushed) {
            action_diag_flushed = true;
            if (diag_metric_sink) {
                const std::optional<OcrProviderStats> ocr_stats =
                    (live_ocr_ptr != nullptr) ? std::optional<OcrProviderStats>(live_ocr_ptr->stats())
                                               : captured_ocr_stats;
                const petit::BackpackRecognizerStats backpack_end =
                    captured_backpack_end.has_value() ? *captured_backpack_end
                                                      : rt->coastal_ai.backpack_item_ai.stats();
                const std::optional<std::uint64_t> rss_end_kib = read_process_rss_kib();
                const petit::JsonValue diag_obj = build_action_diag_summary_json(
                    ctx_task_name,
                    action_name,
                    rss_start_kib,
                    rss_end_kib,
                    ocr_stats,
                    backpack_start,
                    backpack_end,
                    vision_telemetry_start,
                    rt->coastal_ai.registry().telemetry_observer());
                diag_metric_sink(petit::common::ProtocolEmitter::format_metric_json(diag_obj));
            }
        }
    };
    auto fresh_stop_now = [&]() -> bool {
        if (rt->is_stop_requested()) return true;
        if (rt->api->ContextGetTasker != nullptr && rt->api->TaskerStopping != nullptr) {
            if (MaaTasker* t = rt->api->ContextGetTasker(context); t != nullptr) {
                return rt->api->TaskerStopping(t) != 0;
            }
        }
        return false;
    };
    try {
        ActionSession session(context, *rt, load_v2_vision);
        // 紧跟 ActionSession 声明 RAII 守卫（按 C++ 逆序规则必然早于 session 析构），
        // 在异常栈展开离开 try 前快照 session.ocr.stats()，彻底杜绝 catch 路径访问已析构 session 的 UAF。
        struct ScopedOcrStatsCapture {
            const MaaOcrProvider*& live_ptr;
            std::optional<OcrProviderStats>& captured;
            ScopedOcrStatsCapture(const MaaOcrProvider*& ptr,
                                  const MaaOcrProvider* ocr_inst,
                                  std::optional<OcrProviderStats>& dst) noexcept
                : live_ptr(ptr), captured(dst) {
                live_ptr = ocr_inst;
            }
            ~ScopedOcrStatsCapture() noexcept {
                if (live_ptr != nullptr) {
                    captured = live_ptr->stats();
                    live_ptr = nullptr;
                }
            }
            ScopedOcrStatsCapture(const ScopedOcrStatsCapture&) = delete;
            ScopedOcrStatsCapture& operator=(const ScopedOcrStatsCapture&) = delete;
        } ocr_stats_guard(live_ocr_ptr, &session.ocr, captured_ocr_stats);
        if (!session.ctrl) {
            const std::string msg = action_name + ": 无法获取 MaaController";
            rt->log_stderr(msg);
            emit_result(false, "FAILED", petit::ErrorCode::EnvRuntimeUnavailable, {},
                        "init_controller", msg, false, false);
            return 0;
        }
        // 统一绑定经 bind_task_metrics 包装的 task_ctx.log（按值拷贝，零悬空引用），
        // 确保 round_metrics / task_timing / model_inference_summary / action_diag_summary 自动携带四元归属字段。
        auto metric_log = session.task_ctx.log;
        diag_metric_sink = metric_log;
        op_tracer->set_emitter(petit::common::ProtocolEmitter(metric_log));
        model_metrics_scope.set_emitter([metric_log](const std::string& line) {
            if (!line.empty() && metric_log) metric_log(line);
        });
        session.task_ctx.tracer = op_tracer.get();
        const std::string_view param_sv = safe_sv(custom_action_param);
        if (emit_generic_ack &&
            !petit::coastal::emit_generic_config_ack_v2_if_present(session.task_ctx, action_name, param_sv)) {
            flush_all_metrics();
            emit_result(false, "FAILED", petit::ErrorCode::TaskInvalidConfig, {},
                        "config_ack", "配置语义校验未通过", false, false);
            return 0;
        }
        petit::AccountUidReader::maybe_detect_for_execution(session.task_ctx, rt->result_dir);
        auto base_log = session.task_ctx.log;
        const std::string entry_task_name = entry_active.has_value() ? entry_active->task_name : std::string{};
        session.task_ctx.log = [base_log = std::move(base_log),
                                &inner_task_result_emitted,
                                &flush_all_metrics,
                                action_name,
                                entry_task_name](std::string_view msg) {
            if (petit::common::starts_with(msg, petit::common::kPrefixTaskResult)) {
                flush_all_metrics();
                inner_task_result_emitted.store(true, std::memory_order_relaxed);
                if (base_log) {
                    const std::string_view body = msg.substr(petit::common::kPrefixTaskResult.size());
                    const std::string enriched_body =
                        petit::common::enrich_task_result_json_with_descriptor(body, action_name, entry_task_name);
                    base_log(petit::common::ProtocolEmitter::format_prefixed(
                        petit::common::kPrefixTaskResult, enriched_body));
                }
                return;
            }
            if (base_log) {
                base_log(msg);
            }
        };
        if (session.async_catch_settler) {
            session.async_catch_settler->update_log_sink(session.task_ctx.log);
        }
        // 按需准备本 Action 必需的最小模型集（自动卸载前序非必需模型，零常驻闲置占用）。
        {
            std::vector<std::string> model_warns;
            rt->coastal_ai.prepare_for_action(action_name, steady_now_s(), &model_warns);
            for (const auto& w : model_warns) {
                rt->log_diag("AI模型回退提示: " + w);
            }
        }
        // 若 prepare_for_action 卸载了上个动作遗留的 backpack_item（触发 reset()），同步刷新基线避免吃掉本动作增量。
        backpack_start = rt->coastal_ai.backpack_item_ai.stats();
        ActionAudioDemandScope audio_demand_scope(action_name, param_sv);
        const bool ok = fn(session.task_ctx, param_sv);
        // 严格顺序：先 drain() 等后台异步渔获 OCR 落账，再快照背包统计，再 release_idle() 与刷出指标。
        if (session.async_catch_settler) {
            session.async_catch_settler->drain();
        }
        // 在 release_idle 可能触发 BackpackItemRecognizer::reset() 之前快照本次动作背包累计计数。
        captured_backpack_end = rt->coastal_ai.backpack_item_ai.stats();
        (void)rt->coastal_ai.release_idle(steady_now_s());
        // 在 TASK_RESULT 发射前显式刷出 task_timing / model_inference_summary / action_diag_summary，保证 Kotlin 归档前已收齐全部指标。
        flush_all_metrics();
        if (inner_task_result_emitted.load(std::memory_order_relaxed)) {
            return ok ? 1 : 0;
        }
        if (ok) {
            emit_result(true, "SUCCEEDED", petit::ErrorCode::None, {}, "completed", {}, false, true);
            return 1;
        }
        const bool stopping = session.task_ctx.recheck_stopped();
        if (stopping) {
            std::string outcome = "CANCELLED";
            petit::ErrorCode ec = petit::ErrorCode::TaskCancelled;
            std::string err_override;
            std::string detail = "任务已停止";
            if (session.task_ctx.stop_attribution) {
                if (const auto attr = session.task_ctx.stop_attribution(); attr.has_value()) {
                    if (!attr->is_user_cancel) {
                        outcome = "FAILED";
                        if (attr->error_code.empty()) {
                            ec = petit::ErrorCode::TaskInternalError;
                        }
                    }
                    if (!attr->error_code.empty()) {
                        err_override = attr->error_code;
                    }
                    if (!attr->reason.empty()) {
                        detail = attr->reason;
                    }
                }
            }
            emit_result(false, std::move(outcome), ec, std::move(err_override),
                        "stopped", std::move(detail), true, true);
            return 0;
        }
        emit_result(false, "FAILED", petit::ErrorCode::TaskInternalError, {},
                    "completed", action_name + " 执行未成功", false, true);
        return 0;
    } catch (const std::exception& e) {
        flush_all_metrics();
        if (fresh_stop_now()) {
            if (!inner_task_result_emitted.load(std::memory_order_relaxed)) {
                emit_result(false, "CANCELLED", petit::ErrorCode::TaskCancelled, {},
                            "stopped", "任务已停止", true, false);
            }
            return 0;
        }
        const std::string msg = action_name + " 异常: " + e.what();
        rt->log_stderr(msg);
        if (!inner_task_result_emitted.load(std::memory_order_relaxed)) {
            emit_result(false, "FAILED", petit::ErrorCode::TaskInternalError, {}, "exception", msg, false, false);
        }
        return 0;
    } catch (...) {
        flush_all_metrics();
        if (fresh_stop_now()) {
            if (!inner_task_result_emitted.load(std::memory_order_relaxed)) {
                emit_result(false, "CANCELLED", petit::ErrorCode::TaskCancelled, {},
                            "stopped", "任务已停止", true, false);
            }
            return 0;
        }
        const std::string msg = action_name + " 未知异常";
        rt->log_stderr(msg);
        if (!inner_task_result_emitted.load(std::memory_order_relaxed)) {
            emit_result(false, "FAILED", petit::ErrorCode::TaskInternalError, {}, "exception", msg, false, false);
        }
        return 0;
    }
}

MaaBool run_start_game_action(MaaContext* context,
                              const char* custom_action_param,
                              void* trans_arg) {
    const auto* rt = static_cast<const AgentRuntime*>(trans_arg);
    if (!context || !rt || !rt->api) return 0;
    (void)petit::common::sync_runtime_log_level_from_env();
    const std::optional<petit::ActiveTaskContext> entry_active = petit::read_active_task_context(rt->result_dir);
    const std::string env_run_id = petit::common::trim_ascii(get_env_str("PETIT_RUN_ID"));
    const std::string ctx_execution_id =
        (entry_active.has_value() && !entry_active->execution_id.empty()) ? entry_active->execution_id : env_run_id;
    const std::string ctx_task_name =
        (entry_active.has_value() && !entry_active->task_name.empty())
            ? entry_active->task_name
            : std::string("PetitStartGame");
    const std::string ctx_task_instance_id = entry_active.has_value() ? entry_active->task_instance_id : std::string{};
    const int ctx_task_attempt = entry_active.has_value() ? entry_active->task_attempt : 0;
    const std::string ctx_trace_id =
        petit::common::sanitize_hex_id(get_env_str("PETIT_TRACE_ID"), petit::common::kMaxTraceIdLen);
    const std::string ctx_span_id =
        petit::common::sanitize_hex_id(get_env_str("PETIT_SPAN_ID"), petit::common::kMaxSpanIdLen);
    const petit::common::ScopedLogContext log_ctx_guard(
        ctx_execution_id, ctx_task_name, ctx_task_instance_id, ctx_task_attempt,
        /*round_index=*/-1, /*op_stage=*/{}, ctx_trace_id, ctx_span_id);
    auto op_tracer = std::make_unique<petit::common::OperationTracer>(
        ctx_task_name, "PetitStartGame", "lifecycle", petit::common::ProtocolEmitter{});
    const petit::common::ScopedOpTracerBinding op_tracer_binding(op_tracer.get());
    petit::ModelMetricsScope model_metrics_scope(ctx_task_name, "PetitStartGame");
    auto flush_all_metrics = [&]() {
        (void)op_tracer->flush_task_timing();
        model_metrics_scope.flush();
    };
    try {
        ActionSession session(context, *rt, true);
        if (!session.ctrl) {
            petit::StartGameResult fail{};
            fail.success = false;
            fail.world_ready = false;
            fail.last_stage = petit::StartGameStage::CaptureFailed;
            fail.last_observed_stage = petit::StartGameStage::CaptureFailed;
            fail.error_code = "CAPTURE_FAILED";
            fail.message = "PetitStartGame: 无法获取 MaaController";
            rt->emit_structured_task_result(fail, "PetitStartGame", &entry_active);
            rt->log_stderr(fail.message);
            return 0;
        }
        auto metric_log = session.task_ctx.log;
        op_tracer->set_emitter(petit::common::ProtocolEmitter(metric_log));
        model_metrics_scope.set_emitter([metric_log](const std::string& line) {
            if (!line.empty() && metric_log) metric_log(line);
        });
        session.task_ctx.tracer = op_tracer.get();
        const std::string_view param_sv = safe_sv(custom_action_param);
        (void)petit::coastal::emit_pi_config_ack_if_present(session.task_ctx, "PetitStartGame", param_sv);
        const auto cfg = petit::StartGameConfig::from_json(param_sv);
        const auto r = petit::run_start_game(session.task_ctx, cfg);
        if (r.world_ready) {
            petit::AccountUidReader::maybe_detect_for_execution(session.task_ctx, rt->result_dir);
        }
        flush_all_metrics();
        rt->emit_structured_task_result(r, "PetitStartGame", &entry_active);
        if (!cfg.probe_only) {
            const std::string line = "启动进游" + std::string(r.success ? "成功" : "未完成") +
                                     "（耗时 " + std::to_string(static_cast<int>(r.elapsed_s)) + "s，点击开始 " +
                                     std::to_string(r.start_clicks) + " / 进入 " + std::to_string(r.enter_clicks) +
                                     " / 关弹窗 " + std::to_string(r.popups_dismissed) + "）：" + r.message;
            const bool is_user_stop = (r.error_code == "TASK_CANCELLED");
            rt->log_user(r.success ? "OK" : (is_user_stop ? "WARN" : "ERR"), line);
        } else if (!r.success && !session.task_ctx.recheck_stopped()) {
            const std::string line = "主世界就绪检查未通过（耗时 " +
                                     std::to_string(static_cast<int>(r.elapsed_s)) + "s）：" + r.message +
                                     "；请先切回游戏主世界，或在任务队列中勾选「启动游戏」";
            rt->log_user("WARN", line);
        }
        return r.success ? 1 : 0;
    } catch (const std::exception& e) {
        petit::StartGameResult fail{};
        fail.success = false;
        fail.world_ready = false;
        fail.last_stage = petit::StartGameStage::CaptureFailed;
        fail.last_observed_stage = petit::StartGameStage::CaptureFailed;
        fail.error_code = "AGENT_EXCEPTION";
        fail.message = std::string("PetitStartGame 异常: ") + e.what();
        flush_all_metrics();
        rt->emit_structured_task_result(fail, "PetitStartGame", &entry_active);
        rt->log_stderr(fail.message);
        return 0;
    } catch (...) {
        petit::StartGameResult fail{};
        fail.success = false;
        fail.world_ready = false;
        fail.last_stage = petit::StartGameStage::CaptureFailed;
        fail.last_observed_stage = petit::StartGameStage::CaptureFailed;
        fail.error_code = "AGENT_EXCEPTION";
        fail.message = "PetitStartGame 未知异常";
        flush_all_metrics();
        rt->emit_structured_task_result(fail, "PetitStartGame", &entry_active);
        rt->log_stderr(fail.message);
        return 0;
    }
}

void* register_inproc_with_api(MaaResource* maa_resource,
                               const MaaApiTable& api,
                               const char* working_dir,
                               const char* env_json,
                               PetitAgentLogCallback log_cb,
                               void* user_data) {
    if (!maa_resource) return nullptr;
    std::string missing;
    if (!api.has_inproc_api(&missing)) {
        AgentLogSink sink{log_cb, user_data};
        sink.emit_line("[petit-agent] 进程内注册失败: 缺少 MaaFramework 符号 " + missing, true);
        return nullptr;
    }
    auto session = std::make_unique<InProcSession>();
    session->resource = maa_resource;
    session->api = api;
    session->runtime.api = &session->api;
    session->runtime.log_sink = AgentLogSink{log_cb, user_data};
    session->runtime.init_from_config(
        (working_dir != nullptr && working_dir[0] != '\0')
            ? std::filesystem::path(working_dir)
            : std::filesystem::path{},
        safe_sv(env_json));
    // 抢在 MaaResource 载入 OCR 模型前锁定执行后端（V-01），防止默认 Auto(0) 落入 NNAPI。
    apply_maa_inference_ep_once_for_resource(session->runtime, maa_resource);

    auto rollback_registered = [&]() {
        for (const char* rname : session->registered_recos) {
            (void)session->api.ResourceUnregisterCustomRecognition(maa_resource, rname);
        }
        for (const char* name : session->registered_names) {
            (void)session->api.ResourceUnregisterCustomAction(maa_resource, name);
        }
        petit::global_knock_audio_gate().disarm();
        petit::services::shared_session_network_quota().reset();
        petit::common::clear_managed_runtime_env();
        petit::perception::onnx::ModelDiagnostics::instance().clear_emitter();
        petit::common::Logger::instance().clear_sink();
    };

    std::size_t count = 0;
    const ActionReg* actions = get_registered_actions(count);
    session->registered_names.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        if (!session->api.ResourceRegisterCustomAction(
                maa_resource, actions[i].name, actions[i].cb, &session->runtime)) {
            session->runtime.log_stderr(std::string("进程内注册自定义 Action 失败: ") + actions[i].name);
            rollback_registered();
            return nullptr;
        }
        session->registered_names.push_back(actions[i].name);
    }

    std::size_t reco_count = 0;
    const RecognitionReg* recos = get_registered_recognitions(reco_count);
    session->registered_recos.reserve(reco_count);
    for (std::size_t i = 0; i < reco_count; ++i) {
        if (!session->api.ResourceRegisterCustomRecognition(
                maa_resource, recos[i].name, recos[i].cb, &session->runtime)) {
            session->runtime.log_stderr(std::string("进程内注册自定义 Recognition 失败: ") + recos[i].name);
            rollback_registered();
            return nullptr;
        }
        session->registered_recos.push_back(recos[i].name);
    }

    session->runtime.log_diag("已进程内直连注册 " + std::to_string(count) +
                              " 个自定义 Action 与 " + std::to_string(reco_count) +
                              " 个自定义 Recognition（零 TCP 回环 / 零 ZeroMQ 帧拷贝）");
    return session.release();
}

void set_audio_demand_refs_for_test(int refs) {
    std::lock_guard<std::mutex> lk(g_audio_demand_mu);
    g_audio_demand_refs = refs;
}

int get_audio_demand_refs_for_test() {
    std::lock_guard<std::mutex> lk(g_audio_demand_mu);
    return g_audio_demand_refs;
}

} // namespace petit::agent_rt

extern "C" {

PETIT_INPROC_API void* petit_agent_inproc_register(void* maa_resource,
                                                   const char* working_dir,
                                                   const char* env_json,
                                                   PetitAgentLogCallback log_cb,
                                                   void* user_data) {
    if (!maa_resource) return nullptr;
    petit::MaaApiTable api{};
    std::string err;
    if (!petit::load_inproc_maa_api(api, err)) {
        petit::agent_rt::AgentLogSink sink{log_cb, user_data};
        sink.emit_line("[petit-agent] 进程内注册失败: " + err, true);
        return nullptr;
    }
    return petit::agent_rt::register_inproc_with_api(
        static_cast<MaaResource*>(maa_resource), api, working_dir, env_json, log_cb, user_data);
}

PETIT_INPROC_API void petit_agent_inproc_unregister(void* handle) {
    if (!handle) return;
    std::unique_ptr<petit::agent_rt::InProcSession> session(
        static_cast<petit::agent_rt::InProcSession*>(handle));
    session->runtime.stop_requested.store(true, std::memory_order_relaxed);
    if (session->resource && session->api.ResourceUnregisterCustomRecognition) {
        for (const char* rname : session->registered_recos) {
            (void)session->api.ResourceUnregisterCustomRecognition(session->resource, rname);
        }
    }
    if (session->resource && session->api.ResourceUnregisterCustomAction) {
        for (const char* name : session->registered_names) {
            (void)session->api.ResourceUnregisterCustomAction(session->resource, name);
        }
    }
    session->runtime.log_diag("已注销 " + std::to_string(session->registered_names.size()) +
                              " 个进程内自定义 Action 与 " + std::to_string(session->registered_recos.size()) +
                              " 个自定义 Recognition");
    {
        // 防止异常路径中断导致音频需求引用计数跨轮残留，下轮一注册回调即误拉 AudioRecord。
        std::lock_guard<std::mutex> lk(petit::agent_rt::g_audio_demand_mu);
        petit::agent_rt::g_audio_demand_refs = 0;
    }
    petit::global_knock_audio_gate().disarm();
    petit::services::shared_session_network_quota().reset();
    petit::common::clear_managed_runtime_env();
    petit::perception::onnx::ModelDiagnostics::instance().clear_emitter();
    petit::common::Logger::instance().clear_sink();
    // 显式先析构 session（卸载全部 ORT Session 与工作线程），再回收当前调用线程的 TLS 推理暂存堆容量。
    session.reset();
    petit::perception::onnx::tls_onnx_scratch().release_memory();
}

PETIT_INPROC_API void petit_agent_inproc_request_stop(void* handle) {
    if (!handle) return;
    auto* session = static_cast<petit::agent_rt::InProcSession*>(handle);
    session->runtime.stop_requested.store(true, std::memory_order_relaxed);
}

PETIT_INPROC_API void petit_agent_inproc_reset_stop(void* handle) {
    if (!handle) return;
    auto* session = static_cast<petit::agent_rt::InProcSession*>(handle);
    session->runtime.stop_requested.store(false, std::memory_order_relaxed);
    // 复用同一进程内句柄开启新一轮运行时，重置会话级断网重连熔断配额，防止跨运行串账。
    petit::services::shared_session_network_quota().reset();
}

PETIT_INPROC_API void petit_agent_inproc_update_run_env(void* handle, const char* env_json) {
    if (!handle) return;
    try {
        const std::string_view raw = petit::agent_rt::safe_sv(env_json);
        std::map<std::string, std::optional<std::string>> patch{
            {"PETIT_RUN_ID", std::nullopt},
            {"PETIT_TRACE_ID", std::nullopt},
            {"PETIT_SPAN_ID", std::nullopt},
        };
        if (!raw.empty()) {
            const auto parsed = petit::parse_json(raw);
            if (parsed.ok() && parsed.value.is_object()) {
                for (auto& [key, slot] : patch) {
                    if (const auto* val = parsed.value.find(key); val && val->is_string()) {
                        slot = val->as_string();
                    }
                }
            }
        }
        petit::common::patch_managed_runtime_env(patch);
    } catch (...) {
    }
}

PETIT_INPROC_API int32_t petit_agent_inproc_action_count(void) {
    std::size_t count = 0;
    (void)petit::agent_rt::get_registered_actions(count);
    return static_cast<int32_t>(count);
}

PETIT_INPROC_API void petit_agent_inproc_set_audio_active(int32_t active) {
    try {
        const double now_s = petit::agent_rt::steady_now_s();
        petit::global_knock_audio_gate().set_stream_active(active != 0, now_s);
        petit::global_rhythm_audio_hub().set_stream_active(active != 0, now_s);
    } catch (...) {
    }
}

PETIT_INPROC_API void petit_agent_inproc_feed_audio_pcm16(const int16_t* samples,
                                                          int32_t sample_count,
                                                          int32_t sample_rate_hz) {
    if (!samples || sample_count <= 0 || sample_rate_hz < 8000 || sample_rate_hz > 192000) return;
    try {
        const double now_s = petit::agent_rt::steady_now_s();
        petit::global_knock_audio_gate().feed_pcm16(
            samples, static_cast<std::size_t>(sample_count), sample_rate_hz, now_s);
        petit::global_rhythm_audio_hub().feed_pcm16(
            samples, static_cast<std::size_t>(sample_count), sample_rate_hz, now_s);
    } catch (...) {
    }
}

PETIT_INPROC_API void petit_agent_inproc_set_audio_demand_callback(
    PetitAgentAudioDemandCallback cb,
    void* user_data) {
    try {
        bool already_demanded = false;
        {
            std::lock_guard<std::mutex> lk(petit::agent_rt::g_audio_demand_mu);
            petit::agent_rt::g_audio_demand_cb = cb;
            petit::agent_rt::g_audio_demand_user_data = user_data;
            already_demanded = (cb != nullptr && petit::agent_rt::g_audio_demand_refs > 0);
        }
        if (already_demanded) {
            cb(1, user_data);
        }
    } catch (...) {
    }
}

PETIT_INPROC_API void petit_agent_inproc_disarm_knock_audio(void) {
    try {
        petit::global_knock_audio_gate().disarm();
    } catch (...) {
    }
}

PETIT_INPROC_API int32_t petit_agent_inproc_is_knock_audio_armed(void) {
    try {
        return petit::global_knock_audio_gate().is_armed() ? 1 : 0;
    } catch (...) {
        return 0;
    }
}

PETIT_INPROC_API char* petit_agent_inproc_run_onnx_benchmark(const char* models_dir,
                                                             int32_t threads,
                                                             int32_t warmup,
                                                             int32_t runs) {
    auto alloc_cstr = [](const std::string& text) -> char* {
        char* out = static_cast<char*>(std::malloc(text.size() + 1u));
        if (out == nullptr) return nullptr;
        if (!text.empty()) {
            std::memcpy(out, text.data(), text.size());
        }
        out[text.size()] = '\0';
        return out;
    };
    try {
        const std::string dir_str = (models_dir != nullptr) ? std::string(models_dir) : std::string();
        const auto report = petit::run_onnx_models_benchmark_dir(
            std::filesystem::path(dir_str),
            static_cast<int>(threads),
            static_cast<int>(warmup),
            static_cast<int>(runs));
        return alloc_cstr(report.to_json());
    } catch (...) {
        petit::ModelBenchmarkReport err{};
        err.ok = false;
        err.error_code = "BENCHMARK_EXCEPTION";
        err.error = "unexpected native exception during ONNX benchmark";
        err.warmup = std::clamp(static_cast<int>(warmup), 0, 100);
        err.iterations = std::clamp(static_cast<int>(runs), 1, 200);
        return alloc_cstr(err.to_json());
    }
}

PETIT_INPROC_API void petit_agent_inproc_free_string(char* str) {
    std::free(str);
}

PETIT_INPROC_API int petit_agent_cli_main(int argc, char** argv) {
    if (argc >= 2 && argv[1] != nullptr && std::string_view(argv[1]) == "--probe") {
        return petit::run_probe_cli(argc, argv);
    }
    if (argc < 2 || argv[argc - 1] == nullptr || argv[argc - 1][0] == '\0') {
        std::fprintf(stderr, "usage: %s [args...] <socket_identifier>\n",
                     argc > 0 ? argv[0] : "libpetit_agent.so");
        return 2;
    }
    const char* identifier = argv[argc - 1];

    std::signal(SIGINT, petit::agent_rt::handle_termination_signal);
    std::signal(SIGTERM, petit::agent_rt::handle_termination_signal);

    petit::MaaApiTable api{};
    std::string err;
    if (!petit::load_agent_server_maa_api(api, err)) {
        std::fprintf(stderr, "[petit-agent] %s\n", err.c_str());
        std::fflush(stderr);
        return 1;
    }

    petit::agent_rt::AgentRuntime runtime;
    runtime.api = &api;
    runtime.init_from_env();

    std::size_t count = 0;
    const auto* actions = petit::agent_rt::get_registered_actions(count);
    for (std::size_t i = 0; i < count; ++i) {
        if (!api.AgentServerRegisterCustomAction(actions[i].name, actions[i].cb, &runtime)) {
            runtime.log_stderr(std::string("注册自定义 Action 失败: ") + actions[i].name);
            return 1;
        }
    }

    std::size_t reco_count = 0;
    const auto* recos = petit::agent_rt::get_registered_recognitions(reco_count);
    for (std::size_t i = 0; i < reco_count; ++i) {
        if (!api.AgentServerRegisterCustomRecognition(recos[i].name, recos[i].cb, &runtime)) {
            runtime.log_stderr(std::string("注册自定义 Recognition 失败: ") + recos[i].name);
            return 1;
        }
    }

    runtime.log_diag("已注册 " + std::to_string(count) +
                     " 个自定义 Action 与 " + std::to_string(reco_count) +
                     " 个自定义 Recognition，连接 MaaAgentClient identifier=" + identifier);
    if (!api.AgentServerStartUp(identifier)) {
        runtime.log_stderr("MaaAgentServerStartUp 失败");
        return 1;
    }

    std::atomic<bool> join_done{false};
    std::thread stop_watchdog([&join_done, &api]() {
        while (!join_done.load(std::memory_order_relaxed)) {
            if (petit::agent_rt::is_global_signal_stop()) {
                api.AgentServerShutDown();
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    });

    api.AgentServerJoin();
    join_done.store(true, std::memory_order_relaxed);
    if (stop_watchdog.joinable()) stop_watchdog.join();
    api.AgentServerShutDown();
    runtime.log_diag("Agent 正常退出");
    return 0;
}

} // extern "C"
