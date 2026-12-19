#include "petit/perception/onnx/ep_policy.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <system_error>
#include <thread>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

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

namespace perception::onnx {
namespace {

double steady_now_seconds() noexcept {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

double compute_median(std::vector<double> values) {
    if (values.empty()) {
        return 0.0;
    }
    std::sort(values.begin(), values.end());
    const std::size_t n = values.size();
    if ((n & 1u) != 0u) {
        return values[n / 2u];
    }
    return 0.5 * (values[n / 2u - 1u] + values[n / 2u]);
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

NnapiProbeCache::NnapiProbeCache(std::filesystem::path cache_path)
    : cache_path_(std::move(cache_path)) {}

void NnapiProbeCache::set_cache_path(std::filesystem::path cache_path) {
    std::lock_guard<std::mutex> lock(mutex_);
    cache_path_ = std::move(cache_path);
}

Result<void> NnapiProbeCache::load_from_disk() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (cache_path_.empty()) {
        return Result<void>::success();
    }
    std::error_code ec;
    if (!std::filesystem::exists(cache_path_, ec)) {
        if (ec) {
            return Result<void>::failure(ErrorCode::StorageIoFailed, "failed to stat nnapi probe cache");
        }
        return Result<void>::success();
    }
    constexpr std::size_t kMaxProbeCacheBytes = 1024u * 1024u;
    const auto fsize = std::filesystem::file_size(cache_path_, ec);
    if (!ec && fsize > kMaxProbeCacheBytes) {
        return Result<void>::failure(ErrorCode::StorageIoFailed, "nnapi probe cache exceeds 1 MiB limit");
    }
    std::ifstream ifs(cache_path_, std::ios::binary);
    if (!ifs.is_open()) {
        return Result<void>::failure(ErrorCode::StorageIoFailed, "failed to open nnapi probe cache");
    }
    std::string raw;
    raw.reserve(static_cast<std::size_t>(std::min<std::uintmax_t>(ec ? 4096u : fsize, kMaxProbeCacheBytes)));
    char chunk[4096];
    while (ifs.good()) {
        ifs.read(chunk, static_cast<std::streamsize>(sizeof(chunk)));
        const std::streamsize got = ifs.gcount();
        if (got > 0) {
            if (raw.size() + static_cast<std::size_t>(got) > kMaxProbeCacheBytes) {
                return Result<void>::failure(ErrorCode::StorageIoFailed, "nnapi probe cache exceeds 1 MiB limit");
            }
            raw.append(chunk, static_cast<std::size_t>(got));
        }
    }
    if (ifs.bad()) {
        return Result<void>::failure(ErrorCode::StorageIoFailed, "failed to read nnapi probe cache");
    }
    auto parsed = parse_json(raw);
    if (!parsed.ok() || !parsed.value.is_object()) {
        // 损坏缓存隔离留证而非静默清空。
        std::filesystem::path corrupt_path = cache_path_;
        corrupt_path += ".corrupt";
        std::filesystem::rename(cache_path_, corrupt_path, ec);
        return Result<void>::failure(ErrorCode::StorageIoFailed, "corrupt nnapi probe cache JSON");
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
        NnapiProbeVerdict v{};
        v.probed = true;
        v.from_cache = true;
        if (const auto* f = obj.find("enable_nnapi"); f && f->is_bool()) v.enable_nnapi = f->as_bool();
        if (const auto* f = obj.find("reason"); f && f->is_string()) v.reason = f->as_string();
        if (const auto* f = obj.find("fingerprint"); f && f->is_string()) v.fingerprint = f->as_string();
        if (const auto* f = obj.find("max_abs_diff"); f && f->is_number()) v.max_abs_diff = static_cast<float>(f->as_double());
        if (const auto* f = obj.find("mask_agreement"); f && f->is_number()) v.mask_agreement = f->as_double();
        if (const auto* f = obj.find("nnapi_p50_ms"); f && f->is_number()) v.nnapi_p50_ms = f->as_double();
        if (const auto* f = obj.find("xnnpack_p50_ms"); f && f->is_number()) v.xnnpack_p50_ms = f->as_double();
        entries_[model_id] = std::move(v);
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
        item.set("enable_nnapi", v.enable_nnapi);
        item.set("reason", v.reason);
        item.set("fingerprint", v.fingerprint);
        item.set("max_abs_diff", round3(static_cast<double>(v.max_abs_diff)));
        item.set("mask_agreement", round3(v.mask_agreement));
        item.set("nnapi_p50_ms", round3(v.nnapi_p50_ms));
        item.set("xnnpack_p50_ms", round3(v.xnnpack_p50_ms));
        entries_obj.set(model_id, std::move(item));
    }
    root.set("entries", std::move(entries_obj));
    const std::string content = root.dump();

    static std::atomic<std::uint64_t> tmp_seq{0u};
    const std::uint64_t seq = tmp_seq.fetch_add(1u, std::memory_order_relaxed);
    const auto tid_hash = std::hash<std::thread::id>{}(std::this_thread::get_id());
    std::filesystem::path tmp_path = cache_path_;
    tmp_path += ".tmp." + std::to_string(seq) + "." + std::to_string(tid_hash);
    {
        std::ofstream ofs(tmp_path, std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) {
            return Result<void>::failure(ErrorCode::StorageIoFailed, "failed to open nnapi cache tmp file");
        }
        ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
        ofs.flush();
        if (!ofs.good()) {
            std::error_code rm_ec;
            std::filesystem::remove(tmp_path, rm_ec);
            return Result<void>::failure(ErrorCode::StorageIoFailed, "failed to write nnapi cache tmp file");
        }
    }
#ifdef _WIN32
    if (!::MoveFileExW(tmp_path.c_str(),
                       cache_path_.c_str(),
                       MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        std::error_code rm_ec;
        std::filesystem::remove(tmp_path, rm_ec);
        return Result<void>::failure(ErrorCode::StorageIoFailed, "failed to atomically move nnapi cache");
    }
#else
    std::filesystem::rename(tmp_path, cache_path_, ec);
    if (ec) {
        std::error_code rm_ec;
        std::filesystem::remove(tmp_path, rm_ec);
        return Result<void>::failure(ErrorCode::StorageIoFailed, "failed to atomically move nnapi cache");
    }
#endif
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
    return copy;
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
                                                int mask_num_classes) {
    if (auto cached = lookup(model_id, fingerprint); cached.has_value()) {
        return *cached;
    }

    NnapiProbeVerdict verdict{};
    verdict.probed = true;
    verdict.from_cache = false;
    verdict.fingerprint = std::string(fingerprint);

    auto finalize_fallback = [&](std::string reason) -> NnapiProbeVerdict {
        verdict.enable_nnapi = false;
        verdict.reason = std::move(reason);
        store(model_id, verdict);
        (void)save_to_disk();
        if (emitter != nullptr && emitter->valid()) {
            ModelDiagnostics::emit_ep_fallback(*emitter, model_id, InferenceEp::Nnapi,
                                               ActiveExecutionProvider::Xnnpack, verdict.reason, &verdict);
        }
        return verdict;
    };

    if (!xnnpack_runner || !nnapi_runner) {
        return finalize_fallback("nnapi_unavailable");
    }

    const int warmup = std::max(0, cfg.probe_warmup);
    const int iters = std::max(1, cfg.probe_iters);

    // 1. 先跑 XNNPACK 参考基线。
    ProbeRunOutput ref_out{};
    std::vector<double> xnn_times;
    xnn_times.reserve(static_cast<std::size_t>(iters));
    for (int i = 0; i < warmup + iters; ++i) {
        auto r = xnnpack_runner();
        if (!r.ok() || r.value.tensor.empty()) {
            return finalize_fallback("xnnpack_ref_failed");
        }
        if (i >= warmup) {
            xnn_times.push_back(r.value.elapsed_ms);
            if (ref_out.tensor.empty()) {
                ref_out = std::move(r.value);
            }
        }
    }
    verdict.xnnpack_p50_ms = compute_median(std::move(xnn_times));

    // 2. 再跑 NNAPI 候选。
    ProbeRunOutput nnapi_out{};
    std::vector<double> nnapi_times;
    nnapi_times.reserve(static_cast<std::size_t>(iters));
    for (int i = 0; i < warmup + iters; ++i) {
        auto r = nnapi_runner();
        if (!r.ok() || r.value.tensor.empty()) {
            return finalize_fallback("probe_failed");
        }
        if (i >= warmup) {
            nnapi_times.push_back(r.value.elapsed_ms);
            if (nnapi_out.tensor.empty()) {
                nnapi_out = std::move(r.value);
            }
        }
    }
    verdict.nnapi_p50_ms = compute_median(std::move(nnapi_times));

    // 3. 形状与有限值校验（同时校验元素数与张量维度序列）。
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

    // 4. 精度门禁（最大绝对误差 & 掩膜一致率）。
    if (verdict.max_abs_diff > cfg.max_abs_diff_limit ||
        verdict.mask_agreement < cfg.min_mask_agreement) {
        return finalize_fallback("accuracy_exceeded");
    }

    // 5. 速度门禁（必须确实不慢于 XNNPACK）。
    const double speed_limit_ms = verdict.xnnpack_p50_ms * std::max(0.1, cfg.max_latency_ratio);
    if (verdict.xnnpack_p50_ms > 0.0 && verdict.nnapi_p50_ms > speed_limit_ms) {
        return finalize_fallback("slower_than_xnnpack");
    }

    verdict.enable_nnapi = true;
    verdict.reason = "approved";
    store(model_id, verdict);
    (void)save_to_disk();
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
    v.fingerprint = std::string(fingerprint);
    v.reason = reason.empty() ? std::string("circuit_open") : std::string(reason);
    store(model_id, v);
    (void)save_to_disk();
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
    const auto decision = rate_limiter_.check(model_id, code, ts);
    if (!decision.emit) {
        return;
    }
    const auto emitter = emitter_copy();
    if (!emitter.valid()) {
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
        obj.set("max_abs_diff", round3(static_cast<double>(verdict->max_abs_diff)));
        obj.set("mask_agreement", round3(verdict->mask_agreement));
        obj.set("nnapi_ms", round3(verdict->nnapi_p50_ms));
        obj.set("xnnpack_ms", round3(verdict->xnnpack_p50_ms));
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

void ModelDiagnostics::emit_ep_summary(const common::ProtocolEmitter& emitter,
                                       std::string_view model_id,
                                       InferenceEp requested_ep,
                                       ActiveExecutionProvider active_ep,
                                       int intra_threads,
                                       std::string_view filename) {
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
    emitter.emit_metric_json(obj);
}

void ModelDiagnostics::reset_rate_limiter_for_tests() {
    rate_limiter_.clear();
}

} // namespace perception::onnx
} // namespace petit
