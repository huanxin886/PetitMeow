#include "petit/common/runtime/op_tracer.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <utility>

#include "petit/common/runtime/runtime_env.hpp"
#include "petit/common/runtime/task_descriptor.hpp"
#include "petit/common/text/ascii_str.hpp"

namespace petit::common {

namespace {

// 缓存 PETIT_OP_TRACE 开关，热路径零环境变量查询开销（-1=未探测, 0=禁用, 1=启用）。
std::atomic<int> g_op_trace_enabled_cache{-1};

thread_local OperationTracer* g_current_op_tracer = nullptr;

bool probe_op_trace_env() noexcept {
    const auto raw = get_runtime_env("PETIT_OP_TRACE");
    if (!raw.has_value() || raw->empty()) {
        return true;
    }
    const std::string_view sv = trim_ascii_view(*raw);
    if (sv == "0" || ieq_ascii(sv, "false") || ieq_ascii(sv, "off")) {
        return false;
    }
    return true;
}

std::int64_t steady_clock_now_ns() noexcept {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

OpCategory sanitize_category(OpCategory cat) noexcept {
    const auto idx = static_cast<std::size_t>(cat);
    return idx < kOpCategoryCount ? cat : OpCategory::Other;
}

// 严格白名单校验：仅允许纯 [a-zA-Z0-9_] 且不含 >=6 位连续数字（防止 UID/路径/空格/OCR 原文进入 tag）；
// 任一字符越界或含疑似长数字凭据时整体回退为 fallback（零子串残留）。
std::size_t sanitize_identifier_to_buf(std::string_view raw,
                                       char* dst,
                                       std::size_t max_len,
                                       std::string_view fallback) noexcept {
    if (max_len == 0u) {
        return 0u;
    }
    bool valid = !raw.empty();
    int digit_run = 0;
    for (char ch : raw) {
        const auto u = static_cast<unsigned char>(ch);
        const bool is_digit = (u >= '0' && u <= '9');
        const bool ok = (u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') || is_digit || u == '_';
        if (!ok) {
            valid = false;
            break;
        }
        if (is_digit) {
            if (++digit_run >= 6) {
                valid = false;
                break;
            }
        } else {
            digit_run = 0;
        }
    }
    const std::string_view src = valid ? raw : fallback;
    const std::size_t n = std::min(src.size(), max_len);
    if (n > 0u) {
        std::memcpy(dst, src.data(), n);
    }
    dst[n] = '\0';
    return n;
}

} // namespace

std::string normalize_op_tag(std::string_view raw, std::string_view fallback) {
    std::string out;
    out.reserve(std::min(raw.size(), kOpTracerMaxTagLen));
    int digit_run = 0;
    bool prev_underscore = true;
    for (char ch : raw) {
        const auto u = static_cast<unsigned char>(ch);
        const bool is_sep = (ch == '/' || ch == '\\' || ch == '-' || ch == '.' || ch == '_');
        if (is_sep) {
            digit_run = 0;
            if (!prev_underscore && out.size() < kOpTracerMaxTagLen) {
                out.push_back('_');
                prev_underscore = true;
            }
            continue;
        }
        const bool is_digit = (u >= '0' && u <= '9');
        const bool is_alpha = (u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z');
        if (!is_alpha && !is_digit) {
            return std::string(fallback);
        }
        if (is_digit) {
            if (++digit_run >= 6) return std::string(fallback);
        } else {
            digit_run = 0;
        }
        if (out.size() < kOpTracerMaxTagLen) {
            out.push_back(ch);
            prev_underscore = false;
        }
    }
    while (!out.empty() && out.back() == '_') out.pop_back();
    return out.empty() ? std::string(fallback) : out;
}

namespace {

double round2(double v) noexcept {
    if (!std::isfinite(v) || v <= 0.0) {
        return 0.0;
    }
    const double r = std::round(v * 100.0) / 100.0;
    return (r == 0.0) ? 0.0 : r;
}

double ns_to_ms(std::int64_t ns) noexcept {
    return ns > 0 ? (static_cast<double>(ns) * 1e-6) : 0.0;
}

double percentile_sorted_floats(const float* sorted, std::size_t n, double q) noexcept {
    if (sorted == nullptr || n == 0u) {
        return 0.0;
    }
    if (n == 1u) {
        return static_cast<double>(sorted[0]);
    }
    const double clamped = std::clamp(q, 0.0, 100.0);
    const double pos = (clamped / 100.0) * static_cast<double>(n - 1u);
    const auto lo = static_cast<std::size_t>(std::floor(pos));
    const auto hi = std::min(n - 1u, static_cast<std::size_t>(std::ceil(pos)));
    if (lo == hi) {
        return static_cast<double>(sorted[lo]);
    }
    const double frac = pos - static_cast<double>(lo);
    return static_cast<double>(sorted[lo]) +
           (static_cast<double>(sorted[hi]) - static_cast<double>(sorted[lo])) * frac;
}

std::string resolve_domain(std::string_view explicit_domain,
                           std::string_view action,
                           std::string_view task) {
    if (!explicit_domain.empty()) {
        return std::string(explicit_domain);
    }
    if (const TaskDescriptor* desc = find_task_descriptor_for_action(action); desc != nullptr) {
        return std::string(desc->domain);
    }
    if (const TaskDescriptor* desc = find_task_descriptor(task); desc != nullptr) {
        return std::string(desc->domain);
    }
    return "unknown";
}

} // namespace

OperationTracer* current_op_tracer() noexcept {
    return g_current_op_tracer;
}

ScopedOpTracerBinding::ScopedOpTracerBinding(OperationTracer* tracer) noexcept
    : prev_(g_current_op_tracer) {
    g_current_op_tracer = tracer;
}

ScopedOpTracerBinding::~ScopedOpTracerBinding() noexcept {
    g_current_op_tracer = prev_;
}

bool OperationTracer::is_enabled() noexcept {
    int cached = g_op_trace_enabled_cache.load(std::memory_order_relaxed);
    if (cached < 0) {
        cached = probe_op_trace_env() ? 1 : 0;
        g_op_trace_enabled_cache.store(cached, std::memory_order_relaxed);
    }
    return cached != 0;
}

void OperationTracer::refresh_enabled_from_env() noexcept {
    g_op_trace_enabled_cache.store(-1, std::memory_order_relaxed);
}

OperationTracer::OperationTracer(std::string task,
                                 std::string action,
                                 std::string domain,
                                 ProtocolEmitter emitter,
                                 ClockNsFn clock_ns_fn,
                                 void* clock_ctx)
    : task_(std::move(task)),
      action_(std::move(action)),
      emitter_(std::move(emitter)),
      clock_ns_fn_(clock_ns_fn),
      clock_ctx_(clock_ctx),
      enabled_(is_enabled()) {
    if (action_.empty()) {
        action_ = task_.empty() ? std::string("unknown") : task_;
    }
    if (task_.empty()) {
        task_ = action_;
    }
    domain_ = resolve_domain(domain, action_, task_);
    start_active_ns_ = raw_now_ns();
    last_active_ns_ = start_active_ns_;
}

OperationTracer::~OperationTracer() noexcept {
    try {
        if (!flushed_) {
            (void)flush_task_timing();
        }
    } catch (...) {
        // 析构路径严禁抛出异常。
    }
}

void OperationTracer::set_emitter(ProtocolEmitter emitter) {
    emitter_ = std::move(emitter);
}

std::int64_t OperationTracer::raw_now_ns() const noexcept {
    if (clock_ns_fn_ != nullptr) {
        return clock_ns_fn_(clock_ctx_);
    }
    return steady_clock_now_ns();
}

std::int64_t OperationTracer::active_now_ns() const noexcept {
    const std::int64_t base = (pause_depth_ > 0) ? pause_start_raw_ns_ : raw_now_ns();
    const std::int64_t active = base - paused_total_ns_;
    if (active > last_active_ns_) {
        last_active_ns_ = active;
    }
    return last_active_ns_;
}

double OperationTracer::elapsed_ms() const noexcept {
    const std::int64_t dt = active_now_ns() - start_active_ns_;
    return ns_to_ms(dt);
}

double OperationTracer::paused_ms() const noexcept {
    std::int64_t total = paused_total_ns_;
    if (pause_depth_ > 0) {
        const std::int64_t now = raw_now_ns();
        if (now > pause_start_raw_ns_) {
            total += (now - pause_start_raw_ns_);
        }
    }
    return ns_to_ms(total);
}

OperationTracer::OpBucket* OperationTracer::find_or_insert_bucket(OpCategory raw_cat,
                                                                  std::string_view raw_tag) noexcept {
    const OpCategory cat = sanitize_category(raw_cat);
    char clean_tag[kOpTracerMaxTagLen + 1]{};
    const std::size_t clean_len = sanitize_identifier_to_buf(raw_tag, clean_tag, kOpTracerMaxTagLen, "unnamed");
    const std::string_view tag_sv(clean_tag, clean_len);
    const std::uint64_t tag_hash = fnv1a64(tag_sv);

    auto probe_primary = [&](OpCategory target_cat,
                             std::uint64_t target_hash,
                             std::string_view target_tag,
                             std::size_t& first_empty) noexcept -> OpBucket* {
        first_empty = kOpTracerMaxBuckets;
        const std::uint64_t key_mix = target_hash ^ (static_cast<std::uint64_t>(target_cat) * 0x9E3779B97F4A7C15ULL);
        const std::size_t start_idx = static_cast<std::size_t>(key_mix) & (kOpTracerMaxBuckets - 1u);
        for (std::size_t step = 0; step < kOpTracerMaxBuckets; ++step) {
            const std::size_t idx = (start_idx + step) & (kOpTracerMaxBuckets - 1u);
            OpBucket& slot = buckets_[idx];
            if (!slot.occupied) {
                if (first_empty == kOpTracerMaxBuckets) {
                    first_empty = idx;
                }
                // 开放寻址无删除操作，遇到首个空槽即可确认键不存在。
                return nullptr;
            }
            if (slot.category == target_cat &&
                slot.tag_hash == target_hash &&
                slot.tag_len == target_tag.size() &&
                std::memcmp(slot.tag_buf, target_tag.data(), target_tag.size()) == 0) {
                return &slot;
            }
        }
        return nullptr;
    };

    std::size_t first_empty = kOpTracerMaxBuckets;
    if (OpBucket* existing = probe_primary(cat, tag_hash, tag_sv, first_empty); existing != nullptr) {
        return existing;
    }

    if (first_empty < kOpTracerMaxBuckets) {
        OpBucket& slot = buckets_[first_empty];
        slot.occupied = true;
        slot.category = cat;
        slot.tag_len = static_cast<std::uint8_t>(clean_len);
        std::memcpy(slot.tag_buf, clean_tag, clean_len + 1u);
        slot.tag_hash = tag_hash;
        slot.min_ns = std::numeric_limits<std::int64_t>::max();
        slot.rng_state = (tag_hash ^ (static_cast<std::uint64_t>(cat) * 0xBF58476D1CE4E5B9ULL)) | 1ULL;
        ++primary_bucket_count_;
        return &slot;
    }

    // 64 槽已满：优先合入主表中既有的同类别 "other" 槽，否则落入同类别独立溢流槽，保证绝不崩溃且无重复键。
    ++bucket_overflow_count_;
    constexpr std::string_view kOverflowTag = "other";
    constexpr std::uint64_t kOverflowHash = fnv1a64(kOverflowTag);
    std::size_t unused_empty = kOpTracerMaxBuckets;
    if (OpBucket* existing_other = probe_primary(cat, kOverflowHash, kOverflowTag, unused_empty);
        existing_other != nullptr) {
        return existing_other;
    }

    OpBucket& ov = overflow_buckets_[static_cast<std::size_t>(cat)];
    if (!ov.occupied) {
        ov.occupied = true;
        ov.category = cat;
        ov.tag_len = static_cast<std::uint8_t>(kOverflowTag.size());
        std::memcpy(ov.tag_buf, kOverflowTag.data(), kOverflowTag.size());
        ov.tag_buf[kOverflowTag.size()] = '\0';
        ov.tag_hash = kOverflowHash;
        ov.min_ns = std::numeric_limits<std::int64_t>::max();
        ov.rng_state = (kOverflowHash ^ (static_cast<std::uint64_t>(cat) * 0x94D049BB133111EBULL)) | 1ULL;
    }
    return &ov;
}

void OperationTracer::commit_bucket(OpBucket& bucket,
                                    std::int64_t incl_ns,
                                    std::int64_t excl_ns,
                                    bool is_error,
                                    std::string_view ep,
                                    bool is_cold) noexcept {
    const std::int64_t safe_incl = incl_ns > 0 ? incl_ns : 0;
    const std::int64_t safe_excl = (excl_ns > 0) ? (excl_ns <= safe_incl ? excl_ns : safe_incl) : 0;

    ++bucket.count;
    if (is_error) {
        ++bucket.errors;
    }
    if (is_cold) {
        ++bucket.cold_calls;
    }
    if (!ep.empty()) {
        char clean_ep[kOpTracerMaxEpLen + 1]{};
        const std::size_t ep_len = sanitize_identifier_to_buf(ep, clean_ep, kOpTracerMaxEpLen, "");
        if (ep_len > 0u) {
            bucket.ep_len = static_cast<std::uint8_t>(ep_len);
            std::memcpy(bucket.ep_buf, clean_ep, ep_len + 1u);
        }
    }

    bucket.total_incl_ns += safe_incl;
    bucket.total_excl_ns += safe_excl;
    if (bucket.count == 1u || safe_incl < bucket.min_ns) {
        bucket.min_ns = safe_incl;
    }
    if (safe_incl > bucket.max_ns) {
        bucket.max_ns = safe_incl;
    }

    const float sample_ms = static_cast<float>(ns_to_ms(safe_incl));
    if (bucket.sample_count < kOpTracerReservoirSize) {
        bucket.samples[bucket.sample_count++] = sample_ms;
    } else {
        // Vitter Algorithm R（xorshift64*，常量内存零堆分配）
        std::uint64_t x = bucket.rng_state;
        x ^= x >> 12;
        x ^= x << 25;
        x ^= x >> 27;
        bucket.rng_state = x;
        const std::uint64_t slot = (x * 0x2545F4914F6CDD1DULL) % bucket.count;
        if (slot < kOpTracerReservoirSize) {
            bucket.samples[static_cast<std::size_t>(slot)] = sample_ms;
        }
    }

    if (round_depth_ > 0) {
        ++bucket.round_count;
        if (is_error) {
            ++bucket.round_errors;
        }
        bucket.round_incl_ns += safe_incl;
        bucket.round_excl_ns += safe_excl;
        if (safe_incl > bucket.round_max_ns) {
            bucket.round_max_ns = safe_incl;
        }
    }
}

OperationTracer::SpanHandle OperationTracer::begin_span(OpCategory cat, std::string_view tag) noexcept {
    if (!enabled_) {
        return {};
    }
    if (stack_depth_ >= kOpTracerMaxStackDepth) {
        ++stack_overflow_count_;
        return {};
    }
    OpBucket* bucket = find_or_insert_bucket(cat, tag);
    if (bucket == nullptr) {
        return {};
    }
    const std::size_t idx = stack_depth_++;
    if (stack_depth_ > max_stack_depth_reached_) {
        max_stack_depth_reached_ = stack_depth_;
    }
    const std::uint64_t tok = next_span_token_++;
    ActiveSpanFrame& frame = stack_[idx];
    frame.bucket = bucket;
    frame.start_active_ns = active_now_ns();
    frame.child_active_ns = 0;
    frame.token = tok;
    frame.has_error = false;
    frame.is_cold = false;
    frame.ep_len = 0;
    frame.ep_buf[0] = '\0';
    return SpanHandle{idx, tok, true};
}

void OperationTracer::mark_span_error(const SpanHandle& handle) noexcept {
    if (!enabled_ || !handle.active || handle.index >= stack_depth_) {
        return;
    }
    ActiveSpanFrame& frame = stack_[handle.index];
    if (frame.token == handle.token) {
        frame.has_error = true;
    }
}

void OperationTracer::set_span_inference_meta(const SpanHandle& handle,
                                              std::string_view ep,
                                              bool is_cold) noexcept {
    if (!enabled_ || !handle.active || handle.index >= stack_depth_) {
        return;
    }
    ActiveSpanFrame& frame = stack_[handle.index];
    if (frame.token != handle.token) {
        return;
    }
    if (is_cold) {
        frame.is_cold = true;
    }
    if (!ep.empty()) {
        const std::size_t len = sanitize_identifier_to_buf(ep, frame.ep_buf, kOpTracerMaxEpLen, "");
        frame.ep_len = static_cast<std::uint8_t>(len);
    }
}

void OperationTracer::pop_top_frame(std::int64_t now_active_ns) noexcept {
    if (stack_depth_ == 0u) {
        return;
    }
    const std::size_t top_idx = --stack_depth_;
    const ActiveSpanFrame frame = stack_[top_idx];
    const std::int64_t dt_ns =
        (now_active_ns > frame.start_active_ns) ? (now_active_ns - frame.start_active_ns) : 0;
    const std::int64_t excl_ns =
        (dt_ns > frame.child_active_ns) ? (dt_ns - frame.child_active_ns) : 0;

    if (stack_depth_ > 0u) {
        stack_[stack_depth_ - 1u].child_active_ns += dt_ns;
    }
    if (frame.bucket != nullptr) {
        commit_bucket(*frame.bucket,
                      dt_ns,
                      excl_ns,
                      frame.has_error,
                      std::string_view(frame.ep_buf, frame.ep_len),
                      frame.is_cold);
    }
}

void OperationTracer::end_span(const SpanHandle& handle) noexcept {
    if (!enabled_ || !handle.active || handle.index >= stack_depth_) {
        return;
    }
    if (stack_[handle.index].token != handle.token) {
        return;
    }
    const std::int64_t now = active_now_ns();
    // 正常 RAII 严格 LIFO 仅执行 1 次；若出现异常乱序析构，安全弹出内层孤立帧防止栈失步。
    while (stack_depth_ > handle.index) {
        pop_top_frame(now);
    }
}

void OperationTracer::record_sample(OpCategory cat,
                                    std::string_view tag,
                                    std::int64_t duration_ns,
                                    bool is_error,
                                    std::string_view ep,
                                    bool is_cold) noexcept {
    if (!enabled_) {
        return;
    }
    OpBucket* bucket = find_or_insert_bucket(cat, tag);
    if (bucket == nullptr) {
        return;
    }
    const std::int64_t safe_dt = duration_ns > 0 ? duration_ns : 0;
    if (stack_depth_ > 0u) {
        stack_[stack_depth_ - 1u].child_active_ns += safe_dt;
    }
    commit_bucket(*bucket, safe_dt, safe_dt, is_error, ep, is_cold);
}

void OperationTracer::begin_pause() noexcept {
    if (!enabled_) {
        return;
    }
    if (pause_depth_ == 0) {
        pause_start_raw_ns_ = raw_now_ns();
    }
    ++pause_depth_;
}

void OperationTracer::end_pause() noexcept {
    if (!enabled_ || pause_depth_ <= 0) {
        return;
    }
    --pause_depth_;
    if (pause_depth_ == 0) {
        const std::int64_t now = raw_now_ns();
        if (now > pause_start_raw_ns_) {
            paused_total_ns_ += (now - pause_start_raw_ns_);
        }
    }
}

void OperationTracer::reset_round_buckets() noexcept {
    for (auto& b : buckets_) {
        if (b.occupied) {
            b.round_count = 0;
            b.round_errors = 0;
            b.round_incl_ns = 0;
            b.round_excl_ns = 0;
            b.round_max_ns = 0;
        }
    }
    for (auto& b : overflow_buckets_) {
        if (b.occupied) {
            b.round_count = 0;
            b.round_errors = 0;
            b.round_incl_ns = 0;
            b.round_excl_ns = 0;
            b.round_max_ns = 0;
        }
    }
}

double OperationTracer::compute_round_history_median_ms() const noexcept {
    if (round_history_count_ == 0u) {
        return 0.0;
    }
    std::array<float, kOpTracerRoundHistorySize> sorted{};
    const std::size_t n = std::min(round_history_count_, kOpTracerRoundHistorySize);
    for (std::size_t i = 0; i < n; ++i) {
        sorted[i] = round_history_ms_[i];
    }
    std::sort(sorted.begin(), sorted.begin() + static_cast<std::ptrdiff_t>(n));
    return percentile_sorted_floats(sorted.data(), n, 50.0);
}

void OperationTracer::push_round_history_ms(double round_ms) noexcept {
    const float clamped = static_cast<float>(std::isfinite(round_ms) && round_ms > 0.0 ? round_ms : 0.0);
    round_history_ms_[round_history_pos_] = clamped;
    round_history_pos_ = (round_history_pos_ + 1u) % kOpTracerRoundHistorySize;
    if (round_history_count_ < kOpTracerRoundHistorySize) {
        ++round_history_count_;
    }
}

bool OperationTracer::begin_round(std::string_view round_tag) noexcept {
    if (!enabled_) {
        return false;
    }
    if (round_depth_ > 0) {
        // 已位于外层 RoundScope 内：忽略嵌套轮次，防止白线导航/子循环双计 round_index。
        return false;
    }
    reset_round_buckets();
    ++round_index_;
    round_depth_ = 1;
    round_start_active_ns_ = active_now_ns();
    active_round_span_ = begin_span(OpCategory::Round, round_tag.empty() ? std::string_view("round") : round_tag);
    return true;
}

void OperationTracer::end_round() noexcept {
    if (!enabled_ || round_depth_ <= 0) {
        return;
    }
    const std::int64_t end_ns = active_now_ns();
    if (active_round_span_.active) {
        end_span(active_round_span_);
        active_round_span_ = {};
    }
    const std::int64_t round_ns =
        (end_ns > round_start_active_ns_) ? (end_ns - round_start_active_ns_) : 0;
    const double round_ms = ns_to_ms(round_ns);

    const double prior_median_ms = compute_round_history_median_ms();
    const bool slow_by_abs = (round_ms >= kOpTracerSlowRoundMs);
    const bool slow_by_ratio =
        (round_history_count_ >= 3u && prior_median_ms > 0.0 &&
         round_ms > kOpTracerSlowRoundMedianRatio * prior_median_ms);
    const bool slow_round = slow_by_abs || slow_by_ratio;

    const bool should_emit =
        (round_index_ <= 3) || ((round_index_ % 5) == 0) || slow_round;

    if (should_emit && emitter_.valid()) {
        try {
            RoundMetricsSnapshot snap{};
            snap.task = task_;
            snap.domain = domain_;
            snap.round_index = round_index_;
            snap.round_ms = round_ms;
            snap.slow_round = slow_round;

            auto collect = [&](const OpBucket& b) {
                if (!b.occupied || b.round_count == 0u) {
                    return;
                }
                RoundOpSnapshot item{};
                item.category = b.category;
                item.tag.assign(b.tag_buf, b.tag_len);
                item.count = b.round_count;
                item.errors = b.round_errors;
                item.total_ms = ns_to_ms(b.round_incl_ns);
                item.excl_ms = ns_to_ms(b.round_excl_ns);
                item.max_ms = ns_to_ms(b.round_max_ns);
                snap.ops.push_back(std::move(item));
            };
            for (const auto& b : buckets_) collect(b);
            for (const auto& b : overflow_buckets_) collect(b);

            std::sort(snap.ops.begin(), snap.ops.end(), [](const RoundOpSnapshot& a, const RoundOpSnapshot& b) {
                if (a.excl_ms != b.excl_ms) return a.excl_ms > b.excl_ms;
                if (a.total_ms != b.total_ms) return a.total_ms > b.total_ms;
                if (a.category != b.category) return a.category < b.category;
                return a.tag < b.tag;
            });

            emitter_.emit_metric_json(build_round_metrics_json(snap));
        } catch (...) {
            // 轮末遥测发射绝不能影响主循环控制流。
        }
    }

    push_round_history_ms(round_ms);
    reset_round_buckets();
    round_depth_ = 0;
}

TaskTimingSnapshot OperationTracer::snapshot_task_timing() const {
    TaskTimingSnapshot snap{};
    snap.task = task_;
    snap.action = action_;
    snap.domain = domain_;
    snap.rounds = round_index_;
    snap.elapsed_ms = elapsed_ms();

    auto collect = [&](const OpBucket& b) {
        if (!b.occupied || b.count == 0u) {
            return;
        }
        OpBucketSnapshot item{};
        item.category = b.category;
        item.tag.assign(b.tag_buf, b.tag_len);
        if (b.ep_len > 0u) {
            item.ep.assign(b.ep_buf, b.ep_len);
        }
        item.count = b.count;
        item.errors = b.errors;
        item.cold_calls = b.cold_calls;
        item.total_ms = ns_to_ms(b.total_incl_ns);
        item.excl_ms = ns_to_ms(b.total_excl_ns);
        item.avg_ms = item.total_ms / static_cast<double>(b.count);
        item.min_ms = (b.min_ns < std::numeric_limits<std::int64_t>::max()) ? ns_to_ms(b.min_ns) : 0.0;
        item.max_ms = ns_to_ms(b.max_ns);
        if (b.sample_count > 0u) {
            std::array<float, kOpTracerReservoirSize> sorted{};
            const std::size_t n = std::min<std::size_t>(b.sample_count, kOpTracerReservoirSize);
            for (std::size_t i = 0; i < n; ++i) {
                sorted[i] = b.samples[i];
            }
            std::sort(sorted.begin(), sorted.begin() + static_cast<std::ptrdiff_t>(n));
            item.p50_ms = percentile_sorted_floats(sorted.data(), n, 50.0);
            item.p95_ms = percentile_sorted_floats(sorted.data(), n, 95.0);
        }
        snap.ops.push_back(std::move(item));
    };

    for (const auto& b : buckets_) collect(b);
    for (const auto& b : overflow_buckets_) collect(b);

    std::sort(snap.ops.begin(), snap.ops.end(), [](const OpBucketSnapshot& a, const OpBucketSnapshot& b) {
        if (a.excl_ms != b.excl_ms) return a.excl_ms > b.excl_ms;
        if (a.total_ms != b.total_ms) return a.total_ms > b.total_ms;
        if (a.category != b.category) return a.category < b.category;
        return a.tag < b.tag;
    });
    return snap;
}

JsonValue OperationTracer::build_round_metrics_json(const RoundMetricsSnapshot& snap) {
    JsonValue obj = JsonValue::object();
    obj.set("event", "round_metrics");
    obj.set("schema_version", 2);
    obj.set("task", snap.task);
    obj.set("domain", snap.domain);
    obj.set("round_index", snap.round_index);
    obj.set("round_ms", round2(snap.round_ms));
    obj.set("slow_round", snap.slow_round);
    attach_trace_context_fields(obj);
    JsonValue ops = JsonValue::array();
    for (const auto& op : snap.ops) {
        JsonValue item = JsonValue::object();
        item.set("cat", std::string(op_category_name(op.category)));
        item.set("tag", op.tag);
        item.set("n", static_cast<std::int64_t>(op.count));
        item.set("err", static_cast<std::int64_t>(op.errors));
        item.set("total_ms", round2(op.total_ms));
        item.set("excl_ms", round2(op.excl_ms));
        item.set("max_ms", round2(op.max_ms));
        ops.push_back(std::move(item));
    }
    obj.set("ops", std::move(ops));
    return obj;
}

JsonValue OperationTracer::build_task_timing_json() const {
    const TaskTimingSnapshot snap = snapshot_task_timing();
    JsonValue obj = JsonValue::object();
    obj.set("event", "task_timing");
    obj.set("schema_version", 2);
    obj.set("task", snap.task);
    obj.set("action", snap.action);
    obj.set("domain", snap.domain);
    obj.set("rounds", snap.rounds);
    obj.set("elapsed_ms", round2(snap.elapsed_ms));
    attach_trace_context_fields(obj);
    JsonValue ops = JsonValue::array();
    for (const auto& op : snap.ops) {
        JsonValue item = JsonValue::object();
        item.set("cat", std::string(op_category_name(op.category)));
        item.set("tag", op.tag);
        item.set("n", static_cast<std::int64_t>(op.count));
        item.set("err", static_cast<std::int64_t>(op.errors));
        if (op.category == OpCategory::Inference || op.category == OpCategory::ModelLoad || op.cold_calls > 0u) {
            item.set("cold", static_cast<std::int64_t>(op.cold_calls));
        }
        if (!op.ep.empty()) {
            item.set("ep", op.ep);
        }
        item.set("total_ms", round2(op.total_ms));
        item.set("excl_ms", round2(op.excl_ms));
        item.set("avg_ms", round2(op.avg_ms));
        item.set("p50_ms", round2(op.p50_ms));
        item.set("p95_ms", round2(op.p95_ms));
        item.set("max_ms", round2(op.max_ms));
        ops.push_back(std::move(item));
    }
    obj.set("ops", std::move(ops));
    return obj;
}

bool OperationTracer::flush_task_timing() {
    if (flushed_) {
        return false;
    }
    flushed_ = true;
    if (!enabled_ || !emitter_.valid()) {
        return false;
    }
    emitter_.emit_metric_json(build_task_timing_json());
    return true;
}

} // namespace petit::common
