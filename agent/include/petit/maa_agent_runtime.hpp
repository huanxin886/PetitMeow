#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

#include "petit/coastal_ai.hpp"
#include "petit/common/runtime/telemetry.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/inproc_agent_api.h"
#include "petit/maa_api_dispatch.hpp"
#include "petit/ort_session.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/tasks.hpp"
#include "petit/tasks_v2.hpp"
#include "petit/touch_guard.hpp"

namespace petit::agent_rt {

struct ActionReg {
    const char* name;
    MaaCustomActionCallback cb;
};

struct RecognitionReg {
    const char* name;
    MaaCustomRecognitionCallback cb;
};

struct AgentLogSink {
    PetitAgentLogCallback callback = nullptr;
    void* user_data = nullptr;

    void emit_line(std::string_view line, bool from_stderr) const;
};

struct AgentRuntime {
    const MaaApiTable* api = nullptr;
    AgentLogSink log_sink{};
    std::atomic<bool> stop_requested{false};

    ResourceResolver resolver;
    BackendCapability capability;
    Insets safe_insets{};
    int safe_insets_ref_short_side = 0;
    std::string display_mode;
    InferenceEp inference_ep = InferenceEp::Auto;
    mutable std::mutex ep_apply_mutex;
    mutable bool ep_applied = false;
    mutable std::int32_t last_applied_ep_val = 0;
    CoastalAiBundle coastal_ai;
    std::filesystem::path result_dir;

    bool is_stop_requested() const;
    void init_from_env();
    void init_from_config(const std::filesystem::path& working_dir, std::string_view env_json);

    void log_stderr(std::string_view msg) const;
    void log_diag(std::string_view msg) const;
    void log_user(const char* level, std::string_view msg) const;
    void log_from_ctx(std::string_view msg) const;
    void emit_structured_task_result(
        const StartGameResult& r,
        std::string_view action_name,
        const std::optional<ActiveTaskContext>* active_snapshot = nullptr) const;
    void emit_generic_task_result(
        const petit::common::TaskResultPayload& payload,
        const std::optional<ActiveTaskContext>* active_snapshot = nullptr) const;
};

bool is_global_signal_stop();
void set_global_signal_stop(bool value);

std::string_view safe_sv(const char* s);

/**
 * Pure parser for Linux `/proc/self/statm`: extracts the 2nd field (resident pages)
 * and converts it to KiB using `page_size_bytes`. Returns `std::nullopt` on malformed
 * text, zero page size, or integer overflow.
 */
[[nodiscard]] std::optional<std::uint64_t> parse_proc_statm_rss_kib(
    std::string_view statm_text,
    std::uint64_t page_size_bytes) noexcept;

/**
 * Samples current process VmRSS in KiB from `/proc/self/statm` on Linux/Android.
 * Returns `std::nullopt` on non-Linux platforms or read failures.
 */
[[nodiscard]] std::optional<std::uint64_t> read_process_rss_kib() noexcept;

/**
 * Executes a custom action callback inside a fully configured ActionSession with
 * viewport settlement, touch guard, OCR provider, and S1 config-ack guard.
 */
MaaBool run_guarded_action(MaaContext* context,
                           const char* custom_action_param,
                           void* trans_arg,
                           const char* name,
                           bool load_v2_vision,
                           const std::function<bool(TaskContext&, std::string_view)>& fn,
                           bool emit_generic_ack = true,
                           bool is_leaf_action = false);

/**
 * Special entrypoint for PetitStartGame (emits structured StartGameResult even on error).
 */
MaaBool run_start_game_action(MaaContext* context,
                              const char* custom_action_param,
                              void* trans_arg);

const ActionReg* get_registered_actions(std::size_t& out_count);
const RecognitionReg* get_registered_recognitions(std::size_t& out_count);

/**
 * Internal helper exposed for host unit tests so registration/unregistration/stop can be
 * verified with a mock MaaApiTable without requiring libMaaFramework.so on Windows.
 */
void* register_inproc_with_api(MaaResource* maa_resource,
                               const MaaApiTable& api,
                               const char* working_dir,
                               const char* env_json,
                               PetitAgentLogCallback log_cb,
                               void* user_data);

/** Host test helpers for verifying audio demand reference count cleanup across session teardown. */
void set_audio_demand_refs_for_test(int refs);
int get_audio_demand_refs_for_test();

} // namespace petit::agent_rt
