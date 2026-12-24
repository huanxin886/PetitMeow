#include "petit/perception/onnx/ep_policy.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <system_error>
#include <thread>

#if !defined(_WIN32)
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

#include "petit/common/io/atomic_file.hpp"
#include "petit/common/math/stats.hpp"
#include "petit/common/text/ascii_str.hpp"
#include "petit/json_lite.hpp"

namespace petit {

InferenceEp parse_inference_ep(std::string_view text) noexcept {
    const std::string_view trimmed = common::trim_ascii_view(text);
    if (trimmed.empty()) {
        return InferenceEp::Auto;
    }
    const std::string low = common::to_lower_ascii(trimmed);
    if (low == "cpu") return InferenceEp::Cpu;
    if (low == "ncnn") return InferenceEp::Ncnn;
    if (low == "nnapi") return InferenceEp::Nnapi;
    if (low == "xnnpack") return InferenceEp::Xnnpack;
    return InferenceEp::Auto;
}

const char* inference_ep_to_string(InferenceEp ep) noexcept {
    switch (ep) {
    case InferenceEp::Cpu: return "cpu";
    case InferenceEp::Ncnn: return "ncnn";
    case InferenceEp::Nnapi: return "nnapi";
    case InferenceEp::Xnnpack: return "xnnpack";
    case InferenceEp::Auto:
    default: return "auto";
    }
}

std::int32_t inference_ep_to_maa_value(InferenceEp ep) noexcept {
    // 严格对应 MaaDef.h MaaInferenceExecutionProviderEnum（Auto=0, CPU=1, NCNN=6）。
    // ORT 专属档位 nnapi/xnnpack 对 MaaFramework 侧映射为 Auto(0)，避免干扰 OCR。
    switch (ep) {
    case InferenceEp::Cpu: return 1;
    case InferenceEp::Ncnn: return 6;
    case InferenceEp::Nnapi:
    case InferenceEp::Xnnpack:
    case InferenceEp::Auto:
    default: return 0;
    }
}

InferenceEp read_inference_ep_from_env() noexcept {
    const char* raw = std::getenv("PETIT_INFERENCE_EP");
    if (raw == nullptr || raw[0] == '\0') {
        return InferenceEp::Auto;
    }
    return parse_inference_ep(raw);
}

const char* active_ep_to_string(ActiveExecutionProvider ep) noexcept {
    switch (ep) {
    case ActiveExecutionProvider::Nnapi: return "nnapi";
    case ActiveExecutionProvider::Xnnpack: return "xnnpack";
    case ActiveExecutionProvider::Cpu:
    default: return "cpu";
    }
}

const char* active_ep_to_upper_string(ActiveExecutionProvider ep) noexcept {
    switch (ep) {
    case ActiveExecutionProvider::Nnapi: return "NNAPI";
    case ActiveExecutionProvider::Xnnpack: return "XNNPACK";
    case ActiveExecutionProvider::Cpu:
    default: return "CPU";
    }
}

ActiveExecutionProvider parse_active_ep(std::string_view text, ActiveExecutionProvider fallback) noexcept {
    const std::string_view trimmed = common::trim_ascii_view(text);
    if (trimmed.empty()) {
        return fallback;
    }
    const std::string low = common::to_lower_ascii(trimmed);
    if (low == "cpu") return ActiveExecutionProvider::Cpu;
    if (low == "xnnpack") return ActiveExecutionProvider::Xnnpack;
    if (low == "nnapi") return ActiveExecutionProvider::Nnapi;
    return fallback;
}

namespace perception::onnx {
namespace {

double steady_now_seconds() noexcept {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

double compute_median(std::vector<double> values) {
    return common::median_small(values);
}

bool is_pending_or_crashed_verdict(const NnapiProbeVerdict& v) noexcept {
    return v.pending_probe || v.reason == "pending_probe" || v.reason == "probe_crashed";
}

// 仅用于磁盘加载或跨进程重启恢复：将未完成的探针哨兵与首帧哨兵统一归一为永久降级，防止重启死循环。
void normalize_persisted_crash_sentinels(NnapiProbeVerdict& v) {
    if (is_pending_or_crashed_verdict(v)) {
        v.enable_nnapi = false;
        v.pending_probe = false;
        v.first_run_pending = false;
        v.first_run_verified = false;
        v.reason = "probe_crashed";
        return;
    }
    if (v.first_run_pending || v.reason == "runtime_crashed") {
        v.enable_nnapi = false;
        v.pending_probe = false;
        v.first_run_pending = false;
        v.first_run_verified = false;
        v.reason = "runtime_crashed";
        return;
    }
    if (v.reason == "probe_timeout" || v.reason == "probe_spawn_failed") {
        v.enable_nnapi = false;
        v.pending_probe = false;
        v.first_run_pending = false;
        v.first_run_verified = false;
    }
}

// 进程内 lookup() 归一：仅折叠探针哨兵或已落盘的崩溃原因，严禁把本进程正在执行的 first_run_pending 误判为崩溃。
void normalize_inmemory_verdict(NnapiProbeVerdict& v) {
    if (is_pending_or_crashed_verdict(v)) {
        v.enable_nnapi = false;
        v.pending_probe = false;
        v.first_run_pending = false;
        v.first_run_verified = false;
        v.reason = "probe_crashed";
        return;
    }
    if (v.reason == "runtime_crashed" || v.reason == "probe_timeout" || v.reason == "probe_spawn_failed") {
        v.enable_nnapi = false;
        v.pending_probe = false;
        v.first_run_pending = false;
        v.first_run_verified = false;
    }
}

std::mutex& process_isolated_probe_hook_mutex() {
    static std::mutex mu;
    return mu;
}

IsolatedNnapiProbeHook& process_isolated_probe_hook_storage() {
    static IsolatedNnapiProbeHook hook;
    return hook;
}

#if !defined(_WIN32)
bool path_list_contains_dir(std::string_view list, std::string_view dir) noexcept {
    if (list.empty() || dir.empty()) {
        return false;
    }
    std::size_t start = 0u;
    while (start <= list.size()) {
        const std::size_t sep = list.find(':', start);
        const std::string_view item =
            (sep == std::string_view::npos) ? list.substr(start) : list.substr(start, sep - start);
        if (item == dir) {
            return true;
        }
        if (sep == std::string_view::npos) {
            break;
        }
        start = sep + 1u;
    }
    return false;
}
#endif

double resolve_baseline_ms(const NnapiProbeVerdict& v) noexcept {
    return (v.baseline_p50_ms > 0.0) ? v.baseline_p50_ms : v.xnnpack_p50_ms;
}

double compute_mask_agreement(const std::vector<float>& ref,
                              const std::vector<float>& cand,
                              const std::vector<int64_t>& shape,
                              int hint_num_classes) noexcept {
    if (ref.size() != cand.size() || ref.empty()) {
        return 0.0;
    }
    int num_classes = hint_num_classes;
    std::size_t spatial = 0;
    if (shape.size() == 4u && shape[0] == 1 && shape[1] >= 2 && shape[2] > 0 && shape[3] > 0) {
        num_classes = static_cast<int>(shape[1]);
        spatial = static_cast<std::size_t>(shape[2]) * static_cast<std::size_t>(shape[3]);
    } else if (shape.size() == 3u && shape[0] >= 2 && shape[1] > 0 && shape[2] > 0) {
        num_classes = static_cast<int>(shape[0]);
        spatial = static_cast<std::size_t>(shape[1]) * static_cast<std::size_t>(shape[2]);
    } else if (shape.size() == 2u && shape[0] == 1 && shape[1] >= 2) {
        num_classes = static_cast<int>(shape[1]);
        spatial = 1u;
    } else if (num_classes >= 2 && (ref.size() % static_cast<std::size_t>(num_classes)) == 0u) {
        spatial = ref.size() / static_cast<std::size_t>(num_classes);
    }

    if (num_classes < 2 || spatial == 0u ||
        static_cast<std::size_t>(num_classes) * spatial > ref.size()) {
        return 1.0;
    }

    std::size_t agreed = 0;
    for (std::size_t i = 0; i < spatial; ++i) {
        int best_r = 0;
        int best_c = 0;
        float vr = ref[i];
        float vc = cand[i];
        for (int cls = 1; cls < num_classes; ++cls) {
            const std::size_t idx = static_cast<std::size_t>(cls) * spatial + i;
            if (ref[idx] > vr) {
                vr = ref[idx];
                best_r = cls;
            }
            if (cand[idx] > vc) {
                vc = cand[idx];
                best_c = cls;
            }
        }
        if (best_r == best_c) {
            ++agreed;
        }
    }
    return static_cast<double>(agreed) / static_cast<double>(spatial);
}

double round3(double v) noexcept {
    return std::isfinite(v) ? (std::round(v * 1000.0) / 1000.0) : 0.0;
}

} // namespace

std::string sanitize_and_truncate_ep_error(std::string_view raw, std::size_t max_bytes) {
    if (raw.empty()) {
        return {};
    }
    const std::string single = common::sanitize_single_line(raw);
    const std::string redacted = common::sanitize_sensitive_text(single);
    const std::string_view trimmed = common::trim_ascii_view(redacted);
    if (trimmed.empty()) {
        return {};
    }
    const std::size_t limit = std::max<std::size_t>(16u, max_bytes);
    if (trimmed.size() <= limit) {
        return std::string(trimmed);
    }
    // 避开在 UTF-8 多字节字符中间截断：回退尾部所有 continuation bytes (10xxxxxx)。
    std::size_t cut = limit;
    while (cut > 0u && (static_cast<unsigned char>(trimmed[cut]) & 0xC0u) == 0x80u) {
        --cut;
    }
    std::string out(trimmed.substr(0u, cut));
    out.append("...");
    return out;
}

void set_process_isolated_nnapi_probe_hook(IsolatedNnapiProbeHook hook) {
    std::lock_guard<std::mutex> lock(process_isolated_probe_hook_mutex());
    process_isolated_probe_hook_storage() = std::move(hook);
}

void clear_process_isolated_nnapi_probe_hook() {
    std::lock_guard<std::mutex> lock(process_isolated_probe_hook_mutex());
    process_isolated_probe_hook_storage() = nullptr;
}

IsolatedNnapiProbeHook get_process_isolated_nnapi_probe_hook() {
    std::lock_guard<std::mutex> lock(process_isolated_probe_hook_mutex());
    return process_isolated_probe_hook_storage();
}

ScopedProcessIsolatedNnapiProbeHook::ScopedProcessIsolatedNnapiProbeHook(IsolatedNnapiProbeHook hook) {
    std::lock_guard<std::mutex> lock(process_isolated_probe_hook_mutex());
    prev_ = std::move(process_isolated_probe_hook_storage());
    process_isolated_probe_hook_storage() = std::move(hook);
}

ScopedProcessIsolatedNnapiProbeHook::~ScopedProcessIsolatedNnapiProbeHook() {
    std::lock_guard<std::mutex> lock(process_isolated_probe_hook_mutex());
    process_isolated_probe_hook_storage() = std::move(prev_);
}

IsolatedProbeOutcome run_isolated_nnapi_probe_subprocess(const IsolatedNnapiProbeRequest& req) {
#if defined(_WIN32)
    (void)req;
    return IsolatedProbeOutcome{};
#else
    if (req.cache_path.empty()) {
        return IsolatedProbeOutcome{};
    }

    const char* native_dir_env = std::getenv("PETIT_NATIVE_LIB_DIR");
    if (native_dir_env == nullptr || native_dir_env[0] == '\0') {
        return IsolatedProbeOutcome{};
    }

    const std::filesystem::path native_dir(native_dir_env);
    const std::filesystem::path agent_bin = native_dir / "libpetit_agent.so";
    std::error_code ec;
    if (!std::filesystem::is_regular_file(agent_bin, ec) || ec ||
        ::access(agent_bin.c_str(), X_OK) != 0) {
        return IsolatedProbeOutcome{};
    }

    const std::filesystem::path agent_exec = native_dir / "libagentexec.so";
    const bool use_agent_exec =
        std::filesystem::is_regular_file(agent_exec, ec) && !ec &&
        ::access(agent_exec.c_str(), X_OK) == 0;

    std::vector<std::string> arg_storage;
    arg_storage.reserve(16u);
    std::string exec_path;
    if (use_agent_exec) {
        exec_path = agent_exec.string();
        arg_storage.push_back(exec_path);
        arg_storage.push_back(std::to_string(static_cast<long>(::getpid())));
        arg_storage.push_back(agent_bin.string());
    } else {
        exec_path = agent_bin.string();
        arg_storage.push_back(exec_path);
    }
    arg_storage.emplace_back("--probe-nnapi");
    arg_storage.emplace_back("--model-id");
    arg_storage.push_back(req.model_id);
    arg_storage.emplace_back("--model-path");
    arg_storage.push_back(req.model_path.string());
    arg_storage.emplace_back("--threads");
    arg_storage.push_back(std::to_string(std::max(1, req.threads)));
    arg_storage.emplace_back("--cache-path");
    arg_storage.push_back(req.cache_path.string());
    if (!req.fingerprint.empty()) {
        arg_storage.emplace_back("--fingerprint");
        arg_storage.push_back(req.fingerprint);
    }

    std::vector<char*> argv_ptrs;
    argv_ptrs.reserve(arg_storage.size() + 1u);
    for (std::string& s : arg_storage) {
        argv_ptrs.push_back(s.data());
    }
    argv_ptrs.push_back(nullptr);

    // 继承当前进程环境并确保 LD_LIBRARY_PATH 包含 PETIT_NATIVE_LIB_DIR，不改动父进程自身 environ。
    const std::string native_dir_str = native_dir.string();
    std::vector<std::string> env_storage;
    bool has_ld_path = false;
    if (environ != nullptr) {
        for (char** p = environ; *p != nullptr; ++p) {
            std::string_view entry(*p);
            constexpr std::string_view kLdPrefix = "LD_LIBRARY_PATH=";
            if (entry.rfind(kLdPrefix, 0u) == 0u) {
                has_ld_path = true;
                const std::string_view cur_val = entry.substr(kLdPrefix.size());
                if (cur_val.empty()) {
                    env_storage.push_back(std::string(kLdPrefix) + native_dir_str);
                } else if (path_list_contains_dir(cur_val, native_dir_str)) {
                    env_storage.emplace_back(entry);
                } else {
                    env_storage.push_back(std::string(kLdPrefix) + native_dir_str + ":" + std::string(cur_val));
                }
            } else {
                env_storage.emplace_back(entry);
            }
        }
    }
    if (!has_ld_path) {
        env_storage.push_back("LD_LIBRARY_PATH=" + native_dir_str);
    }

    std::vector<char*> envp_ptrs;
    envp_ptrs.reserve(env_storage.size() + 1u);
    for (std::string& s : env_storage) {
        envp_ptrs.push_back(s.data());
    }
    envp_ptrs.push_back(nullptr);

    // 重定向子进程 stdin/stdout 至 /dev/null，严禁子进程 ORT 输出污染父进程 stdout 协议流。
    posix_spawn_file_actions_t file_actions;
    const bool actions_ready = (::posix_spawn_file_actions_init(&file_actions) == 0);
    struct FileActionsGuard {
        posix_spawn_file_actions_t* ptr = nullptr;
        ~FileActionsGuard() noexcept {
            if (ptr != nullptr) {
                (void)::posix_spawn_file_actions_destroy(ptr);
            }
        }
    } actions_guard{actions_ready ? &file_actions : nullptr};
    if (actions_ready) {
        (void)::posix_spawn_file_actions_addopen(&file_actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
        (void)::posix_spawn_file_actions_addopen(&file_actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
    }

    pid_t child_pid = -1;
    const int spawn_rc = ::posix_spawn(
        &child_pid,
        exec_path.c_str(),
        actions_ready ? &file_actions : nullptr,
        nullptr,
        argv_ptrs.data(),
        envp_ptrs.data());
    if (spawn_rc != 0 || child_pid <= 0) {
        IsolatedProbeOutcome out{};
        out.status = IsolatedProbeStatus::SpawnFailed;
        out.exit_code = spawn_rc;
        out.detail = "posix_spawn failed: " + std::string(std::strerror(spawn_rc));
        return out;
    }

    const int timeout_ms = std::clamp(req.timeout_ms, 500, 60000);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    int wait_status = 0;
    for (;;) {
        const pid_t wr = ::waitpid(child_pid, &wait_status, WNOHANG);
        if (wr == child_pid) {
            if (WIFEXITED(wait_status)) {
                const int code = WEXITSTATUS(wait_status);
                if (code == 0) {
                    return IsolatedProbeOutcome{IsolatedProbeStatus::ExitedOk, 0, 0, {}};
                }
                if (code == 127) {
                    return IsolatedProbeOutcome{
                        IsolatedProbeStatus::SpawnFailed, code, 0, "execv failed (exit=127)"};
                }
                return IsolatedProbeOutcome{
                    IsolatedProbeStatus::Crashed, code, 0, "probe subprocess exited with code " + std::to_string(code)};
            }
            if (WIFSIGNALED(wait_status)) {
                const int sig = WTERMSIG(wait_status);
                return IsolatedProbeOutcome{
                    IsolatedProbeStatus::Crashed, 0, sig, "probe subprocess killed by signal " + std::to_string(sig)};
            }
            // WIFSTOPPED 等非终态继续等待直至退出或超时。
        } else if (wr < 0) {
            if (errno == EINTR) {
                continue;
            }
            return IsolatedProbeOutcome{
                IsolatedProbeStatus::Crashed, -1, 0, "waitpid failed: " + std::string(std::strerror(errno))};
        }

        if (std::chrono::steady_clock::now() >= deadline) {
            (void)::kill(child_pid, SIGKILL);
            for (;;) {
                const pid_t reap = ::waitpid(child_pid, &wait_status, 0);
                if (reap == child_pid || (reap < 0 && errno != EINTR)) {
                    break;
                }
            }
            return IsolatedProbeOutcome{
                IsolatedProbeStatus::TimedOut,
                0,
                SIGKILL,
                "probe subprocess timed out after " + std::to_string(timeout_ms) + "ms"};
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
#endif
}

NnapiProbeCache::NnapiProbeCache(std::filesystem::path cache_path)
    : cache_path_(std::move(cache_path)) {}

void NnapiProbeCache::set_cache_path(std::filesystem::path cache_path) {
    std::lock_guard<std::mutex> lock(mutex_);
    cache_path_ = std::move(cache_path);
}

NnapiProbeVerdict parse_verdict_json_object(const JsonValue& obj, bool normalize_crash_sentinels) {
    NnapiProbeVerdict v{};
    v.probed = true;
    v.from_cache = true;
    if (const auto* f = obj.find("enable_nnapi"); f && f->is_bool()) v.enable_nnapi = f->as_bool();
    if (const auto* f = obj.find("pending_probe"); f && f->is_bool()) v.pending_probe = f->as_bool();
    if (const auto* f = obj.find("first_run_pending"); f && f->is_bool()) v.first_run_pending = f->as_bool();
    if (const auto* f = obj.find("first_run_verified"); f && f->is_bool()) v.first_run_verified = f->as_bool();
    if (const auto* f = obj.find("baseline_ep"); f && f->is_string()) {
        v.baseline_ep = parse_active_ep(f->as_string(), ActiveExecutionProvider::Xnnpack);
    }
    if (const auto* f = obj.find("reason"); f && f->is_string()) v.reason = f->as_string();
    if (const auto* f = obj.find("fingerprint"); f && f->is_string()) v.fingerprint = f->as_string();
    if (const auto* f = obj.find("max_abs_diff"); f && f->is_number()) v.max_abs_diff = static_cast<float>(f->as_double());
    if (const auto* f = obj.find("mask_agreement"); f && f->is_number()) v.mask_agreement = f->as_double();
    if (const auto* f = obj.find("nnapi_p50_ms"); f && f->is_number()) v.nnapi_p50_ms = f->as_double();
    if (const auto* f = obj.find("xnnpack_p50_ms"); f && f->is_number()) v.xnnpack_p50_ms = f->as_double();
    if (const auto* f = obj.find("baseline_p50_ms"); f && f->is_number()) {
        v.baseline_p50_ms = f->as_double();
        if (v.xnnpack_p50_ms <= 0.0) {
            v.xnnpack_p50_ms = v.baseline_p50_ms;
        }
    } else {
        v.baseline_p50_ms = v.xnnpack_p50_ms;
    }
    if (normalize_crash_sentinels) {
        normalize_persisted_crash_sentinels(v);
    }
    return v;
}

Result<JsonValue> read_probe_cache_json_file(const std::filesystem::path& cache_path, bool& out_exists) {
    out_exists = false;
    if (cache_path.empty()) {
        return Result<JsonValue>::success(JsonValue::object());
    }
    std::error_code ec;
    if (!std::filesystem::exists(cache_path, ec)) {
        if (ec) {
            return Result<JsonValue>::failure(ErrorCode::StorageIoFailed, "failed to stat nnapi probe cache");
        }
        return Result<JsonValue>::success(JsonValue::object());
    }
    out_exists = true;
    constexpr std::size_t kMaxProbeCacheBytes = 1024u * 1024u;
    const auto fsize = std::filesystem::file_size(cache_path, ec);
    if (!ec && fsize > kMaxProbeCacheBytes) {
        return Result<JsonValue>::failure(ErrorCode::StorageIoFailed, "nnapi probe cache exceeds 1 MiB limit");
    }
    std::ifstream ifs(cache_path, std::ios::binary);
    if (!ifs.is_open()) {
        return Result<JsonValue>::failure(ErrorCode::StorageIoFailed, "failed to open nnapi probe cache");
    }
    std::string raw;
    raw.reserve(static_cast<std::size_t>(std::min<std::uintmax_t>(ec ? 4096u : fsize, kMaxProbeCacheBytes)));
    char chunk[4096];
    while (ifs.good()) {
        ifs.read(chunk, static_cast<std::streamsize>(sizeof(chunk)));
        const std::streamsize got = ifs.gcount();
        if (got > 0) {
            if (raw.size() + static_cast<std::size_t>(got) > kMaxProbeCacheBytes) {
                return Result<JsonValue>::failure(ErrorCode::StorageIoFailed, "nnapi probe cache exceeds 1 MiB limit");
            }
            raw.append(chunk, static_cast<std::size_t>(got));
        }
    }
    if (ifs.bad()) {
        return Result<JsonValue>::failure(ErrorCode::StorageIoFailed, "failed to read nnapi probe cache");
    }
    auto parsed = parse_json(raw);
    if (!parsed.ok() || !parsed.value.is_object()) {
        // 损坏缓存隔离留证而非静默清空。
        std::filesystem::path corrupt_path = cache_path;
        corrupt_path += ".corrupt";
        std::filesystem::rename(cache_path, corrupt_path, ec);
        return Result<JsonValue>::failure(ErrorCode::StorageIoFailed, "corrupt nnapi probe cache JSON");
    }
    return parsed;
}

Result<void> NnapiProbeCache::load_from_disk(bool normalize_crash_sentinels) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (cache_path_.empty()) {
        return Result<void>::success();
    }
    bool exists = false;
    auto parsed = read_probe_cache_json_file(cache_path_, exists);
    if (!parsed.ok()) {
        return Result<void>::failure(parsed.code, std::move(parsed.error));
    }
    if (!exists) {
        return Result<void>::success();
    }

    const auto* entries_v = parsed.value.find("entries");
    if (entries_v == nullptr || !entries_v->is_object()) {
        return Result<void>::success();
    }
    entries_.clear();
    for (const auto& [model_id, obj] : entries_v->as_object()) {
        if (!obj.is_object()) {
            continue;
        }
        // 重启后若发现上次探针留下的 pending_probe 或首 3 帧真实推理期间留下的 first_run_pending 哨兵，
        // 一律归一为永久降级（probe_crashed / runtime_crashed），彻底阻断重启死循环。
        entries_[model_id] = parse_verdict_json_object(obj, normalize_crash_sentinels);
    }
    return Result<void>::success();
}

Result<void> NnapiProbeCache::merge_entry_from_disk(std::string_view model_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (cache_path_.empty()) {
        return Result<void>::success();
    }
    bool exists = false;
    auto parsed = read_probe_cache_json_file(cache_path_, exists);
    if (!parsed.ok()) {
        return Result<void>::failure(parsed.code, std::move(parsed.error));
    }
    if (!exists) {
        return Result<void>::success();
    }
    const auto* entries_v = parsed.value.find("entries");
    if (entries_v == nullptr || !entries_v->is_object()) {
        return Result<void>::success();
    }
    const std::string key(model_id);
    const auto* obj = entries_v->find(key);
    if (obj != nullptr && obj->is_object()) {
        entries_[key] = parse_verdict_json_object(*obj, /*normalize_crash_sentinels=*/true);
    }
    return Result<void>::success();
}

Result<void> NnapiProbeCache::save_to_disk() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (cache_path_.empty()) {
        return Result<void>::success();
    }
    std::error_code ec;
    const auto parent = cache_path_.parent_path();
    if (!parent.empty()) {
        std::filesystem::create_directories(parent, ec);
        if (ec) {
            return Result<void>::failure(ErrorCode::StorageIoFailed, "failed to create nnapi cache dir");
        }
    }

    JsonValue root = JsonValue::object();
    root.set("schema_version", 1);
    JsonValue entries_obj = JsonValue::object();
    for (const auto& [model_id, v] : entries_) {
        JsonValue item = JsonValue::object();
        const double base_ms = resolve_baseline_ms(v);
        item.set("enable_nnapi", v.enable_nnapi);
        item.set("pending_probe", v.pending_probe);
        item.set("first_run_pending", v.first_run_pending);
        item.set("first_run_verified", v.first_run_verified);
        item.set("baseline_ep", active_ep_to_string(v.baseline_ep));
        item.set("reason", v.reason);
        item.set("fingerprint", v.fingerprint);
        item.set("max_abs_diff", round3(static_cast<double>(v.max_abs_diff)));
        item.set("mask_agreement", round3(v.mask_agreement));
        item.set("nnapi_p50_ms", round3(v.nnapi_p50_ms));
        item.set("baseline_p50_ms", round3(base_ms));
        item.set("xnnpack_p50_ms", round3(base_ms));
        entries_obj.set(model_id, std::move(item));
    }
    root.set("entries", std::move(entries_obj));
    const std::string content = root.dump();
    std::string write_err;
    if (!common::write_file_atomic(
            cache_path_, content, common::AtomicWriteMode::Fast, &write_err, /*create_parent_dirs=*/false)) {
        return Result<void>::failure(ErrorCode::StorageIoFailed, "failed to write nnapi cache: " + write_err);
    }
    return Result<void>::success();
}

std::optional<NnapiProbeVerdict> NnapiProbeCache::lookup(std::string_view model_id,
                                                         std::string_view fingerprint) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = entries_.find(std::string(model_id));
    if (it == entries_.end()) {
        return std::nullopt;
    }
    if (!fingerprint.empty() && it->second.fingerprint != fingerprint) {
        return std::nullopt;
    }
    NnapiProbeVerdict copy = it->second;
    copy.from_cache = true;
    if (copy.baseline_p50_ms <= 0.0 && copy.xnnpack_p50_ms > 0.0) {
        copy.baseline_p50_ms = copy.xnnpack_p50_ms;
    } else if (copy.xnnpack_p50_ms <= 0.0 && copy.baseline_p50_ms > 0.0) {
        copy.xnnpack_p50_ms = copy.baseline_p50_ms;
    }
    normalize_inmemory_verdict(copy);
    return copy;
}

Result<void> NnapiProbeCache::mark_pending_probe(std::string_view model_id,
                                                 std::string_view fingerprint,
                                                 ActiveExecutionProvider baseline_ep,
                                                 double baseline_p50_ms) {
    NnapiProbeVerdict sentinel{};
    sentinel.probed = true;
    sentinel.enable_nnapi = false;
    sentinel.from_cache = false;
    sentinel.pending_probe = true;
    sentinel.first_run_pending = false;
    sentinel.first_run_verified = false;
    sentinel.baseline_ep = baseline_ep;
    sentinel.reason = "pending_probe";
    sentinel.baseline_p50_ms = baseline_p50_ms;
    sentinel.xnnpack_p50_ms = baseline_p50_ms;
    sentinel.fingerprint = std::string(fingerprint);
    store(model_id, sentinel);
    auto save_res = save_to_disk();
    if (!save_res.ok()) {
        ModelDiagnostics::instance().emit_log(
            common::LogLevel::Warn,
            "NNAPI 探针防崩溃哨兵落盘失败: model=" + std::string(model_id) +
                " err=" + sanitize_and_truncate_ep_error(save_res.error));
    }
    return save_res;
}

Result<void> NnapiProbeCache::mark_first_run_pending(std::string_view model_id,
                                                     std::string_view fingerprint) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const std::string key(model_id);
        auto& v = entries_[key];
        if (!fingerprint.empty() && v.fingerprint != fingerprint) {
            v = NnapiProbeVerdict{};
            v.fingerprint = std::string(fingerprint);
        }
        v.probed = true;
        v.from_cache = false;
        v.enable_nnapi = true;
        v.pending_probe = false;
        v.first_run_pending = true;
        v.first_run_verified = false;
        if (v.reason.empty()) {
            v.reason = "approved";
        }
        if (v.fingerprint.empty()) {
            v.fingerprint = std::string(fingerprint);
        }
    }
    auto save_res = save_to_disk();
    if (!save_res.ok()) {
        ModelDiagnostics::instance().emit_log(
            common::LogLevel::Warn,
            "NNAPI 首帧防崩哨兵落盘失败: model=" + std::string(model_id) +
                " err=" + sanitize_and_truncate_ep_error(save_res.error));
    }
    return save_res;
}

Result<void> NnapiProbeCache::clear_first_run_pending(std::string_view model_id,
                                                      std::string_view fingerprint) {
    bool modified = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = entries_.find(std::string(model_id));
        if (it != entries_.end() &&
            (fingerprint.empty() || it->second.fingerprint == fingerprint) &&
            it->second.enable_nnapi) {
            if (it->second.first_run_pending || !it->second.first_run_verified) {
                it->second.first_run_pending = false;
                it->second.first_run_verified = true;
                modified = true;
            }
        }
    }
    if (!modified) {
        return Result<void>::success();
    }
    auto save_res = save_to_disk();
    if (!save_res.ok()) {
        ModelDiagnostics::instance().emit_log(
            common::LogLevel::Warn,
            "NNAPI 首帧防崩哨兵清除落盘失败: model=" + std::string(model_id) +
                " err=" + sanitize_and_truncate_ep_error(save_res.error));
    }
    return save_res;
}

Result<void> NnapiProbeCache::revert_first_run_pending(std::string_view model_id,
                                                       std::string_view fingerprint) {
    bool modified = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = entries_.find(std::string(model_id));
        if (it != entries_.end() &&
            (fingerprint.empty() || it->second.fingerprint == fingerprint) &&
            it->second.first_run_pending) {
            it->second.first_run_pending = false;
            modified = true;
        }
    }
    if (!modified) {
        return Result<void>::success();
    }
    return save_to_disk();
}

Result<void> NnapiProbeCache::record_probe_failure(std::string_view model_id,
                                                   std::string_view fingerprint,
                                                   std::string_view reason,
                                                   ActiveExecutionProvider baseline_ep,
                                                   double baseline_p50_ms) {
    NnapiProbeVerdict v{};
    v.probed = true;
    v.enable_nnapi = false;
    v.from_cache = false;
    v.pending_probe = false;
    v.first_run_pending = false;
    v.first_run_verified = false;
    v.baseline_ep = baseline_ep;
    v.reason = reason.empty() ? std::string("probe_failed") : std::string(reason);
    v.baseline_p50_ms = baseline_p50_ms;
    v.xnnpack_p50_ms = baseline_p50_ms;
    v.fingerprint = std::string(fingerprint);
    store(model_id, v);
    auto save_res = save_to_disk();
    if (!save_res.ok()) {
        ModelDiagnostics::instance().emit_log(
            common::LogLevel::Warn,
            "NNAPI 探针失败结果落盘失败: model=" + std::string(model_id) +
                " reason=" + v.reason + " err=" + sanitize_and_truncate_ep_error(save_res.error));
    }
    return save_res;
}

void NnapiProbeCache::store(std::string_view model_id, const NnapiProbeVerdict& verdict) {
    std::lock_guard<std::mutex> lock(mutex_);
    entries_[std::string(model_id)] = verdict;
}

void NnapiProbeCache::clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    entries_.clear();
}

NnapiProbeVerdict NnapiProbeCache::probe_or_get(std::string_view model_id,
                                                std::string_view fingerprint,
                                                const ProbeBackendRunner& xnnpack_runner,
                                                const ProbeBackendRunner& nnapi_runner,
                                                const NnapiProbeConfig& cfg,
                                                const common::ProtocolEmitter* emitter,
                                                int mask_num_classes,
                                                InferenceEp requested_ep) {
    if (auto cached = lookup(model_id, fingerprint); cached.has_value()) {
        return *cached;
    }

    NnapiProbeVerdict verdict{};
    verdict.probed = true;
    verdict.from_cache = false;
    verdict.fingerprint = std::string(fingerprint);

    auto format_ms = [](double ms) -> std::string {
        char buf[32];
        const double safe = (std::isfinite(ms) && ms > 0.0) ? ms : 0.0;
        std::snprintf(buf, sizeof(buf), "%.1f", safe);
        return std::string(buf);
    };

    auto finalize_fallback = [&](std::string reason, std::string_view raw_error = {}) -> NnapiProbeVerdict {
        verdict.enable_nnapi = false;
        verdict.pending_probe = false;
        verdict.reason = std::move(reason);
        const double base_ms = resolve_baseline_ms(verdict);
        verdict.baseline_p50_ms = base_ms;
        verdict.xnnpack_p50_ms = base_ms;
        store(model_id, verdict);
        (void)save_to_disk();
        const char* base_ep_upper = active_ep_to_upper_string(verdict.baseline_ep);
        const char* base_ep_lower = active_ep_to_string(verdict.baseline_ep);
        std::string log_msg =
            "NNAPI 首次自检回退 " + std::string(base_ep_upper) + ": model=" + std::string(model_id) +
            " reason=" + verdict.reason +
            " baseline_ep=" + std::string(base_ep_lower) +
            " nnapi_p50=" + format_ms(verdict.nnapi_p50_ms) + "ms" +
            " baseline_p50=" + format_ms(base_ms) + "ms";
        if (!raw_error.empty()) {
            const std::string clean_err = sanitize_and_truncate_ep_error(raw_error);
            if (!clean_err.empty()) {
                log_msg += " err=" + clean_err;
            }
        }
        if (emitter != nullptr && emitter->valid()) {
            ModelDiagnostics::emit_ep_fallback(*emitter, model_id, requested_ep,
                                               verdict.baseline_ep, verdict.reason, &verdict);
        }
        // 人类可读探针日志统一走全局 ModelDiagnostics 日志通道，避免污染调用方传入的纯指标 emitter。
        ModelDiagnostics::instance().emit_log(common::LogLevel::Warn, log_msg);
        return verdict;
    };

    if (!xnnpack_runner || !nnapi_runner) {
        return finalize_fallback("nnapi_unavailable");
    }

    const int warmup = std::max(0, cfg.probe_warmup);
    const int iters = std::max(1, cfg.probe_iters);

    // 1. 先跑基线后端（XNNPACK 或 CPU），拿到真实基线 EP 与参考张量/耗时。
    ProbeRunOutput ref_out{};
    std::vector<double> base_times;
    base_times.reserve(static_cast<std::size_t>(iters));
    for (int i = 0; i < warmup + iters; ++i) {
        auto r = xnnpack_runner();
        if (!r.ok() || r.value.tensor.empty()) {
            const std::string ref_err = !r.ok() ? r.error : std::string("empty baseline output tensor");
            return finalize_fallback("xnnpack_ref_failed", ref_err);
        }
        if (i == 0) {
            verdict.baseline_ep = r.value.active_ep;
        }
        if (i >= warmup) {
            base_times.push_back(r.value.elapsed_ms);
            if (ref_out.tensor.empty()) {
                ref_out = std::move(r.value);
                verdict.baseline_ep = ref_out.active_ep;
            }
        }
    }
    const double base_p50 = compute_median(std::move(base_times));
    verdict.baseline_p50_ms = base_p50;
    verdict.xnnpack_p50_ms = base_p50;

    // 2. 即将进入 NNAPI 探针前先落盘 "pending_probe" 哨兵：若厂商 NNAPI 驱动原生崩溃杀死进程，
    //    下次重启读盘直接识别为 probe_crashed 并永久跳过该模型 NNAPI 探针，彻底阻断重启死循环。
    (void)mark_pending_probe(model_id, fingerprint, verdict.baseline_ep, base_p50);

    // 3. 再跑 NNAPI 候选。
    ProbeRunOutput nnapi_out{};
    std::vector<double> nnapi_times;
    nnapi_times.reserve(static_cast<std::size_t>(iters));
    for (int i = 0; i < warmup + iters; ++i) {
        auto r = nnapi_runner();
        if (!r.ok() || r.value.tensor.empty()) {
            const std::string nnapi_err = !r.ok() ? r.error : std::string("empty nnapi output tensor");
            return finalize_fallback("probe_failed", nnapi_err);
        }
        if (i >= warmup) {
            nnapi_times.push_back(r.value.elapsed_ms);
            if (nnapi_out.tensor.empty()) {
                nnapi_out = std::move(r.value);
            }
        }
    }
    verdict.nnapi_p50_ms = compute_median(std::move(nnapi_times));

    // 4. 形状与有限值校验（同时校验元素数与张量维度序列）。
    if (nnapi_out.tensor.size() != ref_out.tensor.size() || nnapi_out.shape != ref_out.shape) {
        return finalize_fallback("shape_or_nan");
    }
    float max_diff = 0.0f;
    for (std::size_t i = 0; i < ref_out.tensor.size(); ++i) {
        const float a = ref_out.tensor[i];
        const float b = nnapi_out.tensor[i];
        if (!std::isfinite(a) || !std::isfinite(b)) {
            return finalize_fallback("shape_or_nan");
        }
        const float d = std::fabs(a - b);
        if (d > max_diff) {
            max_diff = d;
        }
    }
    verdict.max_abs_diff = max_diff;
    verdict.mask_agreement = compute_mask_agreement(ref_out.tensor, nnapi_out.tensor, ref_out.shape, mask_num_classes);

    // 5. 精度门禁（最大绝对误差 & 掩膜一致率）。
    if (verdict.max_abs_diff > cfg.max_abs_diff_limit ||
        verdict.mask_agreement < cfg.min_mask_agreement) {
        return finalize_fallback("accuracy_exceeded");
    }

    // 6. 速度门禁（必须确实不慢于基线后端）。
    const double speed_limit_ms = verdict.baseline_p50_ms * std::max(0.1, cfg.max_latency_ratio);
    if (verdict.baseline_p50_ms > 0.0 && verdict.nnapi_p50_ms > speed_limit_ms) {
        return finalize_fallback("slower_than_xnnpack");
    }

    verdict.enable_nnapi = true;
    verdict.pending_probe = false;
    verdict.reason = "approved";
    store(model_id, verdict);
    (void)save_to_disk();
    {
        const std::string log_msg =
            "NNAPI 首次自检通过: model=" + std::string(model_id) +
            " baseline_ep=" + std::string(active_ep_to_string(verdict.baseline_ep)) +
            " nnapi_p50=" + format_ms(verdict.nnapi_p50_ms) + "ms" +
            " baseline_p50=" + format_ms(verdict.baseline_p50_ms) + "ms";
        ModelDiagnostics::instance().emit_log(common::LogLevel::Info, log_msg);
    }
    return verdict;
}

void NnapiProbeCache::mark_circuit_demoted(std::string_view model_id,
                                           std::string_view fingerprint,
                                           std::string_view reason) {
    NnapiProbeVerdict v{};
    if (auto prev = lookup(model_id, fingerprint); prev.has_value()) {
        v = *prev;
    }
    v.probed = true;
    v.from_cache = false;
    v.enable_nnapi = false;
    v.pending_probe = false;
    v.first_run_pending = false;
    v.first_run_verified = false;
    v.fingerprint = std::string(fingerprint);
    v.reason = reason.empty() ? std::string("circuit_open") : std::string(reason);
    store(model_id, v);
    (void)save_to_disk();
}

void finalize_isolated_probe_resolution(InferenceEp requested_ep,
                                        std::string_view model_id,
                                        NnapiProbeCache& cache,
                                        const IsolatedProbeOutcome& outcome,
                                        NnapiEpResolution& res,
                                        const common::ProtocolEmitter* emitter) {
    const common::ProtocolEmitter active_emitter =
        (emitter != nullptr && emitter->valid()) ? *emitter : ModelDiagnostics::instance().emitter_copy();

    auto record_and_fallback = [&](std::string_view reason, std::string_view detail) {
        (void)cache.record_probe_failure(
            model_id, res.fingerprint, reason, ActiveExecutionProvider::Xnnpack, 0.0);
        res.effective_ep = InferenceEp::Xnnpack;
        res.baseline_ep = ActiveExecutionProvider::Xnnpack;
        res.baseline_p50_ms = 0.0;
        res.fallback_reason = std::string(reason);
        const auto stored = cache.lookup(model_id, res.fingerprint);
        if (active_emitter.valid()) {
            ModelDiagnostics::emit_ep_fallback(
                active_emitter, model_id, requested_ep, ActiveExecutionProvider::Xnnpack, reason,
                stored.has_value() ? &*stored : nullptr);
        }
        std::string msg = "NNAPI 隔离子进程自检回退 XNNPACK: model=" + std::string(model_id) +
                          " reason=" + std::string(reason);
        if (outcome.term_signal > 0) {
            msg += " sig=" + std::to_string(outcome.term_signal);
        } else if (outcome.exit_code != 0) {
            msg += " exit=" + std::to_string(outcome.exit_code);
        }
        if (!detail.empty()) {
            const std::string clean = sanitize_and_truncate_ep_error(detail);
            if (!clean.empty()) {
                msg += " detail=" + clean;
            }
        }
        ModelDiagnostics::instance().emit_log(common::LogLevel::Warn, msg);
    };

    switch (outcome.status) {
    case IsolatedProbeStatus::ExitedOk: {
        // 单写者模式下父进程已从临时文件合并当前模型条目；若直接调用方让子进程写共享文件，则仅合并该单条目。
        auto refreshed = cache.lookup(model_id, res.fingerprint);
        if (!refreshed.has_value()) {
            (void)cache.merge_entry_from_disk(model_id);
            refreshed = cache.lookup(model_id, res.fingerprint);
        }
        if (!refreshed.has_value()) {
            record_and_fallback("probe_failed", "isolated probe exited 0 without cache entry");
            return;
        }
        res.baseline_p50_ms = resolve_baseline_ms(*refreshed);
        res.baseline_ep = refreshed->baseline_ep;
        res.fallback_reason = refreshed->reason;
        if (refreshed->enable_nnapi) {
            res.effective_ep = InferenceEp::Nnapi;
            res.needs_first_run_guard = !refreshed->first_run_verified;
            return;
        }
        res.effective_ep = InferenceEp::Xnnpack;
        if (active_emitter.valid()) {
            ModelDiagnostics::emit_ep_fallback(
                active_emitter, model_id, requested_ep, refreshed->baseline_ep, refreshed->reason, &*refreshed);
        }
        const common::LogLevel lvl =
            (refreshed->reason == "nnapi_unavailable") ? common::LogLevel::Info : common::LogLevel::Warn;
        ModelDiagnostics::instance().emit_log(
            lvl,
            "NNAPI 隔离子进程自检回退 " + std::string(active_ep_to_upper_string(refreshed->baseline_ep)) +
                ": model=" + std::string(model_id) + " reason=" + refreshed->reason);
        return;
    }
    case IsolatedProbeStatus::TimedOut:
        record_and_fallback("probe_timeout", outcome.detail);
        return;
    case IsolatedProbeStatus::SpawnFailed:
        record_and_fallback("probe_spawn_failed", outcome.detail);
        return;
    case IsolatedProbeStatus::Crashed:
    default:
        record_and_fallback("probe_crashed", outcome.detail);
        return;
    }
}

std::string NnapiProbeCache::make_fingerprint(std::string_view filename,
                                              std::uint64_t size_bytes,
                                              std::string_view ort_version,
                                              std::string_view device_tag) {
    std::string fp;
    fp.reserve(filename.size() + ort_version.size() + device_tag.size() + 32u);
    fp.append(filename);
    fp.push_back(':');
    fp.append(std::to_string(size_bytes));
    fp.push_back(':');
    fp.append(ort_version.empty() ? "ort_unknown" : ort_version);
    if (!device_tag.empty()) {
        fp.push_back(':');
        fp.append(device_tag);
    }
    return fp;
}

EpCircuitBreaker::EpCircuitBreaker(int failure_threshold,
                                   int slow_threshold,
                                   double slow_limit_ms) noexcept {
    configure(failure_threshold, slow_threshold, slow_limit_ms);
}

void EpCircuitBreaker::configure(int failure_threshold,
                                 int slow_threshold,
                                 double slow_limit_ms) noexcept {
    failure_threshold_ = std::max(1, failure_threshold);
    slow_threshold_ = std::max(1, slow_threshold);
    slow_limit_ms_ = (std::isfinite(slow_limit_ms) && slow_limit_ms > 0.0) ? slow_limit_ms : 120.0;
}

void EpCircuitBreaker::reset() noexcept {
    consecutive_failures_ = 0;
    consecutive_slow_ = 0;
    open_ = false;
}

bool EpCircuitBreaker::record_outcome(bool ok, double elapsed_ms, std::string* trip_reason_out) {
    if (open_) {
        return false;
    }
    if (!ok) {
        ++consecutive_failures_;
        if (consecutive_failures_ >= failure_threshold_) {
            open_ = true;
            if (trip_reason_out != nullptr) {
                *trip_reason_out = "consecutive_infer_errors";
            }
            return true;
        }
        return false;
    }
    consecutive_failures_ = 0;
    if (std::isfinite(elapsed_ms) && elapsed_ms > slow_limit_ms_) {
        ++consecutive_slow_;
        if (consecutive_slow_ >= slow_threshold_) {
            open_ = true;
            if (trip_reason_out != nullptr) {
                *trip_reason_out = "consecutive_slow_frames";
            }
            return true;
        }
    } else {
        consecutive_slow_ = 0;
    }
    return false;
}

ModelDiagnostics& ModelDiagnostics::instance() {
    static ModelDiagnostics inst;
    return inst;
}

void ModelDiagnostics::set_emitter(common::ProtocolEmitter emitter) {
    std::lock_guard<std::mutex> lock(emitter_mu_);
    emitter_ = std::move(emitter);
}

void ModelDiagnostics::clear_emitter() {
    std::lock_guard<std::mutex> lock(emitter_mu_);
    emitter_ = common::ProtocolEmitter{};
}

common::ProtocolEmitter ModelDiagnostics::emitter_copy() const {
    std::lock_guard<std::mutex> lock(emitter_mu_);
    return emitter_;
}

void ModelDiagnostics::report_model_error(std::string_view model_id,
                                          ErrorCode code,
                                          std::string_view detail,
                                          double now_s) {
    const double ts = (now_s >= 0.0 && std::isfinite(now_s)) ? now_s : steady_now_seconds();
    const auto emitter = emitter_copy();
    if (!emitter.valid()) {
        // 离线 --probe 或未绑定 runtime 发射器时，经由 L0 Logger 限流写 stderr，
        // 既避免推理错误静默丢失，又严禁污染 --probe stdout JSON 协议流。
        std::string msg;
        msg.reserve(model_id.size() + detail.size() + 48u);
        msg.append("model=");
        msg.append(model_id);
        msg.append(" error_code=");
        msg.append(error_code_to_string(code));
        if (!detail.empty()) {
            msg.append(" detail=");
            msg.append(detail);
        }
        (void)common::Logger::instance().log_rate_limited(
            common::LogLevel::Warn, "petit-onnx", model_id, code, msg, ts, /*to_stderr=*/true);
        return;
    }
    const auto decision = rate_limiter_.check(model_id, code, ts);
    if (!decision.emit) {
        return;
    }
    JsonValue obj = JsonValue::object();
    obj.set("event", "model_error");
    obj.set("model", std::string(model_id));
    obj.set("error_code", std::string(error_code_to_string(code)));
    obj.set("detail", std::string(detail));
    obj.set("repeat_count", decision.repeat_count);
    emitter.emit_metric_json(obj);
}

void ModelDiagnostics::emit_ep_fallback(const common::ProtocolEmitter& emitter,
                                        std::string_view model_id,
                                        InferenceEp requested_ep,
                                        ActiveExecutionProvider active_ep,
                                        std::string_view reason,
                                        const NnapiProbeVerdict* verdict) {
    if (!emitter.valid()) {
        return;
    }
    JsonValue obj = JsonValue::object();
    obj.set("event", "model_ep_fallback");
    obj.set("error_code", std::string(error_code_to_string(ErrorCode::ModelEpFallback)));
    obj.set("model", std::string(model_id));
    obj.set("requested_ep", inference_ep_to_string(requested_ep));
    obj.set("actual_ep", active_ep_to_string(active_ep));
    obj.set("fallback_reason", std::string(reason));
    obj.set("reason", std::string(reason));
    if (verdict != nullptr) {
        const double base_ms = resolve_baseline_ms(*verdict);
        obj.set("baseline_ep", active_ep_to_string(verdict->baseline_ep));
        obj.set("max_abs_diff", round3(static_cast<double>(verdict->max_abs_diff)));
        obj.set("mask_agreement", round3(verdict->mask_agreement));
        obj.set("nnapi_ms", round3(verdict->nnapi_p50_ms));
        obj.set("baseline_ms", round3(base_ms));
        obj.set("xnnpack_ms", round3(base_ms));
    }
    emitter.emit_metric_json(obj);
}

void ModelDiagnostics::emit_ep_circuit_open(const common::ProtocolEmitter& emitter,
                                            std::string_view model_id,
                                            ActiveExecutionProvider fallback_ep,
                                            std::string_view reason,
                                            int consecutive_count,
                                            double last_ms) {
    if (!emitter.valid()) {
        return;
    }
    JsonValue obj = JsonValue::object();
    obj.set("event", "model_ep_circuit_open");
    obj.set("error_code", std::string(error_code_to_string(ErrorCode::ModelEpCircuitOpen)));
    obj.set("model", std::string(model_id));
    obj.set("actual_ep", active_ep_to_string(fallback_ep));
    obj.set("fallback_reason", std::string(reason));
    obj.set("reason", std::string(reason));
    obj.set("consecutive_count", consecutive_count);
    obj.set("last_ms", round3(last_ms));
    emitter.emit_metric_json(obj);
}

void ModelDiagnostics::emit_log(common::LogLevel level, std::string_view message) const {
    if (!common::is_log_enabled(level) || message.empty()) {
        return;
    }
    const common::ProtocolEmitter emitter = emitter_copy();
    emit_log_with_emitter(emitter, level, message);
}

void ModelDiagnostics::emit_log_with_emitter(const common::ProtocolEmitter& emitter,
                                             common::LogLevel level,
                                             std::string_view message) {
    if (!common::is_log_enabled(level) || message.empty()) {
        return;
    }
    if (emitter.valid()) {
        emitter.emit_level_log(level, message);
        return;
    }
    common::Logger::instance().log(level, "petit-onnx", message, level == common::LogLevel::Error);
}

void ModelDiagnostics::emit_ep_summary(const common::ProtocolEmitter& emitter,
                                       std::string_view model_id,
                                       InferenceEp requested_ep,
                                       ActiveExecutionProvider active_ep,
                                       int intra_threads,
                                       std::string_view filename,
                                       const ModelLoadTelemetry* load_telemetry) {
    if (!emitter.valid()) {
        return;
    }
    JsonValue obj = JsonValue::object();
    obj.set("event", "model_ep_status");
    obj.set("model", std::string(model_id));
    obj.set("requested_ep", inference_ep_to_string(requested_ep));
    obj.set("actual_ep", active_ep_to_string(active_ep));
    obj.set("intra_threads", intra_threads);
    obj.set("filename", std::string(filename));
    if (load_telemetry != nullptr) {
        obj.set("load_ms", round3(load_telemetry->load_ms));
        obj.set("session_ms", round3(load_telemetry->session_ms));
        if (load_telemetry->probe_ms > 0.0) {
            obj.set("probe_ms", round3(load_telemetry->probe_ms));
        }
        obj.set("reused", load_telemetry->reused);
        if (load_telemetry->nnapi_probe_hit_cache) {
            obj.set("nnapi_probe_hit_cache", true);
        }
    }
    emitter.emit_metric_json(obj);
}

void ModelDiagnostics::reset_rate_limiter_for_tests() {
    rate_limiter_.clear();
}

} // namespace perception::onnx
} // namespace petit
